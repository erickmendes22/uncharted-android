// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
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
    unsigned guest_prime{}, recorder_prime{};
};

inline RenderLanes SplitRenderLanes(std::span<Core> cores, int guest_cpu = -1) {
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
    // Keep migration to every shared intermediate core. Only the two equal
    // prime cores are split, so neither side can displace the other on its prime.
    const bool swap = guest_cpu >= 0 && static_cast<unsigned>(guest_cpu) == cores[1].id;
    lanes.guest_prime = cores[swap ? 1 : 0].id;
    lanes.recorder_prime = cores[swap ? 0 : 1].id;
    for (const Core core : cores) {
        if (core.id != lanes.recorder_prime) CPU_SET(core.id, &lanes.guest);
        if (core.id != lanes.guest_prime) CPU_SET(core.id, &lanes.recorder);
    }
    return lanes;
}

enum RenderRole { Main, Command, GuestRender, Recorder, RenderRoleCount };

struct ThreadCost {
    std::uint64_t run{}, wait{};

    std::uint64_t Demand() const { return run + wait; }
};

// Fixed Spider-Man AOT layout. Rank the two equal prime cores only once.
// Only Render and DrawRec are pinned. Main can exclude that pair after repeated contention.
struct FixedLayout {
    std::array<cpu_set_t, RenderRoleCount> masks{};
    int render = -1, draw = -1;
};

inline FixedLayout FixedRenderLayout(std::span<Core> cores,
    const std::array<cpu_set_t, RenderRoleCount>& allowed) {
    auto lanes = SplitRenderLanes(cores);
    if (CPU_COUNT(&lanes.guest) == 0 || CPU_COUNT(&lanes.recorder) == 0) return {};
    const auto a = lanes.guest_prime, b = lanes.recorder_prime;
    if (!CPU_ISSET(a, &allowed[GuestRender]) || !CPU_ISSET(b, &allowed[Recorder])) return {};
    FixedLayout result{};
    result.render = int(a);
    result.draw = int(b);
    CPU_SET(a, &result.masks[GuestRender]);
    CPU_SET(b, &result.masks[Recorder]);
    result.masks[Command] = allowed[Command];
    result.masks[Main] = allowed[Main];
    return result;
}

// Require two sampling windows with sustained queueing on the same core.
// A loading spike or one observation is insufficient. Once selected, the
// layout remains stable across scene changes.
struct MainContention {
    unsigned blocked{}, windows{};
    bool separate{};
    void Frame(std::uint64_t render_wait, std::uint64_t main_run) {
        if (!separate && render_wait >= 3'000'000 && main_run >= 2'000'000) ++blocked;
    }
    bool Sample(int main_cpu, int render_cpu) {
        if (!separate) {
            if (blocked >= 16 && main_cpu >= 0 && main_cpu == render_cpu) ++windows;
            else windows = 0;
            blocked = 0;
            separate = windows >= 2;
        }
        return separate;
    }
};

// Preserve cpuset restrictions. A reduced process mask must never turn
// the Main thread into a single-core worker or an empty mask.
inline bool MainOutsideRender(const cpu_set_t& current, int render, int draw, cpu_set_t& next) {
    next = current;
    if (render < 0 || draw < 0 || render == draw || render >= CPU_SETSIZE || draw >= CPU_SETSIZE)
        return false;
    CPU_CLR(render, &next);
    CPU_CLR(draw, &next);
    if (CPU_COUNT(&next) < 2) {
        next = current;
        return false;
    }
    return !CPU_EQUAL(&next, &current);
}

struct RenderLoad {
    std::uint64_t frame_ns{}, frame_p95_ns{};
    std::array<ThreadCost, RenderRoleCount> cpu{};
    std::uint64_t draws{}, dispatches{}, upload_bytes{};
};

// Select only from the active window. The storage is also used for longer trials.
template <typename T>
inline T FrameP95(std::span<T> frames) {
    if (frames.empty()) return 0;
    auto p95 = frames.begin() + (95 * frames.size() + 99) / 100 - 1;
    std::nth_element(frames.begin(), p95, frames.end());
    return *p95;
}

inline bool ComparableRenderLoad(const RenderLoad& base, const RenderLoad& trial) {
    const auto comparable = [](std::uint64_t a, std::uint64_t b, std::uint64_t divisor,
                               std::uint64_t slack) {
        const auto [low, high] = std::minmax(a, b);
        return high - low <= low / divisor + slack;
    };
    return comparable(base.draws, trial.draws, 8, 1) &&
           comparable(base.dispatches, trial.dispatches, 6, 1) &&
           comparable(base.upload_bytes, trial.upload_bytes, 5, 256 * 1024);
}

// A recorder already running most of the frame can be slow on a lower
// capacity CPU without spending much time runnable in the kernel queue.
inline bool RecorderLimited(const RenderLoad& mean) {
    const auto& r = mean.cpu[Recorder];
    return mean.draws >= 2000 && r.run >= 18'000'000 && r.wait < 1'000'000 &&
           r.run >= mean.cpu[GuestRender].Demand() + 1'000'000 &&
           r.run >= mean.cpu[Command].Demand() && r.run >= mean.cpu[Main].Demand() &&
           mean.frame_ns > 20'000'000;
}

inline bool GuestLimited(const RenderLoad& mean) {
    const auto& g = mean.cpu[GuestRender];
    return mean.draws >= 1500 && mean.frame_ns > 20'000'000 &&
           g.run >= 20'000'000 && g.wait < 1'000'000 && g.run >= mean.frame_ns * 2 / 3 &&
           g.run >= mean.cpu[Recorder].Demand() + 2'000'000 &&
           g.run >= mean.cpu[Command].Demand() + 2'000'000 &&
           g.run >= mean.cpu[Main].Demand() + 2'000'000;
}

// Exchange the guest's current CPU with the least expensive observed prime
// resident. Never widen an existing cpuset, even when Android narrows it.
struct RenderExchange {
    std::array<cpu_set_t, RenderRoleCount> masks{};
    int source = -1, target = -1;
    RenderRole displaced = RenderRoleCount;
};

inline RenderExchange PlanRenderExchange(
    const RenderLoad& load, const RenderLanes& lanes,
    const std::array<int, RenderRoleCount>& last,
    const std::array<cpu_set_t, RenderRoleCount>& allowed) {
    const int source = last[GuestRender];
    const int a = lanes.guest_prime, b = lanes.recorder_prime;
    if (!GuestLimited(load) || source < 0 || source >= CPU_SETSIZE ||
        a == b || a < 0 || b < 0 || a >= CPU_SETSIZE || b >= CPU_SETSIZE ||
        source == a || source == b || !CPU_ISSET(source, &allowed[GuestRender])) return {};
    RenderExchange best{};
    for (int target : {a, b}) {
        if (!CPU_ISSET(target, &allowed[GuestRender])) continue;
        RenderExchange plan{allowed, source, target};
        CPU_ZERO(&plan.masks[GuestRender]);
        CPU_SET(target, &plan.masks[GuestRender]);
        bool usable = true;
        for (auto role : {Main, Command, Recorder}) {
            CPU_CLR(target, &plan.masks[role]);
            if (!CPU_COUNT(&plan.masks[role])) usable = false;
            if (last[role] != target || !CPU_ISSET(target, &allowed[role]) ||
                !CPU_ISSET(source, &allowed[role])) continue;
            if (plan.displaced == RenderRoleCount ||
                load.cpu[role].run < load.cpu[plan.displaced].run) plan.displaced = role;
        }
        if (!usable) continue;
        if (plan.displaced != RenderRoleCount) {
            auto& mask = plan.masks[plan.displaced];
            CPU_ZERO(&mask);
            CPU_SET(source, &mask);
        }
        if (best.target < 0 || (plan.displaced != RenderRoleCount &&
            (best.displaced == RenderRoleCount ||
             load.cpu[plan.displaced].run < load.cpu[best.displaced].run))) best = plan;
    }
    // If two workers shared a prime while its peer was unused by these
    // roles, leave the heavier worker on that prime. Only the lighter
    // worker moves to the previous render CPU. Respect restricted masks.
    if (best.displaced != RenderRoleCount) {
        const int peer = best.target == a ? b : a;
        if (std::count(last.begin(), last.end(), best.target) > 1 &&
            std::find(last.begin(), last.end(), peer) == last.end() &&
            CPU_ISSET(peer, &allowed[GuestRender])) {
            auto revised = best;
            revised.target = peer;
            CPU_ZERO(&revised.masks[GuestRender]);
            CPU_SET(peer, &revised.masks[GuestRender]);
            for (auto role : {Main, Command, Recorder}) {
                if (role == best.displaced) continue;
                revised.masks[role] = allowed[role];
                CPU_CLR(peer, &revised.masks[role]);
                if (!CPU_COUNT(&revised.masks[role])) return best;
            }
            return revised;
        }
    }
    return best;
}

// Rolling back a bad trial should not require waiting all 90 frames. Ignore
// isolated spikes. A majority of a block must show large excess queue time.
struct PlacementGuard {
    unsigned frames{}, delayed{}, changed{};
    bool Revert(const RenderLoad& base, const RenderLoad& frame) {
        bool slow = false;
        for (unsigned role = 0; role < RenderRoleCount; ++role) {
            slow |= frame.cpu[role].wait > base.cpu[role].wait + 3'000'000;
        }
        delayed += slow;
        // A large scene transition invalidates the control. Do not use upload
        // bursts alone as a signal, since streaming varies between frames.
        const auto [low, high] = std::minmax(base.draws, frame.draws);
        changed += high - low > low / 3 + 64;
        if (++frames < 8) return false;
        const bool revert = delayed >= 5 || changed >= 5;
        frames = delayed = changed = 0;
        return revert;
    }
};

inline bool RenderContended(const RenderLoad& mean) {
    const auto& draw = mean.cpu[Recorder];
    const auto& render = mean.cpu[GuestRender];
    const auto& command = mean.cpu[Command];
    return mean.draws >= 750 && draw.run >= 4'000'000 &&
           (draw.wait >= 1'500'000 ||
            (render.run >= mean.frame_ns * 2 / 3 && command.wait >= 1'500'000));
}

struct PipelineDemand {
    std::uint64_t longest{}, queued{};
};

inline PipelineDemand PipelineCost(const RenderLoad& load) {
    PipelineDemand cost;
    for (const auto& role : load.cpu) {
        cost.queued += role.wait;
        cost.longest = std::max(cost.longest, role.Demand());
    }
    return cost;
}

inline bool SplitRegressed(const RenderLoad& base, const RenderLoad& split) {
    for (unsigned role = 0; role < RenderRoleCount; ++role) {
        if (split.cpu[role].wait > base.cpu[role].wait + 1'000'000) {
            return true;
        }
    }
    return split.frame_ns > base.frame_ns + 750'000 ||
           split.frame_p95_ns > base.frame_p95_ns + 1'500'000 ||
           PipelineCost(split).longest > PipelineCost(base).longest + 500'000;
}

inline bool SplitImproved(const RenderLoad& base, const RenderLoad& trial) {
    const auto before = PipelineCost(base);
    const auto after = PipelineCost(trial);
    return ComparableRenderLoad(base, trial) && !SplitRegressed(base, trial) &&
           (after.queued + 500'000 <= before.queued ||
            after.longest + 500'000 <= before.longest) &&
           trial.frame_ns + 350'000 <= base.frame_ns;
}

inline bool ConfirmRenderSplit(const RenderLoad& before, const RenderLoad& split,
                               const RenderLoad& after) {
    return ComparableRenderLoad(before, after) && SplitImproved(before, split) &&
           SplitImproved(after, split);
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
