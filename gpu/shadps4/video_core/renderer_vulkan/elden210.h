// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <atomic>

namespace Er210 {
inline bool Enabled(const char* key) {
    const char* value = std::getenv(key);
    return !value || *value != '0';
}
inline bool GeometryReplay() {
    static const bool on = [] {
        const char* p = std::getenv("BB_ELDEN_GEOMETRY211");
        return p && *p == '1';
    }();
    return on;
}
inline bool Fast() {
    static const bool on = Enabled("BB_ELDEN_FAST_SETS");
    return on;
}
// Monotonic negative filter. Page aliases and retired writes only cause extra
// exact checks. Never clear a bit while a GPU range can survive.
struct WritePages {
    using U=unsigned long long;
    static constexpr unsigned mask=(1u<<18)-1;
    std::atomic<U> words[(mask+1)/64]{};
    std::atomic<bool> saturated{};
    void Add(U a,U n) {
        if (!n) return;
        if (n>(64ull<<20) || a+n-1<a) { saturated.store(true); return; }
        for (U p=a>>16;p<=((a+n-1)>>16);++p) {
            auto& w=words[(p&mask)>>6];
            const U bit=1ull<<(p&63);
            if (!(w.load(std::memory_order_relaxed)&bit)) w.fetch_or(bit);
        }
    }
    bool Maybe(U a,U n) const {
        if (!n || n>(2ull<<20) || a+n-1<a || saturated.load()) return true;
        for (U p=a>>16;p<=((a+n-1)>>16);++p)
            if (words[(p&mask)>>6].load() & (1ull<<(p&63))) return true;
        return false;
    }
};
constexpr bool Atlas(bool block, bool writable, unsigned long long bytes) {
    return block && !writable && bytes && bytes <= (8u<<20);
}
constexpr bool Refresh(unsigned prevFrame, unsigned long long oldHash, unsigned long long hash) {
    return prevFrame==~0u || oldHash!=hash;
}
// Bound diagnostic output even when the scene has many material permutations.
struct GeometryLog {
    struct Entry { unsigned vs{}, ps{}, count{}, none{}, front{}, back{}, both{}, clockwise{}, killed{}; };
    Entry entries[64]{};
    unsigned used{}, overflow{};
    void Add(unsigned vs,unsigned ps,unsigned mask,bool cw,bool killed) {
        unsigned i=0;
        while(i<used && (entries[i].vs!=vs || entries[i].ps!=ps)) ++i;
        if(i==64){++overflow;return;}
        if(i==used) {entries[i].vs=vs;entries[i].ps=ps;++used;}
        auto& e=entries[i];
        ++e.count;
        e.none+=mask==0; e.front+=mask==1; e.back+=mask==2; e.both+=mask==3;
        e.clockwise+=cw; e.killed+=killed;
    }
    void Report() {
        if (!used) return;
        std::printf("Elden211 geometry groups=%u untracked=%u\n",used,overflow);
        for (unsigned i=0;i<used;++i) {
            const auto& e=entries[i];
            std::printf("ER211 geo %08x/%08x draws=%u cull=%u/%u/%u/%u cw=%u discard=%u\n",
                e.vs,e.ps,e.count,e.none,e.front,e.back,e.both,e.clockwise,e.killed);
        }
        *this={};
    }
};
inline thread_local GeometryLog geometry_log;
struct Stats {
    unsigned slice_candidates{}, slice_open{}, slice_formatted{}, slice_fallback{};
    unsigned clean{}, slices{}; unsigned long long slice_bytes{};
    unsigned first_frame{}, draws{}, tested{}, optimized{}, groups[3]{};
    void Draw(bool tried, bool applied, unsigned group) {
        ++draws;
        tested+=tried;
        if (applied) { ++optimized; ++groups[group<3 ? group : 2]; }
    }
    unsigned drawTests{}, adjacentDraws{}, pendingBreaks{}, isolatedDraws{}, isolatedGbuffer{};
    void ProbeDraw(bool inPass, bool pending, bool adjacent, bool gbuffer) {
        ++drawTests;
        pendingBreaks += inPass && pending;
        adjacentDraws += adjacent;
        if (inPass && !pending && adjacent) {
            ++isolatedDraws;
            isolatedGbuffer += gbuffer;
        }
    }
    unsigned vbMerged{}, vbStream{}, vbTracked{}, shaderClamps{}, shaderPrivate{}, shaderReads{}, shaderWrites{};
    unsigned native_sets{}, native_images{}, prefix_slots{};
    unsigned geometry{}, resident{}, calls{}, keys{}, readonly{}, negative{}, hud{}, checks{}, changed{}, snapshots{};
    unsigned long long pool_bytes{}, copied{}, hashed{};
    std::chrono::steady_clock::time_point start=std::chrono::steady_clock::now();
    void Tick(unsigned frame) {
        if (!calls) first_frame=frame;
        if ((++calls & 1023) || std::chrono::steady_clock::now()-start < std::chrono::seconds(5)) return;
        std::printf("ER223 native sets=%u images=%u prefix_slots=%u\n", native_sets, native_images, prefix_slots);
        std::printf("Elden210 binds=%u geometryReissues=%u residentHits=%u prepKeys=%u sameRead=%u noWrite=%u hud=%u atlas=%u changed=%u bytes=%llu snapshots=%u copied=%llu poolBytes=%llu\n",
            calls,geometry,resident,keys,readonly,negative,hud,checks,changed,hashed,snapshots,copied,pool_bytes);
        std::printf("ER211 window frames=%u elapsed=%.3f draws=%u tested=%u optimized=%u depth=%u gbuffer=%u color=%u\n",
            frame-first_frame,std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count(),
            draws,tested,optimized,groups[0],groups[1],groups[2]);
        std::printf("ER211 ranges mergedVB=%u streamVB=%u trackedVB=%u shaderClamps=%u private=%u arenaRO=%u arenaRW=%u\n",
            vbMerged,vbStream,vbTracked,shaderClamps,shaderPrivate,shaderReads,shaderWrites);
        std::printf("ER211 draw probes=%u pendingInPass=%u adjacent=%u isolatedInPass=%u isolatedGB=%u\n",
            drawTests,pendingBreaks,adjacentDraws,isolatedDraws,isolatedGbuffer);
        std::printf("ER211 additional slices=%u bytes=%llu clean=%u\n",slices,slice_bytes,clean);
        std::printf("ER211 slice candidates=%u open=%u formatted=%u fallback=%u\n",
                    slice_candidates, slice_open, slice_formatted, slice_fallback);
        if (geometry) geometry_log.Report();
        *this=Stats{};
    }
};
inline thread_local Stats stats;
}
