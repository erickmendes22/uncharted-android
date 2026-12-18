// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_versioned_input.h"
#include "video_core/renderer_vulkan/er239.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
using namespace Vulkan::EldenInstance;
struct Desc {
    U buffer, offset, range;
    bool operator==(const Desc&) const = default;
};
struct Job { Desc source,destination; U pipeline,layout,tick; };
int main() {
    std::mt19937 rng(239);
    using Data=std::array<unsigned,Bytes/4>;
    std::array<Data,32> snapshots;
    std::array<Job,32> jobs;
    Data original{},deferred{};
    unsigned reads=0,total=0,saved=0;
    Shape s{4096,65536,Bytes,Bytes,45,1,1,64,2880,true,true,true};
    for(unsigned mask=0;mask<32;mask++)
        assert(Accept(s,mask&1,mask&2,mask&4,mask&8,mask&16)==(mask==31));
    for(auto limit:{0u,2879u,2881u}) {auto bad=s;bad.limit=limit;assert(!bad.Valid());}
    auto alias=s;alias.dst=alias.src+Bytes-4;assert(!alias.Valid());
    assert(Slice(0,0,{0,Bytes+4,16,16,719,1,1,true})==Bytes);
    assert(!Slice(0,0,{0,Bytes+4,16,16,720,1,1,true}));
    assert(!Slice(0,0,{0,Bytes+4,16,16,0,1,1,false}));
    assert(!Slice(0,0,{0,Bytes+4,16,16,0,1,0,true}));
    for(unsigned trial=0;trial<1024;trial++){
        const unsigned n=1+rng()%32;
        for(unsigned i=0;i<n;i++){
            jobs[i]={{1,Bytes*i,Bytes},{2,4096,Bytes},9,10,trial};
            for(auto& w:snapshots[i])w=rng();
            for(unsigned g=0;g<45;g++)for(unsigned t=0;t<64;t++)
                original[g*64+t]=snapshots[i][g*64+t];
            for(unsigned a=0;a<16;a++){
                const unsigned start=rng()%2880,words=1+rng()%(2880-start);
                Fetch f{4096+4*start,4*words,4,4,0,words,1,true};
                assert(Slice(4096,Bytes*i,f)==4*words);
                assert(std::equal(original.begin()+start,original.begin()+start+words,
                                  snapshots[i].begin()+start));
                ++reads;
            }
        }
        assert(Er239::FirstRestore(jobs,n,false)==0);
        unsigned first=Er239::FirstRestore(jobs,n,true);
        assert(first==n-1);
        for(unsigned i=first;i<n;i++)deferred=snapshots[i];
        assert(original==deferred);
        saved+=first;total+=n;
        if(n>1)for(unsigned k=0;k<9;k++){
            auto changed=jobs;
            auto& j=changed[rng()%(n-1)];
            switch(k){
            case 0:j.tick++;break;
            case 1:j.pipeline++;break;
            case 2:j.layout++;break;
            case 3:j.destination.offset+=4;break;
            case 4:j.destination.buffer++;break;
            case 5:j.source.buffer=j.destination.buffer;break;
            case 6:j.source.range--;break;
            case 7:j.destination.range--;break;
            case 8:j.source.offset++;break;
            }
            assert(!Er239::FirstRestore(changed,n,true));
        }
    }
    std::printf("PASS randomized eligible restores %u saved %u reads %u final buffers 1024\n",total,saved,reads);
}
