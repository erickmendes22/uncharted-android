#include "er239_vertices.h"
#include "video_core/renderer_vulkan/er239.h"
#include "video_core/renderer_vulkan/elden_record_queue.h"
#include <cassert>
#include <array>
#include <vector>
#include <thread>
#include <functional>
#include <cstdio>
#include <random>
#include <algorithm>
struct Bits {
    std::array<bool,256> b{};
    bool AnyInRange(unsigned a,unsigned z)const{return std::any_of(b.begin()+a,b.begin()+z,[](bool x){return x;});}
};
struct Desc{uint64_t data[4];};
struct Cmd {
    unsigned n;
    unsigned* step;
    void setVertexInputEXT(unsigned nb,const Desc* b,unsigned na,const Desc* a) {
        assert((*step)++==0&&nb==n&&na==n&&b[n-1].data[0]==n&&a[0].data[1]==33);
    }
    void bindVertexBuffers2(unsigned first,unsigned count,const uint64_t* buf,const uint64_t* off,const uint64_t* sz,std::nullptr_t) {
        assert((*step)++==1&&!first&&count==n);
        for(unsigned i=0;i<count;i++)assert(buf[i]==i&&off[i]==n-i&&sz[i]==n+i);
    }
};
struct Chunk{
    Chunk* queue_next{};
    alignas(8) std::byte bytes[4096];
    size_t size=0;
    unsigned count=0,seq=0;
    std::function<void(Cmd)> run;
    void* AllocateRecordData(size_t n,unsigned a){assert(a==8&&n<=sizeof bytes);size=n;return bytes;}
    template<class T>void RecordGuest(T f){run=f;}
    size_t Size(){return size;}
    bool Empty(){return !size;}
};
int main(){
    for(unsigned i=0;i<1000;i++)for(unsigned flags=0;flags<16;flags++)
        assert(Er239::Feed(i,flags&1,flags&2,flags&4,flags&8)==(!flags&&i>=48&&i<96));
    Er239::Delivery probe;
    unsigned fired=0;
    for(unsigned t=0;t<30000;++t)if(probe.Probe(t)){
        assert(t>=1500&&t<=12000&&t%1000==500);
        ++fired;
    }
    assert(fired==11);
    for(unsigned i=0;i<1000;i++)for(unsigned flags=0;flags<16;flags++)
        assert(Er239::Feed(i,flags&1,flags&2,flags&4,flags&8,true)==(!flags&&i<96));
    for(unsigned slot=0;slot<4;slot++)for(unsigned bit=0;bit<256;bit++){
        Bits gpu{},wr{};Er239::FaultPairs h{};
        for(unsigned i=8;i>0;i--){
            assert(!h.Expand(0u-i,slot*64,gpu,wr));
            assert(!h.Expand(0u-i,(slot^1)*64,gpu,wr));
        }
        gpu.b[bit]=true;
        assert(h.Expand(0,slot*64,gpu,wr)==(bit/64!=(slot^1)));
        std::swap(gpu,wr);
        assert(h.Expand(1,slot*64,gpu,wr)==(bit/64!=(slot^1)));
        assert(!h.Expand(2,slot*64,gpu,wr));
    }
    for(int round=0;round<8;round++){
        EldenCpu::RecordQueue<Chunk> queue;
        std::vector<std::unique_ptr<Chunk>> full;
        auto current=queue.Acquire();
        unsigned received=0;
        std::thread t([&]{queue.Run([&](Chunk& c){
            unsigned step=0;assert(c.seq==received++);c.run({c.count,&step});assert(step==2);c.size=0;c.run={};
        });});
        for(unsigned i=0;i<32768;i++){
            unsigned n=1+i%32;
            Desc b[32]{},a[32]{};uint64_t buf[32],off[32],sz[32];
            b[n-1].data[0]=n;a[0].data[1]=33;
            for(unsigned k=0;k<n;k++){buf[k]=k;off[k]=n-k;sz[k]=n+k;}
            current->count=n;current->seq=i;
            Er239::Vertex(*current,std::span<const Desc>(b,n),std::span<const Desc>(a,n),n,buf,off,sz);
            b[n-1].data[0]=0;std::fill_n(buf,n,333);
            queue.Publish(full,current);
            if(i%271==0){queue.Drain();assert(received==i+1&&!queue.Bytes());}
        }
        queue.Drain();queue.Close();t.join();assert(received==32768);
    }
    puts("PASS vertex payload ownership/order, 262144 publications, drain, shutdown, 16000 feed cases, fault guards");
}
