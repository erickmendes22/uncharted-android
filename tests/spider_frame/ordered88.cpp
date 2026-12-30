// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the CPU publication contract. The GPU timeline and host copies
// are synthetic. A wake from a graphics prefix cannot satisfy a guest EOP.
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>
#include "video_core/amdgpu/retirement_event.h"
#include "video_core/renderer_vulkan/vk_readback_overlap.h"
#include "video_core/spider_flow.h"

static void Check(unsigned mode, unsigned width) {
    SpiderFlow::SceneReads gate{mode};
    for (unsigned f=600; f<624; ++f) gate.Flip(f, 2150, false);
    constexpr unsigned copies = 288;
    const unsigned bytes[]{319488, unsigned(SpiderFlow::FenceBytes(width,128,width,65536))};
    assert(bytes[1] == width*256);
    std::vector<unsigned char> backing(319490,0xcd), staged(319488);
    std::atomic<unsigned> issued{}, complete{};
    BbRetire::Event progress;
    std::jthread worker([&] {
        for (unsigned i=0; i<copies; ++i) {
            while (issued.load(std::memory_order_acquire)==i) issued.wait(i);
            const unsigned surface=i%2;
            const auto n=bytes[surface];
            const auto value=static_cast<unsigned char>(i*37+17);
            const bool changed=(i/2)%4==0;
            const bool mismatch=(i/2)%4==1;
            const bool submitted=(i/2)%4!=2;
            assert(!gate.CanWatch(!surface,surface));
            const bool pre=gate.Select(!surface,surface);
            if (pre) std::fill_n(staged.begin(),n,value ^ (changed || mismatch));
            const auto tick=2*i+1;
            const bool reuse=Vulkan::ReadbackOverlap::CanReuseLinearCopy(
                pre?tick:0,tick+submitted,surface+1,surface+1+mismatch,!changed);
            assert(reuse==(pre && !changed && !mismatch && submitted));
            for (unsigned j=0; j<i%6; ++j) progress.Publish();
            if (reuse) std::copy_n(staged.begin(),n,backing.begin()+1);
            else std::fill_n(backing.begin()+1,n,value);
            complete.store(i+1,std::memory_order_release);
            progress.Publish();
        }
    });
    for (unsigned i=0; i<copies; ++i) {
        const auto n=bytes[i%2];
        backing[n+1]=0xcd;
        issued.store(i+1,std::memory_order_release);
        issued.notify_one();
        const bool retired=progress.Resume([]{return true;},[]{return false;},
            [&]{return complete.load(std::memory_order_acquire)>i;});
        assert(retired && complete.load()==i+1);
        assert(backing.front()==0xcd && backing[n+1]==0xcd);
        for (unsigned j=1; j<=n; ++j)
            assert(backing[j]==static_cast<unsigned char>(i*37+17));
    }
}
int main() {
    for (unsigned mode=0; mode<=2; ++mode)
        for (unsigned width:{128u,256u}) Check(mode,width);
    std::puts("Ordered publication checks passed, 1728 copies.");
}
