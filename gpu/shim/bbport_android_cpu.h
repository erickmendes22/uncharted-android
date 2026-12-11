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

struct RenderLanes {
    cpu_set_t guest{}, recorder{};
};

inline RenderLanes SplitRenderLanes(std::span<Core> cores) {
    if (cores.size() < 6 ||
        std::ranges::any_of(cores, [](Core core) { return core.id >= CPU_SETSIZE; })) {
        return {};
    }
    const auto [min, max] = std::ranges::minmax(cores, {}, &Core::capacity);
    const bool use_capacity = min.capacity && min.capacity < max.capacity;
    const auto speed = [use_capacity](Core core) {
        return use_capacity ? core.capacity : core.max_khz;
    };
    if (std::ranges::any_of(cores, [&](Core core) { return speed(core) == 0; })) {
        return {};
    }
    std::ranges::sort(cores, [&](Core a, Core b) {
        if (speed(a) != speed(b)) return speed(a) > speed(b);
        return a.id < b.id;
    });
    if (speed(cores[0]) != speed(cores[1]) || speed(cores[1]) <= speed(cores[2])) {
        return {};
    }
    RenderLanes lanes;
    for (std::size_t i = 0; i < cores.size(); ++i) {
        CPU_SET(cores[i].id, i % 2 == 0 ? &lanes.guest : &lanes.recorder);
    }
    return lanes;
}

struct RenderLoad {
    std::uint64_t frame_ns{}, guest_run{}, guest_wait{}, draw_run{}, draw_wait{};
    std::uint64_t draws{}, dispatches{};
};

inline bool ComparableRenderLoad(const RenderLoad& base, const RenderLoad& trial) {
    const auto comparable = [](std::uint64_t old, std::uint64_t now) {
        return now >= old - old / 6 && now <= old + old / 6 + 1;
    };
    return comparable(base.draws, trial.draws) && comparable(base.dispatches, trial.dispatches);
}

inline bool SplitImproved(const RenderLoad& base, const RenderLoad& trial) {
    return ComparableRenderLoad(base, trial) &&
           trial.draw_wait + 750'000 <= base.draw_wait &&
           trial.guest_run + trial.guest_wait <= base.guest_run + base.guest_wait + 750'000 &&
           trial.draw_run + trial.draw_wait + 500'000 <= base.draw_run + base.draw_wait &&
           trial.frame_ns <= base.frame_ns + 250'000;
}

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
