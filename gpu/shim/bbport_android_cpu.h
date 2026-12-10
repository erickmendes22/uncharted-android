// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <sched.h>

namespace BbAndroidCpu {

struct Core {
    unsigned id;
    std::uint64_t capacity;
    std::uint64_t max_khz;
};

// Give the GPU command thread room to migrate, while leaving other cores available
// to the CPU-intensive guest and draw recorder.
inline cpu_set_t RenderMask(std::span<const Core> cores) {
    cpu_set_t result{};
    if (cores.size() < 6) {
        return result;
    }
    const auto max_capacity = std::ranges::max(cores, {}, &Core::capacity).capacity;
    const auto min_capacity = std::ranges::min(cores, {}, &Core::capacity).capacity;
    const bool use_capacity = min_capacity != 0 && min_capacity < max_capacity;
    const auto metric = [use_capacity](Core core) {
        return use_capacity ? core.capacity : core.max_khz;
    };
    std::uint64_t highest = 0, next = 0, lowest = std::numeric_limits<std::uint64_t>::max();
    for (const auto core : cores) {
        const auto value = metric(core);
        if (core.id >= CPU_SETSIZE || value == 0) {
            return result;
        }
        lowest = std::min(lowest, value);
        if (value > highest) {
            next = highest;
            highest = value;
        } else if (value < highest) {
            next = std::max(next, value);
        }
    }
    if (lowest == highest) {
        return result;
    }
    const auto fastest_count = std::ranges::count_if(cores, [&](Core core) {
        return metric(core) == highest;
    });
    const auto floor = fastest_count >= 3 ? highest : next;
    for (const auto core : cores) {
        if (metric(core) >= floor) {
            CPU_SET(core.id, &result);
        }
    }
    if (CPU_COUNT(&result) < 3 || cores.size() - CPU_COUNT(&result) < 2) {
        CPU_ZERO(&result);
    }
    return result;
}

inline bool RenderCoresContended(std::uint64_t run_ns, std::uint64_t wait_ns,
                                 std::uint64_t frames) {
    return frames >= 30 && wait_ns / frames >= 2'000'000 && wait_ns > run_ns / 4;
}

inline bool PlacementImproved(std::uint64_t baseline_run, std::uint64_t baseline_wait,
                              std::uint64_t run, std::uint64_t wait) {
    // Count the extra CPU time from running on a slower core as well as the queue
    // time. Require comparable work before keeping a narrower mask.
    return run >= baseline_run - baseline_run / 4 && run <= baseline_run + baseline_run / 4 &&
           wait + 500'000 <= baseline_wait && run + wait <= baseline_run + baseline_wait;
}

} // namespace BbAndroidCpu
