// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "elden_candidate.h"
#include "elden_delivery.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
namespace EldenPair {
inline bool Enabled() {
    static const bool yes = [] {
        const char* flag = std::getenv("BB_ELDEN_AB216");
        return flag && flag[0] == '1';
    }();
    return yes;
}
inline std::atomic<bool> candidate{true};
inline bool Use() { return candidate.load(std::memory_order_relaxed); }
struct Choice {
    std::uint64_t pair{};
    bool sample{}, control{}, optimized{true};
};
inline Choice Select(std::uint64_t frame, bool ab) {
    // One adjacent pair per sixteen intervals. Reverse it each time.
    const unsigned slot = frame % 16;
    if (!ab) return {0,slot < 2,slot < 2 && (slot != ((frame/16)&1)),true};
    if (slot > 1) return {0,slot == 2,false,true};
    return {1+frame/16,true,true,slot != ((frame/16)&1)};
}
// Keep every adjacent A/B pair and its order. Reduce only the unpaired
// detailed interval, which can issue hundreds of extra timestamps.
inline Choice Profile(std::uint64_t frame, bool ab, bool light) {
    if (!ab && light) {
        // Keep a control every 16 frames and one detail in 64, alternating order.
        const auto c=Select(frame,false);
        return {0,c.control || (c.sample && (frame/16)%4==0),c.control,true};
    }
    Choice c=Select(frame,ab);
    if (light && ab && !c.control && frame%64!=2) c.sample=false;
    return c;
}
struct Pairs {
    struct Sample {
        Choice tag;
        double active{}, idle{};
        EldenDelivery::Work workload{};
    };
    Sample previous{};
    unsigned unmatched{}, rejected{};
    std::vector<double> changes;
    double before{}, after{}, gaps{};
    void Add(Sample s, bool monitor_draw = false) {
        if (!s.tag.pair) return;
        if (previous.tag.pair != s.tag.pair || previous.tag.optimized == s.tag.optimized) {
            unmatched += previous.tag.pair != 0;
            previous = s;
            return;
        }
        const auto old = s.tag.optimized ? previous : s;
        const auto now = s.tag.optimized ? s : previous;
        previous = {};
        // Reject zero-work samples, menu-to-scene transitions and unequal
        // coverage. Keep negative deltas and outliers of either sign.
        if (!old.workload.Matches(now.workload) || old.active <= 0 || now.active <= 0) {
            ++rejected;
            return;
        }
        before += old.active;
        after += now.active;
        gaps += old.idle - now.idle;
        changes.push_back(old.active - now.active);
        if (monitor_draw)
            EldenCandidate::Observe(old.active-now.active,
                                    old.active+old.idle-now.active-now.idle);
    }
    void Report(const char* label) {
        const auto n = changes.size();
        if (n) {
            std::sort(changes.begin(),changes.end());
            const double median = (changes[(n-1)/2]+changes[n/2])*0.5;
            std::printf("ER216 AB %s pairs=%zu rejected=%u unmatched=%u meanA=%.4f meanB=%.4f "
                        "median_A_minus_B_ms=%.4f p25=%.4f p75=%.4f mean_gap_delta=%.4f\n",
                        label,n,rejected,unmatched,before/n,after/n,median,
                        changes[(n-1)/4],changes[(n-1)*3/4],gaps/n);
        } else if (rejected || unmatched) {
            std::printf("ER216 AB %s pairs=0 rejected=%u unmatched=%u\n",label,rejected,unmatched);
        }
        changes.clear();
        before=after=gaps=0;
        unmatched=rejected=0;
    }
};
} // namespace EldenPair
