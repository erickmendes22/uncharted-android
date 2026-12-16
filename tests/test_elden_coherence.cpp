// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <array>
#include <random>
#include <set>
#include <vector>
#include <algorithm>
#include "video_core/texture_cache/elden_coherence.h"
#include "video_core/texture_cache/elden_tiles.h"
using namespace EldenCoherence;
int main() {
    struct Att {unsigned image_view;};
    struct State { Att color_attachments[8]; unsigned num_color_attachments; };
    ColorStores<unsigned> tracker;
    std::set<unsigned> ref;
    std::mt19937 gen(209);
    for(unsigned t=0;t<100000;t++){
        State s{};
        s.num_color_attachments=1+gen()%8;
        bool conflict=false;
        for(unsigned i=0;i<s.num_color_attachments;++i){
            auto v=s.color_attachments[i].image_view=gen()%128;
            if(v && ref.count(v)) conflict=true;
        }
        bool ordered=tracker.Begin(s);
        assert(ordered || !conflict);
        assert(tracker.count<=32);
        if(ordered)ref.clear();
        for(auto a:s.color_attachments)if(a.image_view)ref.insert(a.image_view);
    }
    for(unsigned t=0;t<16384;t++){
        unsigned offset=gen()%8192, n=gen()%8192;
        bool ok=offset && n && offset+n<=8192;
        assert(InteriorWrite(4096,8192,4096+offset,n,true,false)==ok);
        assert(!InteriorWrite(4096,8192,4096+offset,n,true,true));
        assert(!InteriorWrite(4096,8192,4096+offset,n,false,false));
    }
    assert(!InteriorWrite(0,8192,99,UINT64_MAX,true,false));
    assert(StreamMesh(1048576,11u<<20,true));
    assert(!StreamMesh(1048576,(11u<<20)+1,true));
    assert(!StreamMesh(1048576,0,false));
    for(unsigned n:{4096u,65536u,131072u}){
        std::vector<unsigned char> guest(n,42), ring(n);
        if(Snapshot(true,true,true,false))ring=guest;
        std::fill(guest.begin(),guest.end(),77);
        assert(ring.front()==42 && ring.back()==42);
        assert(!Snapshot(true,false,true,true));
    }
    // Update one internal region of a compressed atlas, re-linearize, check
    // every block against the independent Morton index including the edges.
    for(unsigned b:{8u,16u}){
        const unsigned w=128,h=64;
        std::vector<unsigned char> src(w*h*b),dst(src.size());
        for(unsigned t=0;t<64;t++){
            unsigned at=4096*(1+gen()%(src.size()/4096-1));
            std::fill_n(src.begin()+at,4096,t+1);
            assert(InteriorWrite(0,src.size(),at,4096,true,false));
            if(b==8)EldenTiles::Linearize<8>(src.data(),dst.data(),w,h);
            else EldenTiles::Linearize<16>(src.data(),dst.data(),w,h);
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++){
                unsigned j=(y/8*(w/8)+x/8)*64;
                for(unsigned k=0;k<3;k++)j+=(((x>>k)&1)+2*((y>>k)&1))<<(2*k);
                assert(!std::memcmp(&dst[(y*w+x)*b],&src[j*b],b));
            }
        }
    }
}
