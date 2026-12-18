#include <algorithm>
#include <bit>
#include <cassert>
#include <utility>
#include <random>
#include <cstdio>
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/renderer_vulkan/er239.h"
#include "video_core/renderer_vulkan/elden_workload.h"
using VideoCore::RegionBits;
int main(){
    Er239::FaultPairs pairs;
    std::mt19937 rng(239);
    for(unsigned i=0;i<100000;i++){
        RegionBits gpu{},cpu{},w{};
        for(unsigned j=0;j<i%5;j++){gpu.Set(rng()%256);w.Set(rng()%256);}
        unsigned a=(rng()%4)*64,other=a^64;
        bool expand=pairs.Expand(i/4,a,gpu,w);
        if(expand)assert(!gpu.AnyInRange(other,other+64)&&!w.AnyInRange(other,other+64));
        unsigned first=expand?(a&~127u):a;
        EldenWorkload::ExpandCpuFault(cpu,gpu,w,first,first+(expand?128:64));
        for(unsigned j=0;j<256;j++)
            assert(cpu.Get(j)==(!gpu.Get(j)&&!w.Get(j)&&((j/64==a/64)||(expand&&j/64==other/64))));
    }
    for(unsigned pattern=0;pattern<3;pattern++){
        Er239::FaultPairs history;
        unsigned old=0,now=0,extra=0;
        for(unsigned f=0;f<4096;f++){
            RegionBits cpu{},gpu{},w{};
            unsigned mask=pattern==0?15:pattern==1?1u<<(f%4):1+(rng()%15);
            for(unsigned k=0;k<4;k++)if(mask&(1<<k)){
                ++old;
                if(cpu.Get(k*64))continue;
                ++now;
                bool expand=history.Expand(f,k*64,gpu,w);
                unsigned first=expand?(k&~1u)*64:k*64;
                EldenWorkload::ExpandCpuFault(cpu,gpu,w,first,first+(expand?128:64));
                w=cpu;
            }
            for(unsigned k=0;k<4;k++)if(!(mask&(1<<k))&&cpu.Get(k*64))extra+=64;
        }
        printf("pattern %u baseline %u candidate %u extra_dirty_pages %u\n",pattern,old,now,extra);
    }
}
