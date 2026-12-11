// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cerrno>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace BbCp {

// Command processor waits for ordered host events. Guest memory can also be
// updated without a host event, so every sleep has the same bound as the
// original polling fallback.
class Progress {
public:
    uint32_t Observe() const noexcept {
        return std::atomic_ref{sequence}.load(std::memory_order_acquire);
    }

    void Publish() noexcept {
        std::atomic_ref{sequence}.fetch_add(1, std::memory_order_seq_cst);
        if (waiting.load(std::memory_order_seq_cst)) {
            const int saved = errno;
            syscall(SYS_futex, &sequence, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
            errno = saved;
        }
    }

    // False if futex is unavailable and the caller should use its timed sleep.
    bool Park(uint32_t observed) noexcept {
        waiting.store(true, std::memory_order_seq_cst);
        const timespec timeout{0, 50'000};
        const int saved = errno;
        const long result = syscall(SYS_futex, &sequence, FUTEX_WAIT_PRIVATE, observed,
                                    &timeout, nullptr, 0);
        const int error = result == 0 ? 0 : errno;
        errno = saved;
        waiting.store(false, std::memory_order_relaxed);
        return error == 0 || error == EAGAIN || error == ETIMEDOUT || error == EINTR;
    }

private:
    alignas(4) mutable uint32_t sequence{};
    std::atomic<bool> waiting{false};
};

class Backoff {
public:
    enum class Result { Yielded, ContendedYield, Parked, Unavailable };

    Result AfterPoll(Progress& progress, uint32_t observed, unsigned round, bool fenced) {
        if (fenced || remaining_parks != 0 || round > 256) {
            if (remaining_parks != 0) {
                --remaining_parks;
            }
            return progress.Park(observed) ? Result::Parked : Result::Unavailable;
        }
        if (round == 33) {
            const auto before = std::chrono::steady_clock::now();
            std::this_thread::yield();
            if (std::chrono::steady_clock::now() - before > std::chrono::microseconds{100}) {
                remaining_parks = 128;
                return Result::ContendedYield;
            }
        } else {
            std::this_thread::yield();
        }
        return Result::Yielded;
    }

private:
    unsigned remaining_parks = 0;
};

} // namespace BbCp
