// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/er223_read.h"
#include "video_core/renderer_vulkan/er223_pending.h"
#include "video_core/renderer_vulkan/elden_candidate.h"
#include <cassert>
#include <random>
#include <vector>
#include <cstdio>
#include <algorithm>
struct Back {struct {int layout,access_mask,pl_stage;}state{1,2,3};std::vector<int> subresource_states;};
struct Image {bool scene_proxy{};struct {bool storage{},render_target{};}usage;struct {struct{bool is_depth{};}props;} info;Back *backing;};
int main(){
    for(unsigned m=0;m<256;++m){
        Back b{}; Image i{};i.backing=&b;i.scene_proxy=m&1;i.usage.storage=m&2;i.usage.render_target=m&4;i.info.props.is_depth=m&8;
        if(m&16)b.subresource_states.push_back(1);
        if(m&32)b.state.layout=0;
        if(m&64)b.state.access_mask=4;
        if(m&128)b.state.pl_stage=9;
        assert(Elden223::SameNativeRead(i,1,3,2)==(m==0));
    }
    setenv("BB_ELDEN_PROFILE221","0",1);
    for (const char* value : {"", "0", "1", "10", "true"}) {
        setenv("BB_ELDEN_NATIVE_READ223",value,1);
        assert(EldenCandidate::Standalone("BB_ELDEN_NATIVE_READ223") ==
               (value[0]=='1' && !value[1]));
    }
    for (unsigned mask=0; mask<65536; ++mask) {
        for (bool mixed : {false,true}) for (bool enabled : {false,true}) {
            Elden223::ReadPrefix p(enabled,16);
            for(unsigned i=0;i<16;++i)
                if(p.whole && (mask&(1u<<i))) p.Stop(i,mixed);
            unsigned expected=0;
            while(expected<16 && !(mask&(1u<<expected))) ++expected;
            assert(p.whole==(enabled && !mask));
            assert(p.end==((enabled && (mixed || !mask)) ? expected : 0u));
        }
    }
    puts("PASS 262144 ordered native prefixes and isolated mode");
    using U=std::uint64_t;
    struct Write {U a,b,seq;};
    Elden223::PendingMiss cache;
    std::vector<Write> writes;
    std::mt19937 rng(2223);
    unsigned hits=0;
    for(U n=1;n<=500000;++n){
        if(n%41==0){
            cache.Invalidate();
            U start=(rng()%100)*1024;
            writes.push_back({start,start+1+rng()%4096,n});
        }
        if(n%64==0)std::erase_if(writes,[&](auto w){return w.seq+1024<=n;});
        U a=(rng()%64)*1024,bytes=1+(rng()%4)*256;
        auto& e=cache.Slot(a,bytes);
        bool hazard=std::ranges::any_of(writes,[&](auto w){return w.a<a+bytes&&a<w.b&&w.seq+1024>n;});
        if(cache.Hit(e,a,bytes)){++hits;assert(!hazard);}
        if(!hazard)e={a,bytes,cache.serial};
    }
    assert(hits>0);
    cache.serial=UINT64_MAX;
    cache.Invalidate();
    for(auto& e:cache.table)assert(!cache.Hit(e,e.address,e.bytes));
    printf("PASS 256 image states and 500000 pending queries, %u hits\n",hits);
}
