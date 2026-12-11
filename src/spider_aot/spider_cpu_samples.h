// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <signal.h>
#include <span>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

namespace SpiderCpuSamples {

// CPU time on the sampled thread, instead of wall time. A thread waiting in
// futex or sleeping on a fence therefore does not fill the profile.
constexpr long SampleNs = 8'019'000;
constexpr size_t Capacity = 2048;
enum class Role : unsigned { Render, Main };

struct Sample {
    uintptr_t pc = 0;
    int cpu = -1;
};

struct Buffer {
    std::array<Sample, Capacity> samples{};
    std::atomic<unsigned> read{0};
    std::atomic<unsigned> written{0};
    std::atomic<pid_t> owner{0};
    timer_t timer{};
    bool running = false; // accessed by the owning thread only
};
static_assert(std::atomic<unsigned>::is_always_lock_free);
inline std::array<Buffer, 2> buffers;

inline void OnSignal(int, siginfo_t* info, void* context) {
    if (!info || info->si_code != SI_TIMER) {
        return;
    }
    const int saved_errno = errno;
    auto* target = static_cast<Buffer*>(info->si_value.sival_ptr);
    if (target == &buffers[0] || target == &buffers[1]) {
        const unsigned i = target->written.load(std::memory_order_relaxed);
        if (i - target->read.load(std::memory_order_acquire) < target->samples.size()) {
            const auto& mc = static_cast<const ucontext_t*>(context)->uc_mcontext;
            auto& sample = target->samples[i % Capacity];
#if defined(__aarch64__)
            sample.pc = mc.pc;
#elif defined(__x86_64__)
            sample.pc = mc.gregs[REG_RIP];
#endif
            unsigned cpu = 0;
            sample.cpu = syscall(SYS_getcpu, &cpu, nullptr, nullptr) == 0
                             ? static_cast<int>(cpu) : -1;
            target->written.store(i + 1, std::memory_order_release);
        }
    }
    errno = saved_errno;
}

inline int Signal() {
    static const int signal = [] {
        const int selected = SIGPROF;
        struct sigaction prior{};
        if (sigaction(selected, nullptr, &prior) != 0 || prior.sa_handler != SIG_DFL) {
            return 0;
        }
        struct sigaction handle{};
        handle.sa_sigaction = OnSignal;
        handle.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&handle.sa_mask);
        return sigaction(selected, &handle, nullptr) == 0 ? selected : 0;
    }();
    return signal;
}

inline int Start(Role role, pid_t tid) {
    auto& target = buffers[static_cast<unsigned>(role)];
    pid_t empty = 0;
    if (!target.owner.compare_exchange_strong(empty, tid, std::memory_order_relaxed)) {
        return EBUSY;
    }
    const int signal = Signal();
    if (!signal) {
        return ENOTSUP;
    }
    sigset_t blocked;
    if (pthread_sigmask(SIG_BLOCK, nullptr, &blocked) != 0 || sigismember(&blocked, signal)) {
        return ENOTSUP;
    }
    sigevent event{};
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = signal;
    event.sigev_value.sival_ptr = &target;
    event._sigev_un._tid = tid;
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &target.timer) != 0) {
        return errno;
    }
    const itimerspec interval{{0, SampleNs}, {0, SampleNs}};
    if (timer_settime(target.timer, 0, &interval, nullptr) != 0) {
        const int error = errno;
        timer_delete(target.timer);
        return error;
    }
    target.running = true;
    return 0;
}

// The reporting thread owns the read counter. Slots it has not consumed are
// never overwritten by the signal handler.
inline size_t Drain(Role role, std::span<Sample, Capacity> out) {
    auto& target = buffers[static_cast<unsigned>(role)];
    const unsigned first = target.read.load(std::memory_order_relaxed);
    const unsigned end = target.written.load(std::memory_order_acquire);
    const unsigned count = end - first;
    for (unsigned j = 0; j < count; ++j) {
        out[j] = target.samples[(first + j) % Capacity];
    }
    target.read.store(end, std::memory_order_release);
    return count;
}

inline void Stop(pid_t tid) {
    for (auto& target : buffers) {
        if (target.owner.load(std::memory_order_relaxed) == tid && target.running) {
            timer_delete(target.timer);
            target.running = false;
        }
    }
}

} // namespace SpiderCpuSamples
