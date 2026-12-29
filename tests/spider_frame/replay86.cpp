// SPDX-License-Identifier: GPL-2.0-or-later
// ARM64 host replay. No Vulkan time, emulated game logic or phone FPS inferred.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <vector>
#include <vk_draw_pipe.h>
#include "video_core/spider_flow.h"
#include "video_core/renderer_vulkan/vk_spider_demand_readbacks.h"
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
    Vulkan::SpiderDemandReadbacks pending;
    constexpr unsigned size[]={319488,65536};
    constexpr uint64_t base[]={0x1185b0d000,0x1185b5b100};
    std::vector<u8> src[2],dst[2];
    for(unsigned i:{0u,1u}) {src[i].resize(size[i]);dst[i].resize(size[i]);}
#ifdef CANDIDATE
    SpiderFlow::SceneReads gate{mode};
    for(unsigned f=600;f<624;f++) gate.Flip(f,draws,false);
#endif
    unsigned issued=0,copies=0,tracked=0;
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
            if (gate.Select(!i,i) && gate.Allow(!i,i,pending.Contains(i))) {
                Vulkan::SpiderDemandReadbacks::Changes changes;
                if (!pending.Contains(i)) assert(pending.Track(i,base[i],size[i],changes));
                gate.Deferred(!i); ++tracked;
            } else
#endif
            copy(i);
            if (f==frames || (f+i)%period==0) {
                auto a=base[i]+(f*719u)%size[i];
                if (pending.MayContain(a,1)) {
                    auto changes=pending.Resolve(a,1);
                    for(auto id:changes.images) copy(id);
                    pending.UnwatchComplete(changes.unwatch_pages);
                }
                assert(!memcmp(src[i].data(),dst[i].data(),size[i]));
            }
        }
        if(f>16) times.push_back(duration<double,std::milli>(steady_clock::now()-t).count());
    }
    assert(!pending.PendingImages());
    if (mode==2 && period==1) {
#ifdef CANDIDATE
        assert(tracked==18);
#endif
    }
    std::sort(times.begin(),times.end());
    double total=0;
    for(auto n:times)total+=n;
    printf("%llu %u %.6f %.6f %.6f\n",(unsigned long long)s.digest,copies,total/times.size(),times[121],times[126]);
}
