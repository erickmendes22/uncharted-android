// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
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
inline bool Baseline216() {
    // A/B in this version compares against the complete 216 draw path.
    static const bool legacy = std::getenv("BB_ELDEN_LEGACY_AB216") != nullptr;
    return !legacy || Use();
}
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
// A fast dispatch can still hurt frame delivery. Require sustained
// slowdown on matched, busy intervals before reverting for this run.
struct DeliveryGuard {
    unsigned count{}, slower{}, bad_blocks{};
    double loss{};
    bool off{};

    bool Observe(double total_delta, unsigned workload, unsigned a, unsigned b) {
        const unsigned lo = std::min(a, b), hi = std::max(a, b);
        if (off || workload < 1200 || lo < 8 || hi - lo > hi / 10) return false;
        slower += total_delta > 0;
        loss += std::clamp(total_delta, -3.0, 3.0);
        if (++count < 16) return false;
        bad_blocks = slower >= 10 && loss > 0.30 * count ? bad_blocks + 1 : 0;
        count = slower = 0;
        loss = 0;
        off = bad_blocks >= 2;
        return off;
    }
};
struct Pairs {
    struct Sample {
        Choice tag;
        double active{}, idle{};
        unsigned workload{}, eligible{};
    };
    Sample previous{};
    DeliveryGuard guard;
    unsigned unmatched{}, rejected{};
    std::vector<double> changes;
    double before{}, after{}, gaps{};
    void Add(Sample s) {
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
        auto lo = std::min(old.workload,now.workload);
        auto hi = std::max(old.workload,now.workload);
        if (lo == 0 || hi-lo > hi/20 || old.active <= 0 || now.active <= 0) {
            ++rejected;
            return;
        }
        if (guard.Observe((now.active + now.idle) - (old.active + old.idle),
                          lo, old.eligible, now.eligible)) {
            std::printf("ER218 matched slowdown, reverting graphics and signal experiment to control\n");
        }
        before += old.active;
        after += now.active;
        gaps += old.idle - now.idle;
        changes.push_back(old.active - now.active);
    }
    void Report(const char* label) {
        const auto n = changes.size();
        if (n) {
            std::sort(changes.begin(),changes.end());
            const double median = (changes[(n-1)/2]+changes[n/2])*0.5;
            std::printf("ER216 AB %s pairs=%zu rejected=%u unmatched=%u meanA=%.4f meanB=%.4f "
                        "median_A_minus_B_ms=%.4f p25=%.4f p75=%.4f mean_gap_delta=%.4f mean_total_A_minus_B_ms=%.4f\n",
                        label,n,rejected,unmatched,before/n,after/n,median,
                        changes[(n-1)/4],changes[(n-1)*3/4],gaps/n,(before-after+gaps)/n);
        } else if (rejected || unmatched) {
            std::printf("ER216 AB %s pairs=0 rejected=%u unmatched=%u\n",label,rejected,unmatched);
        }
        changes.clear();
        before=after=gaps=0;
        unmatched=rejected=0;
    }
};
} // namespace EldenPair
