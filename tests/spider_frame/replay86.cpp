// SPDX-License-Identifier: GPL-2.0-or-later
// ARM64 host replay. No Vulkan time, emulated game logic or phone FPS inferred.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <vector>
#include <vk_draw_pipe.h>
#include "video_core/spider_flow.h"
#include "video_core/renderer_vulkan/vk_readback_overlap.h"
using namespace std::chrono;
struct State {
    unsigned count{};
    uint64_t digest{};
    static void record(void* p, const u8* data, u32 size) {
        auto& s=*static_cast<State*>(p);
        unsigned seq;
        memcpy(&seq,data,4);
        assert(seq==s.count && size==128);
        ++s.count;
        for (unsigned i=0;i<size;i+=4) {
            unsigned v;
            memcpy(&v,data+i,4);
            s.digest=(s.digest*33)^v;
        }
    }
};
int main(int argc,char** argv) {
    assert(argc==4);
    unsigned draws=atoi(argv[1]),mode=atoi(argv[2]),period=atoi(argv[3]);
    State s;
    Vulkan::DrawPipe q(State::record,&s,true);
    constexpr unsigned size[]={319488,65536};
    std::vector<u8> staging(size[0]);
    std::vector<u8> src[2],dst[2];
    for(unsigned i:{0u,1u}) {src[i].resize(size[i]);dst[i].resize(size[i]);}
#ifdef CANDIDATE
    SpiderFlow::SceneReads gate{mode};
    for(unsigned f=1;f<1495;f++) assert(!gate.Flip(f,32,false));
    for(unsigned f=1495;f<1518;f++) assert(!gate.Flip(f,draws,false));
    assert(!gate.Select(true,false) && !gate.Select(false,true));
    assert(gate.Flip(1518,draws,false)==(mode!=0));
#endif
    unsigned issued=0,copies=0;
    std::vector<double> times;
    constexpr unsigned frames=144;
    auto copy=[&](unsigned i){memcpy(dst[i].data(),src[i].data(),size[i]);++copies;};
    for(unsigned f=1;f<=frames;f++) {
        auto t=steady_clock::now();
        for(unsigned d=0;d<draws;d++) {
            auto b=q.Begin(128);
            memset(b,f,128);
            memcpy(b,&issued,4);
            ++issued;
            q.Commit(128);
            if (d%103==102) q.Drain();
            if (d%411==410) std::this_thread::sleep_for(microseconds(12));
        }
        q.Drain();
        assert(s.count==issued);
        for (unsigned i:{0u,1u}) {
            memset(src[i].data(),f,size[i]);
#ifdef CANDIDATE
            assert(!gate.CanWatch(!i,i));
            if (gate.Select(!i,i)) {
                memcpy(staging.data(),src[i].data(),size[i]);
                // Simulate an intervening write: the fence must publish the newest version.
                const bool changed=(f+i)%period==0;
                if (changed) src[i][0]^=1;
                const bool reused=Vulkan::ReadbackOverlap::CanReuseLinearCopy(
                    f, f+1, i+1, i+1, !changed);
                if (!reused) copy(i);
                else { memcpy(dst[i].data(),staging.data(),size[i]); ++copies; }
            } else
#else
            if (mode>i && (f+i)%period==0) src[i][0]^=1;
#endif
            copy(i);
            assert(!memcmp(src[i].data(),dst[i].data(),size[i]));
            s.digest=(s.digest*33)^dst[i].front();
            s.digest=(s.digest*33)^dst[i].back();
        }
        if(f>16) times.push_back(duration<double,std::milli>(steady_clock::now()-t).count());
    }
    assert(copies==frames*2);
    std::sort(times.begin(),times.end());
    double total=0;
    for(auto n:times)total+=n;
    printf("%llu %u %.6f %.6f %.6f\n",(unsigned long long)s.digest,copies,total/times.size(),times[121],times[126]);
}
