// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden210.h"
#include <cassert>
#include "video_core/renderer_vulkan/elden_dynamic_slice.h"
#include "video_core/renderer_vulkan/elden211.h"
int main() {
    using namespace Er211;
    constexpr auto cap = 6ull << 20;
    static_assert(DynamicSlice(1<<20,cap-(1<<20),true,true,true,true));
    static_assert(!DynamicSlice(16384,0,true,true,true,true));
    static_assert(!DynamicSlice((1<<20)+1,0,true,true,true,true));
    static_assert(!DynamicSlice(16385,cap-16384,true,true,true,true));
    static_assert(!DynamicSlice(16385,~0ull,true,true,true,true));
    for (unsigned flags=0;flags<16;++flags)
        assert(DynamicSlice(65536,0,flags&1,flags&2,flags&4,flags&8)==(flags==15));
    static_assert(!KeepSource(0xb572822e,nullptr) && !KeepSource(0x9c0e8998,"0"));
    static_assert(KeepSource(0xb572822e,"1") && KeepSource(0x9c0e8998,"1"));
    static_assert(KeepSource(0x8822fc3b,"1") && KeepSource(0x0709c795,"1"));
    static_assert(!KeepSource(0xffffffff,"1"));
    static_assert(Target(0x4e76b84d,false,0) && !Target(0x4e76b84d,true,3));
    static_assert(Target(0x0709c795,false,2) && !Target(0x0709c795,false,1));
    static_assert(Target(0x9c0e8998,true,3) && !Target(0x9c0e8998,false,3));
    // Word framing tests, not valid standalone shaders.
    std::uint32_t words[]={0x07230203,0,0,0,0,65536+54,65536+5380,65536+62,65536+128,65536+56};
    auto a=Inspect(words);
    assert(a.valid && a.demotes==1 && a.stores==1 && a.ops==3);
    words[8]=65536+317;
    assert(Candidate(a,Inspect(words)));
    words[6]=65536+8;
    assert(!Candidate(a,Inspect(words)));
    words[6]=0;
    assert(!Inspect(words).valid);
    std::uint32_t stores[]={0x07230203,0,0,0,0,65536+54,4*65536+59,10,20,7,
                            3*65536+62,20,1,3*65536+62,21,2,65536+56};
    assert(Inspect(stores).stores==1);
    stores[9]=3; // Output
    assert(Inspect(stores).stores==2);
    stores[9]=7; stores[11]=22; // unknown pointer
    assert(Inspect(stores).stores==2);
    Er210::Stats stats;
    stats.Draw(false,false,0);
    stats.Draw(true,false,0);
    for (unsigned i=0;i<3;++i) stats.Draw(true,true,i);
    assert(stats.draws==5 && stats.tested==4 && stats.optimized==3);
    for (auto count:stats.groups) assert(count==1);
    Er210::GeometryLog log;
    for(unsigned i=0;i<720;i++)
        log.Add(0x12345678,0x12345679,i%4,(i%360)>=180,i%90==0);
    const auto& x=log.entries[0];
    assert(x.count==720 && x.none==180 && x.front==180 && x.back==180 && x.both==180);
    assert(x.clockwise==360 && x.killed==8);
    for(unsigned i=1;i<=100;i++) log.Add(0x12345678,i,2,false,false);
    assert(log.used==64 && log.overflow==37);
    log.Add(0x12345678,0x12345679,0,false,false);
    assert(log.entries[0].count==721 && log.overflow==37);
    log.Report();
    assert(log.used==0 && log.overflow==0 && log.entries[0].count==0);
}
