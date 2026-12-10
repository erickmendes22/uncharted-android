// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace Common {

// Page tracking holds this lock across mprotect. Wait in the kernel when
// the holder takes longer than a short spin instead of occupying its core.
class PageTrackingLock {
public:
    [[nodiscard]] bool try_lock() noexcept {
        std::uint32_t expected = Unlocked;
        return state.compare_exchange_strong(expected, Locked, std::memory_order_acquire,
                                              std::memory_order_relaxed);
    }

    void lock() noexcept {
        if (try_lock()) {
            return;
        }
        for (unsigned spin = 0; spin < 48; ++spin) {
            if (state.load(std::memory_order_relaxed) == Unlocked && try_lock()) {
                return;
            }
#if defined(__aarch64__)
            asm volatile("yield");
#elif defined(__x86_64__)
            asm volatile("pause");
#endif
        }
        const int saved_errno = errno;
        while (state.exchange(Contended, std::memory_order_acquire) != Unlocked) {
            syscall(SYS_futex, &state, FUTEX_WAIT_PRIVATE, Contended, nullptr, nullptr, 0);
        }
        errno = saved_errno;
    }

    void unlock() noexcept {
        if (state.exchange(Unlocked, std::memory_order_release) == Contended) {
            const int saved_errno = errno;
            syscall(SYS_futex, &state, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
            errno = saved_errno;
        }
    }

private:
    static constexpr std::uint32_t Unlocked = 0;
    static constexpr std::uint32_t Locked = 1;
    static constexpr std::uint32_t Contended = 2;
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
    alignas(4) std::atomic<std::uint32_t> state{Unlocked};
};

} // namespace Common
