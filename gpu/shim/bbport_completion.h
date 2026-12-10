// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "bbport_tsc.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>

namespace BbCompletion {

// A cumulative completion count, not a semaphore that consumes notifications.
// Waiters can have different targets. A producer wakes them only when at least
// one requested target has completed; intermediate copies do not cause wakeups.
// No allocation, per-copy lock or syscall when no target has been reached.
class Counter {
public:
    std::uint64_t Load() const noexcept {
        return completed.load(std::memory_order_acquire);
    }

    // Publish is for one ordered producer. CompleteOne also supports concurrent
    // callbacks whose completion order does not necessarily match issue order.
    void Publish(std::uint64_t value) {
        completed.store(value, std::memory_order_seq_cst);
        Notify(value);
    }
    void CompleteOne() {
        const auto value = completed.fetch_add(1, std::memory_order_seq_cst) + 1;
        Notify(value);
    }

    // Returns true if the blocking path was used. A short bounded spin avoids
    // a scheduler handoff for copies already finishing. Long waits relinquish
    // the CPU until completion, without polling or a fixed sleep timeout.
    bool Wait(std::uint64_t target, std::uint64_t spin_us = 20) {
        if (Load() >= target) {
            return false;
        }
        const BbSpinDeadline deadline{spin_us};
        for (unsigned poll = 0; Load() < target; ++poll) {
            if (!(poll & 31) && deadline.Passed()) {
                break;
            }
            bb_cpu_relax();
        }
        std::unique_lock lock{mutex};
        if (Load() >= target) {
            return false;
        }
        Waiter waiter{target, waiters};
        waiters = &waiter;
        UpdateTarget();
        // SC publication of the requested target and the completion recheck
        // pairs with Publish/Notify: either we see completion or the producer
        // sees our request and takes mutex before notifying. No lost wakeup.
        cv.wait(lock, [&] { return completed.load(std::memory_order_seq_cst) >= target; });
        auto** link = &waiters;
        while (*link != &waiter) {
            link = &(*link)->next;
        }
        *link = waiter.next;
        UpdateTarget();
        return true;
    }

private:
    struct Waiter {
        std::uint64_t target;
        Waiter* next;
    };
    void UpdateTarget() {
        auto minimum = std::numeric_limits<std::uint64_t>::max();
        for (auto* waiter = waiters; waiter; waiter = waiter->next) {
            minimum = std::min(minimum, waiter->target);
        }
        requested.store(minimum, std::memory_order_seq_cst);
    }
    void Notify(std::uint64_t value) {
        if (value < requested.load(std::memory_order_seq_cst)) {
            return;
        }
        // Serializes with registration and cv.wait's unlock, so a notification
        // cannot occur between the waiter's predicate check and going to sleep.
        std::scoped_lock lock{mutex};
        cv.notify_all();
    }

    alignas(64) std::atomic<std::uint64_t> completed{0};
    alignas(64) std::atomic<std::uint64_t> requested{
        std::numeric_limits<std::uint64_t>::max()};
    std::mutex mutex;
    std::condition_variable cv;
    Waiter* waiters = nullptr; // stack nodes, protected by mutex
};

} // namespace BbCompletion
