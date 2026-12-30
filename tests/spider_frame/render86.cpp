// SPDX-License-Identifier: GPL-2.0-or-later
// Real dispatcher, AArch64 import ABI, wait/retirement and DrawPipe.
// The guest units are synthetic C++ functions, not game code. No GPU model.
#include <barrier>
#include <cassert>
#include <chrono>
#include <cmath>
#include <vector>
#include <vk_draw_pipe.h>
#include "guest_cpu_aot.cpp"
extern "C" uintptr_t runtime_mutex_resolve(const char*);
extern "C" int runtime_thread_priority(){return 700;}
namespace Frame {
using namespace bbaot;
using Clock=std::chrono::steady_clock;
using namespace SpiderWait;
constexpr uint32_t reserve=0x1549560,room=0x15498a0,view=0x126c000;
alignas(64) uint64_t arena[10],object[4],stack[1024];
unsigned job,limit,allocs;
bool plt;
uint64_t hash;
auto& reg(unsigned i){return self->s->gregs[i];}
uint32_t& word(unsigned off){return *reinterpret_cast<uint32_t*>(E.base+off);}
uint32_t& field(unsigned off){return *reinterpret_cast<uint32_t*>((uintptr_t)arena+off);}
void push(uint64_t pc) {
    reg(RSP)-=8;
    *(uint64_t*)reg(RSP)=E.base+pc;
}
void pop(GuestState* s,uint64_t result){
    s->gregs[RAX]=result;
    s->rip=*(uint64_t*)s->gregs[RSP];
    s->gregs[RSP]+=8;
}
// Independently expressed reference leaves for the common allocation case.
template<int kind> [[gnu::noinline]] void leaf(GuestState* s) {
    const auto p=s->gregs[RDI];
    if constexpr(kind==2){pop(s,*(uint64_t*)(p+16));return;}
    auto r=[&](unsigned off)->uint32_t& {return *(uint32_t*)(p+off);};
    uint64_t a=std::max<uint64_t>(r(32),s->gregs[kind?RSI:RDX]);
    uint64_t x=(r(28)+a-1)&-a;
    if constexpr(kind==1){pop(s,x>=r(24)?0:r(24)-x);return;}
    uint64_t end=x+s->gregs[RSI];
    assert(end<=r(16));
    r(28)=end;
    r(56)=std::max(r(56),r(28));
    ++r(48);
    pop(s,*(uint64_t*)(p+8)+x);
}
void call(uint64_t offset,uint64_t ret) {
    push(ret);
    self->s->rip=E.base+offset;
    bbr_dispatch(self->s,E.base+offset);
    assert(self->s->rip==E.base+ret);
}
[[gnu::noinline]] void step(GuestState* s){
    reg(RDI)=E.base+0x503e6e0;
    call(plt?0x27ee210:E.stub_base-E.base,0x15ab60e);
    if(reg(RAX)){assert(SpiderCpuWait::JobBusy(reg(RAX)));pop(s,0);return;}
    hash=(hash*65537u)^job;
    for(unsigned i=0;i<allocs;i++){
        reg(RDI)=(uintptr_t)arena;
        reg(RSI)=16ull<<((job+i)&1);
        call(room,0x2200);
        hash^=reg(RAX);
        reg(RDI)=(uintptr_t)arena;
        reg(RDX)=reg(RSI);
        reg(RSI)=16+((job+i)&63);
        call(reserve,0x2300);
        hash+=reg(RAX);
    }
    reg(RDI)=(uintptr_t)object;
    call(view,0x2400);
    hash^=reg(RAX);
    reg(RDI)=E.base+0x503e6e0;
    call(plt?0x27edf20:E.stub_base+16-E.base,0x15ab62e);
    assert(reg(RAX)==0);
    word(0x503e6f8)=++job;
    if(job==limit)word(RenderState)=2;
    pop(s,0);
}
void pauseUnit(GuestState* s){ bbr_dirty_entry(s,PauseEntry); }
void setup(){
    E.size=96ul<<20;
    E.base=(uintptr_t)mmap(nullptr,E.size,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    assert(E.base!=(uintptr_t)MAP_FAILED);
    static void* stubs[]={(void*)runtime_mutex_resolve("K-jXhbt2gn4#I#J"),(void*)runtime_mutex_resolve("2Z+PpY6CaJg#I#J")};
    assert(stubs[0]&&stubs[1]);
    E.stub_base=E.base+E.size+4096;E.stub_bytes=32;E.stub_fns=stubs;
    for(unsigned i=0;i<2;i++){
        const uintptr_t p=E.base+(i?0x27edf20:0x27ee210);
        const unsigned char jump[]={0xff,0x25,2,0,0,0};
        memcpy((void*)p,jump,6);
        *(uint64_t*)(p+8)=E.stub_base+16*i;
    }
    static UnitEntry units[]={{view,leaf<2>},{PollRenderJobs.offset,step},{reserve,leaf<0>},{room,leaf<1>},{PauseEntry,pauseUnit}};
    E.units=units;E.count=5;
    static uint8_t dirty[5]{},extra[5]{};
    E.dirty_flags=dirty;E.extra=extra;
    E.aligned_count=PauseEntry/16+1;
    E.aligned_targets=new UnitFn[E.aligned_count]();
    assert(BuildTable());
    Current();
    reg(RSP)=(uintptr_t)(stack+900);
    reg(R13)=E.base+RenderState;
    word(0x503e6f0)=1;
    roles.store(Render);native_pause.store(true);short_render_retry=true;
    DirtyOne(4);
    arena[1]=0x80000000ull;object[2]=81;
    field(16)=field(24)=1u<<30;field(32)=16;
#ifdef CANDIDATE
    // Synthetic contents, real signature length, exact range and installation.
    readable_segments.emplace_back(0,E.size);
    static const uint64_t ends[]={view+5,PollRenderJobs.offset+0x21c,reserve+0x161,room+43,PauseEntry+0x29};
    static const uint64_t hashes[5]{};
    E.ends=ends;E.ehashes=hashes;
    Signature fixture[3]={ArenaAlloc,ArenaRoom,ObjectView};
    for(auto& sig:fixture) sig.hash=Fnv((const unsigned char*)(E.base+sig.offset),sig.size);
    assert(!Matches(ArenaAlloc)&&Matches(fixture[0]));
    auto& last=*(unsigned char*)(E.base+reserve+0x160);
    last=1;assert(!Matches(fixture[0]));last=0;
    InstallRenderLeaves(fixture);
    assert(leaf_mask.load()==7&&CurrentUnitFn(2)==DispatchLeaf<0>);
    CodeChanged(reserve+0x160,reserve+0x161);
    assert(leaf_mask.load()==6&& !RenderLeaf<0>(self->s));
    InstallRenderLeaves(fixture);
    assert(leaf_mask.load()==6);
    SetUnitFn(2,leaf<0>);
    InstallRenderLeaves(fixture);
    assert(leaf_mask.load()==7);
    for(int n=0;n<32768;n++){
        reg(RDI)=(uintptr_t)arena;reg(RSI)=1+(n%127);reg(RDX)=1ull<<(n%12);
        field(28)=n*37;field(48)=n;field(56)=n*38;
        uint64_t before[10],after[10];
        memcpy(before,arena,sizeof arena);
        push(0x2300);
        GuestState copy=*self->s;
        leaf<0>(&copy);memcpy(after,arena,sizeof arena);memcpy(arena,before,sizeof arena);
        assert(RenderLeaf<0>(self->s));
        assert(!memcmp(after,arena,sizeof arena)&&reg(RAX)==copy.gregs[RAX]&&reg(RSP)==copy.gregs[RSP]&&self->s->rip==copy.rip);
        push(0x2200);copy=*self->s;leaf<1>(&copy);
        assert(RenderLeaf<1>(self->s)&&reg(RAX)==copy.gregs[RAX]);
    }
    field(52)=1;assert(!RenderLeaf<0>(self->s));field(52)=0;
    field(16)=0;assert(!RenderLeaf<0>(self->s));field(16)=1u<<30;
    self->s->_pad1=1;assert(!RenderLeaf<0>(self->s));self->s->_pad1=0;
    RoutePause(4,DispatchPause,saved_pause);
    render_poll=step;
#endif
}
struct Consumer {
    uint64_t sum{};
    unsigned count{};
    static void read(void* ctx,const u8* p,u32 len){
        auto& c=*(Consumer*)ctx;unsigned id;memcpy(&id,p,4);
        assert(id==c.count++&&len==128);
        for(unsigned k=0;k<len;k+=4){unsigned x;memcpy(&x,p+k,4);c.sum=c.sum*31+x;}
    }
};
double ms(Clock::duration t){return std::chrono::duration<double,std::milli>(t).count();}
int run(int argc,char** argv){
    assert(argc==6);
    const unsigned draws=atoi(argv[1]), jobs=atoi(argv[2]),frames=atoi(argv[4]),other=atoi(argv[5]);
    allocs=atoi(argv[3]);
    plt=getenv("FRAME_PLT")!=nullptr;
    setup();
    std::barrier start(3),done(3);
    // Some frames have queue gaps. The producer publishes only a tail
    // index, just as for a queue update without a render phase change.
    const unsigned gaps=getenv("FRAME_GAPS")?atoi(getenv("FRAME_GAPS")):0;
    assert(gaps<=draws/12);
    wait_stats=true;
    std::atomic<unsigned> request{},ack{};
    std::jthread producer;
    if(gaps) producer=std::jthread([&]{
        auto* t=Current();
        alignas(16) uint64_t frame[64]={};
        auto host=[&](unsigned index){
            t->s->gregs[RSP]=(uintptr_t)&frame[32];
            frame[32]=E.base+(index?0x15ab62e:0x15ab60e);
            t->s->gregs[RDI]=E.base+0x503e6e0;
            HostCall(t->s,StubFunction(E.stub_base+16*index),t);
            assert(t->s->gregs[RAX]==0);
        };
        for(unsigned i=0;i<(frames+6)*gaps;++i){
            while(!request.load())request.wait(0);
            host(0);
            __atomic_store_n(&word(0x503e66c),request.load(),__ATOMIC_RELEASE);
            host(1);
            request.store(0);
            ack.store(i+1);ack.notify_one();
        }
    });
    Consumer c;
    Vulkan::DrawPipe pipe(Consumer::read,&c,true);
    const unsigned total=frames+6;
    std::vector<uint64_t> src(25*131072,754),dst(src.size()),surface(385024/8);
    std::atomic<unsigned> posted{};
    uint64_t aux=0;
    std::jthread main([&]{
        for(unsigned f=0;f<total;f++){
            start.arrive_and_wait();
            memcpy(dst.data(),src.data(),src.size()*8);
            aux+=dst[f];done.arrive_and_wait();
        }
    });
    std::jthread commands([&]{
        unsigned seq=0;
        for(unsigned f=0;f<total;f++){
            start.arrive_and_wait();
            unsigned at=0;
            while(at<draws){
                auto n=posted.load(std::memory_order_acquire);
                if(n==at){posted.wait(n);continue;}
                for(;at<n;at++){
                    auto p=pipe.Begin(128);memset(p,at,128);memcpy(p,&seq,4);seq++;pipe.Commit(128);
                }
            }
            pipe.Drain();
            memcpy(surface.data(),src.data(),385024);
            done.arrive_and_wait();
        }
    });
    std::vector<double> v,parked;
    uint64_t render=1;unsigned issued=0;
    for(unsigned f=0;f<total;f++){
        job=0;hash=1;field(28)=field(48)=field(56)=0;
        posted.store(0);
        render_wait.stats={};
        auto begin=Clock::now();
        start.arrive_and_wait();
        for(unsigned d=0;d<draws;){
            unsigned end=std::min(d+12,draws);
            limit=uint64_t(jobs)*end/draws;
            word(0x503e6f8)=job;word(0x503e66c)=limit;word(RenderState)=job<limit?1:2;
            if(end*gaps/draws>d*gaps/draws){
                word(0x503e66c)=job;
                request.store(limit);request.notify_one();
                ++issued;
                while(word(RenderState)==1 && !RenderJobsPending()) call(PauseEntry,RenderReturn);
                while(ack.load()!=issued)ack.wait(issued-1);
            }
            while(word(RenderState)==1){
                reg(RAX)=1;reg(RDI)=0;reg(RSI)=reg(RBX);reg(RDX)=reg(R15);
                call(PollRenderJobs.offset,RenderReturn-5);
                call(PauseEntry,RenderReturn);
            }
            for(unsigned i=d;i<end;i++){
                for(unsigned j=0;j<other;j++)render=(render^(render>>13))*0x9e3779b1ULL+hash+j;
            }
            posted.store(end,std::memory_order_release);posted.notify_one();d=end;
        }
        done.arrive_and_wait();
        if(f>=6)v.push_back(ms(Clock::now()-begin));
        if(f>=6)parked.push_back(render_wait.stats.parked_ns*1e-6);
        assert(job==jobs&&field(48)==jobs*allocs&&reg(RSP)==(uintptr_t)(stack+900));
    }
    commands.join();main.join();
    assert(src==dst&&c.count==draws*total&&surface.back()==754);
    std::sort(v.begin(),v.end());
    std::sort(parked.begin(),parked.end());
    printf("FRAME %llu %.5f %.5f %.5f %.5f\n",(unsigned long long)(hash^render^aux^c.sum^field(56)),v[frames/2],v[frames*95/100],v[frames*99/100],parked[frames/2]);
    return 0;
}
}
#ifndef SPIDER_FRAME_LIBRARY
int main(int argc,char**argv){return Frame::run(argc,argv);}
#endif
