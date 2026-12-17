// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_vertex_copy.h"
#include "video_core/renderer_vulkan/elden_draw_pool.h"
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
    Bindings<int,U> memo;
    int vb[]{1,2}; U offsets[]{16,32}, sizes[]{32,64};
    auto again=[&]{return memo.Repeat(vb,offsets,sizes,2);};
    assert(!again() && again());
    offsets[1]++; assert(!again());
    sizes[0]++; assert(!again());
    vb[1]++; assert(!again() && again());
    memo.Invalidate(); assert(!again());
    assert(!memo.Repeat(vb,offsets,sizes,1));
    assert(!memo.Repeat(vb,offsets,sizes,33));
    Pending<int> p;
    assert(!p.Add({1,1,0,16}) && !p.Add({1,2,0,3}));
    assert(p.Add({1,2,0,16}));
    assert(p.Hits(2,15,2) && !p.Hits(2,15,1) && !p.Hits(2,16+Bytes,1));
    assert(!p.Add({1,2,0,20}) && !p.Add({2,3,0,8}));
    int b=2;
    U off=20;
    assert(!p.Redirect(b,off,Bytes));
    assert(p.Redirect(b,off,Bytes-4) && b==1 && off==4);
    assert(p.Add({3,2,64,16}) && p.count==1);
    b=2;off=16;
    assert(p.Redirect(b,off,Bytes) && b==3 && off==64);
    for (unsigned i=1;i<16;++i) assert(p.Add({1,2,0,16+i*Bytes}));
    assert(!p.Add({1,2,0,16+16*Bytes}));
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
