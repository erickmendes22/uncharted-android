// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cerrno>
#include <cstdint>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace SpiderCpuWait {

constexpr std::uint64_t SpinNs = 24'000;
constexpr std::uint64_t ResetGapNs = 250'000;
constexpr long PollNs = 50'000;

inline std::uint64_t MonotonicNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return std::uint64_t(now.tv_sec) * 1'000'000'000u + now.tv_nsec;
}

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

inline void Wake(const std::uint32_t* word) {
    const int old_errno = errno;
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 2, nullptr, nullptr, 0);
    errno = old_errno;
}

} // namespace SpiderCpuWait
