// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#ifdef __linux__
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace VideoCore {

// Invalidations can acquire this lock from the page-fault signal handler.
// Use lock-free atomics and Linux's futex syscall at that boundary.
class RegionLock {
public:
    bool try_lock() noexcept {
        std::uint32_t expected = Unlocked;
        return state.compare_exchange_strong(expected, Locked, std::memory_order_acquire,
                                             std::memory_order_relaxed);
    }

    void lock() noexcept {
        if (try_lock()) {
            return;
        }
        for (unsigned attempt = 0; attempt < 12; ++attempt) {
#if defined(__aarch64__)
            asm volatile("yield");
#elif defined(__x86_64__)
            asm volatile("pause");
#endif
            if (state.load(std::memory_order_relaxed) == Unlocked && try_lock()) {
                return;
            }
        }
        const int saved_errno = errno;
        while (state.exchange(Contended, std::memory_order_acquire) != Unlocked) {
            // A handoff before the syscall returns EAGAIN. A signal can interrupt
            // the sleep. In both cases, retry taking ownership.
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
    static constexpr std::uint32_t Unlocked = 0, Locked = 1, Contended = 2;
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
    static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
    alignas(std::uint32_t) std::atomic<std::uint32_t> state{Unlocked};
};

} // namespace VideoCore
#endif
