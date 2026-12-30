// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace SpiderCpuWait {

constexpr std::uint64_t SpinNs = 24'000;
constexpr std::uint64_t ResetGapNs = 250'000;
constexpr long ResultRetryNs = 150'000;

// The first retries keep their short budget. Extend only a series of
// timeouts on the same main result while both publication hooks are active.
struct ResultBackoff {
    unsigned misses{};
    long Budget() const {
        return misses < 2 ? ResultRetryNs : misses < 4 ? 300'000 : 600'000;
    }
    void Complete(int error) {
        if (error != ETIMEDOUT) misses = 0;
        else if (misses < 4) ++misses;
    }
};
constexpr long PollNs = 50'000;
constexpr long OcclusionRetryNs = 250'000;

inline std::uint64_t MonotonicNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return std::uint64_t(now.tv_sec) * 1'000'000'000u + now.tv_nsec;
}

// POSIX pthread_mutex_trylock returns positive guest errno. The sce
// wrapper returns the encoded error. Leave the actual guest result intact.
inline constexpr bool JobBusy(std::uint32_t result) {
    return result == 16u || result == 0x80020010u;
}

class JobRetry {
public:
    bool ShouldPark(bool busy, bool waiting) {
        if (!busy || !waiting) {
            misses = 0;
            return false;
        }
        if (misses < 3) ++misses;
        return misses == 3;
    }
    void Completed(int error) {
        if (error != ETIMEDOUT) misses = 0;
    }
private:
    unsigned misses = 0;
};

class Backoff {
public:
    bool ShouldPark(std::uint32_t state) {
        if (++probes < 16) {
            return false;
        }
        probes = 0;
        const auto now = MonotonicNs();
        if (now - last > ResetGapNs || state != previous_state) {
            started = now;
        }
        last = now;
        previous_state = state;
        return now - started >= SpinNs;
    }

private:
    std::uint32_t previous_state = 0;
    unsigned probes = 0;
    std::uint64_t last = 0;
    std::uint64_t started = 0;
};

// A timed out render wait returns through the guest job helper before
// reaching the same PAUSE again. Reuse the completed spin only on that
// immediate retry. A wake, a state change or queued work ends the streak.
class RenderRetry {
public:
    bool Due(std::uint32_t state, std::uint64_t now) {
        const auto last = timeout_at;
        timeout_at = 0;
        return state == 1 && last && now - last < SpinNs;
    }
    void Completed(int error, std::uint64_t now) {
        timeout_at = error == ETIMEDOUT ? now : 0;
    }
    bool Pending() const { return timeout_at != 0; }
private:
    std::uint64_t timeout_at = 0;
};

inline int Park(const std::uint32_t* word, std::uint32_t expected, long timeout_ns = PollNs) {
    const timespec timeout{0, timeout_ns};
    // The kernel compares the word before parking, so a signal between the guest's
    // read and this call cannot lose the transition. The bounded timeout also lets
    // the Render Thread keep looking for other work on the guest job queue.
    const int old_errno = errno;
    const auto result = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, &timeout,
                                nullptr, 0);
    const int error = result == 0 ? 0 : errno;
    errno = old_errno;
    return error;
}

// Only for a verified job-poll loop. Recheck both the producer state and
// work queues on every pass, including after a timeout. A wake, signal or
// unexpected futex result must return to the original loop immediately.
template<class Idle, class Relax, class Sleep>
inline unsigned RenderIdleBurst(Idle idle, Relax relax, Sleep sleep, bool retry) {
    if (!retry) {
        for (unsigned i = 0; i < 16; ++i) {
            if (!idle()) return 0;
            relax();
        }
    }
    unsigned parks = 0;
    while (parks < 4 && idle()) {
        ++parks;
        if (sleep() != ETIMEDOUT) break;
    }
    return parks;
}

inline void Wake(const std::uint32_t* word) {
    const int old_errno = errno;
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 2, nullptr, nullptr, 0);
    errno = old_errno;
}

// The guest still checks its original condition. The event only shortens the bounded retry
// when the producer makes progress. The key limits wakeups to the registered waiter.
class Event {
public:
    std::uint32_t Observe() const {
        return __atomic_load_n(&sequence, __ATOMIC_ACQUIRE);
    }

    int ParkAfter(std::uintptr_t key, std::uint32_t observed, long timeout_ns = PollNs) {
        waiting.store(key, std::memory_order_seq_cst);
        const int result = Park(&sequence, observed, timeout_ns);
        waiting.store(0, std::memory_order_release);
        return result;
    }

    void Publish(std::uintptr_t key) {
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
        if (waiting.load(std::memory_order_seq_cst) == key) {
            Wake(&sequence);
        }
    }

    void PublishAll() {
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
        if (waiting.load(std::memory_order_seq_cst) != 0) {
            Wake(&sequence);
        }
    }

private:
    alignas(4) std::uint32_t sequence{};
    std::atomic<std::uintptr_t> waiting{0};
};

} // namespace SpiderCpuWait
