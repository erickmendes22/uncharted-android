// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
namespace Er239 {
// A newly opened interval must wait for useful work. Bound semaphore probes
// even if the guest dispatches many compute packets while the queue stays full.
struct Delivery {
    unsigned next_us=1500;
    bool Probe(unsigned elapsed_us) {
        if(elapsed_us<next_us||elapsed_us>12000)return false;
        next_us=elapsed_us+1000;
        return true;
    }
};
// Only advance an existing feed at a closed boundary, on an empty queue.
constexpr bool Feed(unsigned geometry,std::uint64_t pending,bool open,bool draining,bool sent,bool delayed=false) {
    return (delayed || geometry>=48) && geometry<96 && !pending && !open && !draining && !sent;
}

// Region lock held. Require eight consecutive guest flips with both halves
// faulting independently. Grant two predictions, then retrain from scratch.
struct FaultPairs {
    struct Pair {
        std::uint32_t frame{};
        unsigned mask{}, streak{}, credit{};
    } pairs[2]{};
    template<class Bits>
    bool Expand(std::uint32_t frame, unsigned first, const Bits& gpu,const Bits& writable) {
        const unsigned slot=first/64;
        if (slot>=4) return false;
        auto& p=pairs[slot/2];
        if (p.frame!=frame) {
            if (frame-p.frame!=1) p={};
            else if (p.mask==3 && ++p.streak>=8) {
                p.credit=2;
                p.streak=0;
            } else if (p.mask!=3) p.streak=0;
            p.frame=frame;
            p.mask=0;
        }
        const bool predict=!p.mask && p.credit;
        p.mask|=1u<<(slot&1);
        if (!predict) return false;
        --p.credit;
        const unsigned base=(slot^1)*64;
        return !gpu.AnyInRange(base,base+64) && !writable.AnyInRange(base,base+64);
    }
};

// Only for the deferred, fingerprinted 45x64 copy jobs. At scope end
// no draw can observe an intermediate restore. Every draw already uses
// its own immutable ring slice. Keep the final pre/post dependencies.
template<class Entries>
constexpr unsigned FirstRestore(const Entries& jobs, unsigned n, bool enabled) {
    if (!enabled || n < 2 || n > jobs.size()) return 0;
    const auto& last=jobs[n-1];
    for (unsigned i=0;i<n;++i) {
        const auto& j=jobs[i];
        if (j.tick!=last.tick || j.pipeline!=last.pipeline || j.layout!=last.layout ||
            j.destination!=last.destination || j.source.buffer==last.destination.buffer ||
            j.source.range!=11520 || j.destination.range!=11520 ||
            (j.source.offset|j.destination.offset)&3) return 0;
    }
    return n-1;
}
}
