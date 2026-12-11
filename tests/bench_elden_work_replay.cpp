// SPDX-License-Identifier: GPL-2.0-or-later
// Replay of aggregate log loads, not an Adreno benchmark or a captured trace.
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "video_core/renderer_vulkan/elden_draw_work.h"

namespace {
struct Window { unsigned line, draws, breaks; double texture_ms, hot_ps_ms, other_depth_ms; };
// Turnip V39, 0.1.46, 1024x576, 20261211-130512 log. CPU/GPU windows
// are nearby, not frame-aligned. Graphics bind counts are rounded proxies;
// some pipeline compiles remain. Hot PS totals use only listed G-buffer labels.
constexpr Window windows[] = {{1014,1535,334,2.023,5.238,1.275},
    {1120,1551,308,2.434,5.609,1.125},{1217,1515,295,2.626,6.001,1.120}};
struct Scenario { unsigned repeat_pct, covered_pixels; double bind_us, texture_fraction, fragment_fraction, depth_fraction; };
// All fractions/latencies are sensitivity assumptions, NOT device measurements.
constexpr Scenario scenarios[] = {{20,2,0.25,0.15,0.40,0.0},
    {50,3,0.60,0.30,0.60,0.10},{80,4,1.00,0.50,0.80,0.25}};
struct Draw { unsigned handle; bool reset; };
struct Result { unsigned binds{}; std::uint64_t checksum{}; };
std::vector<Draw> MakeTrace(const Window& w, const Scenario& s) {
    std::vector<Draw> draws; draws.reserve(w.draws);
    std::uint32_t rng=0x9e3779b9u; unsigned handle=1;
    for (unsigned i=0;i<w.draws;++i) {
        const bool reset = i==0 || i*w.breaks/w.draws != (i-1)*w.breaks/w.draws;
        rng=rng*1664525u+1013904223u;
        if (reset || (rng >> 16)%100 >= s.repeat_pct) handle=handle%128+1;
        draws.push_back({handle,reset});
    }
    return draws;
}
Result Replay(const std::vector<Draw>& draws, bool optimize) {
    Vulkan::EldenWork::GraphicsBindMemo<unsigned> memo;
    Result r; unsigned bound=0;
    for (const auto& d:draws) {
        if (d.reset) { memo.Invalidate(); bound=0; }
        if (memo.ShouldBind(d.handle,optimize)) { bound=d.handle; ++r.binds; }
        assert(bound==d.handle);
        r.checksum+=bound;
    }
    return r;
}
// Idealized fragment invocation accounting at 1024x576. One invocation per
// occupied 2x2 quad vs one per covered pixel; no claim about tile/driver costs.
double FragmentReduction(unsigned pixels) {
    std::uint64_t full=0, coarse=0;
    for (unsigned y=0;y<576;y+=2) for (unsigned x=0;x<1024;x+=2) {
        const unsigned mask=((1u<<pixels)-1u);
        full+=std::popcount(mask); coarse+=mask!=0;
    }
    assert(full==std::uint64_t(1024*576/4)*pixels);
    return full ? 1.0-double(coarse)/double(full) : 0.0;
}
}
int main() {
    assert(FragmentReduction(1)==0.0 && FragmentReduction(2)==0.5 && FragmentReduction(4)==0.75);
    for(const auto& w:windows) for(const auto& s:scenarios) {
        const auto draws=MakeTrace(w,s);
        const auto baseline=Replay(draws,false), optimized=Replay(draws,true);
        assert(baseline.binds==w.draws && baseline.checksum==optimized.checksum);
        const unsigned removed=baseline.binds-optimized.binds;
        assert(removed<=w.draws-w.breaks);
        const auto start=std::chrono::steady_clock::now();
        std::uint64_t checksum=0;
        for(unsigned n=0;n<1000;++n) checksum+=Replay(draws,true).binds;
        const auto us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/1000;
        assert(checksum==1000ull*optimized.binds);
        const double cpu_bind=removed*s.bind_us/1000.0;
        const double texture_elapsed=w.texture_ms*s.texture_fraction;
        const double gpu_vrs=w.hot_ps_ms*s.fragment_fraction*FragmentReduction(s.covered_pixels);
        const double gpu_depth=w.other_depth_ms*s.depth_fraction;
        std::printf("window=%u repeat=%u%% removed=%u/%u replay_us=%.3f CPU_EST bind=%.3f texture_elapsed=%.3f combined_hypothesis=%.3f GPU_EST vrs=%.3f depth=%.3f total=%.3f ms\n",
            w.line,s.repeat_pct,removed,w.draws,us,cpu_bind,texture_elapsed,cpu_bind+texture_elapsed,gpu_vrs,gpu_depth,gpu_vrs+gpu_depth);
    }
    std::puts("PASS: aggregate draw replay preserves bound pipeline; 2x2 coverage model checked. Estimates conditional on assumptions, not device gains.");
}
