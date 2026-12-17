// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_vertex_copy.h"
#include "video_core/renderer_vulkan/elden_draw_pool.h"
#include "video_core/renderer_vulkan/elden_pair.h"
#include <cassert>
#include <vector>
#include <thread>
struct Example {
    enum { Pending, Ready };
    std::atomic<int> state{Pending};
    unsigned num_stages{};
    struct { bool valid{}; } vertex;
    std::uint64_t reg_checksum{};
};
int main() {
    using namespace EldenVertex;
    constexpr U hash=0x1e6ae314b47784b1ULL;
    static_assert(Kernel(hash,13,8,1,64,1,1,true));
    static_assert(!Kernel(hash,13,8,1,32,1,1,true));
    static_assert(!Kernel(hash,13,8,1,64,1,1,false));
    static_assert(!Kernel(hash+1,13,8,1,64,1,1,true));
    static_assert(Linear(0x24004) && Linear(0x25fac) && !Linear(0x27004));
    static_assert(!Linear(0x824004) && !Linear(0x24005));
    static_assert(Aligned(0, 16) && Aligned(4, 0));
    static_assert(!Aligned(1, 0) && !Aligned(4, 2));
    static_assert(!Aligned(~U{} - 3, 0) && !Aligned(0, ~U{} - 3));
    EldenPair::Pairs samples;
    // Guard must ignore low load, missing copies and mismatched opportunity counts.
    for (int i = 0; i < 50; ++i) {
        assert(!samples.guard.Observe(2, 300, 60, 60));
        assert(!samples.guard.Observe(2, 2000, 0, 0));
        assert(!samples.guard.Observe(2, 2000, 60, 40));
    }
    assert(!samples.guard.count);
    for (unsigned i = 0; i < 80; ++i) {
        // A faster active time alone must not hide a regression in total time.
        const double gap = i < 16 || i >= 32 ? 4.0 : 1.0;
        const auto tag = [&](bool b) { return EldenPair::Choice{i+1, true, true, b}; };
        const EldenPair::Pairs::Sample a{tag(false), 16, 2, 2050, 60};
        const EldenPair::Pairs::Sample b{tag(true), 15.8, gap, 2050, 61};
        samples.Add(i & 1 ? a : b);
        samples.Add(i & 1 ? b : a);
        assert(samples.guard.off == (i >= 63));
    }
    EldenCpu::DrawPool<Example> pool;
    auto run=[&]{
        for (unsigned i=0;i<1000;++i) {
            std::vector<U> stamps((i*71)%1031+1,i+1);
            auto block=pool.Acquire(stamps);
            for (unsigned j=0;j<stamps.size();++j) {
                auto& d=block[j];
                assert(d.state==Example::Pending && !d.vertex.valid && !d.num_stages &&
                       d.reg_checksum==i+1);
                d.state=Example::Ready; d.vertex.valid=true; d.num_stages=2;
            }
            pool.Release(std::move(block),stamps.size());
        }
    };
    std::jthread a(run), b2(run);
    run();
}
