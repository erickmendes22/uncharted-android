// SPDX-License-Identifier: GPL-2.0-or-later
// Linux CPU replay. .86 and candidate each include their own AOT dispatcher.
// Model the observed placement, not the affinity Android might choose later.
#define SPIDER_FRAME_LIBRARY
#include "render86.cpp"
#include "bbport_android_cpu.h"
#include "video_core/renderer_vulkan/vk_readback_overlap.h"
#include "video_core/spider_flow.h"
#include <sched.h>
namespace LaneTest {
using namespace Frame;
using namespace SpiderWait;
int cpus[4];
void place(int i) {
    cpu_set_t mask{}; CPU_SET(cpus[i],&mask);
    assert(!sched_setaffinity(0,sizeof(mask),&mask));
}
uint64_t ns() {
    timespec t{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    return t.tv_sec*1000000000ull+t.tv_nsec;
}
uint64_t kernel(uint64_t x,unsigned n) {
    for(unsigned i=0;i<n;++i)x=(x^(x>>13))*0x9e3779b1ULL+i;
    return x;
}
struct Sink {
    unsigned work,seq{};
    uint64_t h=1,cpu{};
    static void draw(void* ctx,const u8* packet,u32 len){
        auto& s=*(Sink*)ctx;
        if(!s.seq)place(3);
        unsigned id;memcpy(&id,packet,4);
        assert(len==128&&id==s.seq++);
        auto t=ns(); s.h=kernel(s.h^id,s.work);s.cpu+=ns()-t;
    }
};
int bench(int argc,char** argv){
    assert(argc==11);
    unsigned draws=atoi(argv[1]),jobs=atoi(argv[2]),n=atoi(argv[3]),serial=atoi(argv[4]);
    int policy=atoi(argv[5]);unsigned mode=atoi(argv[6]);
    unsigned mw=atoi(argv[7]),rw=atoi(argv[8]),cw=atoi(argv[9]),dw=atoi(argv[10]);
    cpu_set_t allowed{};assert(!sched_getaffinity(0,sizeof(allowed),&allowed));
    int k=0;for(int i=0;i<CPU_SETSIZE&&k<4;i++)if(CPU_ISSET(i,&allowed))cpus[k++]=i;
    assert(k==4);
    assert(n>=1 && draws>=2 && jobs>=draws && mode<=2 && serial<=100);
    allocs=3;plt=true;setup();
    // The old replay wrote every queue tail on the consumer and never parked.
    // A dedicated producer publishes through the registered guest mutex.
    unsigned gaps=getenv("FRAME_GAPS")?atoi(getenv("FRAME_GAPS")):2;
    assert(gaps<=draws/12);
    std::atomic<unsigned> issued{},acked{};
    unsigned ticket=0;
    unsigned tail=0;
    wait_stats=true;
    cpu_samples=false;
    Sink sink{dw};Vulkan::DrawPipe pipe(Sink::draw,&sink,true);
    std::atomic<unsigned> posted{},published{},ready{};
    std::barrier start(3),end(3);
    std::vector<uint8_t> staging(385024),backing(385024);
    uint64_t hm=1,hr=1,hc=1;
    const unsigned total=n+5;
    std::vector<double> times[6];
    double cpu[4]{};
    std::jthread producer([&]{
        if(!gaps)return;
        // Inherit the original mask by default. Sharing the Main CPU here
        // is a stress control, not how the Android worker must be placed.
        if (std::getenv("FRAME_PRODUCER_SHARED")) place(0);
        auto* thread=Current();
        alignas(16) uint64_t stack_slots[64]={};
        auto host=[&](unsigned i){
            auto* state=thread->s;
            state->gregs[RSP]=(uintptr_t)&stack_slots[32];
            stack_slots[32]=E.base+(i?0x15ab62e:0x15ab60e);
            state->gregs[RDI]=E.base+0x503e6e0;
            HostCall(state,StubFunction(E.stub_base+16*i),thread);
            assert(state->gregs[RAX]==0);
        };
        for(unsigned i=0;i<total*gaps;++i){
            issued.wait(i,std::memory_order_acquire);
            host(0);
            __atomic_store_n(&word(0x503e66c),tail,__ATOMIC_RELEASE);
            host(1);
            acked.store(i+1,std::memory_order_release);
            acked.notify_one();
        }
    });
    std::jthread main_thread([&]{
        // Diagnostic controls only. Both binaries use the same placement.
        assert(policy>=0 && policy<=5);
        place(policy==0?2:0);
        for(unsigned f=0;f<total;f++){
            start.arrive_and_wait();auto t=ns();
            hm=kernel(hm,mw*serial/100);
            ready.store(f+1);ready.notify_one();
            const auto rest=mw-mw*serial/100;
            for(unsigned part=0;part<2;part++){
                hm=kernel(hm,part?rest-rest/2:rest/2);
                const auto goal=2*f+part+1;
                while(published.load(std::memory_order_acquire)<goal)
                    WaitAfterWorkRetry(stream_poll_retry,stream_poll_event,goal,false,"Replay result",
                                       SpiderCpuWait::ResultRetryNs);
                const unsigned off=part?319488:0,len=part?65536:319488;
                assert(backing[off]==uint8_t(goal)&&backing[off+len-1]==uint8_t(goal));
                hm^=backing[off];
            }
            cpu[0]=(ns()-t)/1e6;end.arrive_and_wait();
        }
    });
    std::jthread cmd([&]{
        place(policy==3?2:policy==4?3:1);
        unsigned seq=0;
        SpiderFlow::SceneReads gate{mode};
        for(unsigned f=1495;f<=1518;f++)gate.Flip(f,draws,false);
        for(unsigned f=0;f<total;f++){
            start.arrive_and_wait();auto t=ns();
            // Migrate command work between the ordinary, Render and DrawRec CPUs.
            if(policy==5)place(1+f%3);
            for(unsigned at=0;at<draws;){
                auto limit=posted.load();if(at==limit){posted.wait(at);continue;}
                while(at<limit){
                    hc=kernel(hc^seq,cw);
                    auto p=pipe.Begin(128);memset(p,at,128);memcpy(p,&seq,4);++seq;pipe.Commit(128);++at;
                    if(at!=draws/2&&at!=draws)continue;
                    unsigned part=at==draws,off=part?319488:0,len=part?65536:319488;
                    unsigned goal=2*f+part+1;
                    bool early=gate.Select(!part,part);
                    if(early)memset(staging.data()+off,goal,len);
                    pipe.Drain();
                    if(!early||!Vulkan::ReadbackOverlap::CanReuseLinearCopy(goal,goal+1,part,part,f%3!=0))
                        memset(staging.data()+off,goal,len);
                    memcpy(backing.data()+off,staging.data()+off,len);
                    published.store(goal,std::memory_order_release);
                    stream_poll_event.PublishAll();
                }
            }
            cpu[2]=(ns()-t)/1e6;cpu[3]=sink.cpu/1e6;sink.cpu=0;end.arrive_and_wait();
        }
    });
    // Bursts of competing work in addition to a no-contention control.
    std::atomic<bool> done{};
    std::jthread pressure([&]{
        if(policy!=1)return;
        place(2);
        while(!done.load(std::memory_order_acquire)){
            const auto t=ns();
            while(ns()-t<800000 && !done.load(std::memory_order_relaxed))bb_cpu_relax();
            std::this_thread::sleep_for(std::chrono::microseconds(160));
        }
    });
    place(2);
    uint64_t gap_ns=0, gap_max=0;
    for(unsigned f=0;f<total;f++){
        job=0;hash=1;field(28)=field(48)=field(56)=0;
        posted.store(0);
        auto begin=Clock::now();start.arrive_and_wait();
        while(ready.load()<f+1)ready.wait(f);
        auto render_begin=Clock::now();auto t=ns();
        for(unsigned d=0;d<draws;){
            unsigned stop=std::min(d+((d+f)%3==0?5u:11u),draws);limit=uint64_t(jobs)*stop/draws;
            word(0x503e6f8)=job;word(0x503e66c)=limit;word(RenderState)=job<limit?1:2;
            if(stop*gaps/draws!=d*gaps/draws){
                assert(limit>job);
                const auto since=Clock::now();
                word(0x503e66c)=job;
                tail=limit;
                issued.store(++ticket,std::memory_order_release);
                issued.notify_one();
                while(word(RenderState)==1 && !RenderJobsPending())call(PauseEntry,RenderReturn);
                acked.wait(ticket-1,std::memory_order_acquire);
                assert(acked.load()==ticket && word(0x503e66c)==limit);
                if(f>=5){
                    uint64_t dt=duration_cast<std::chrono::nanoseconds>(Clock::now()-since).count();
                    gap_ns+=dt;gap_max=std::max(gap_max,dt);
                }
            }
            while(word(RenderState)==1){
                reg(RAX)=1;reg(RDI)=0;reg(RSI)=reg(RBX);reg(RDX)=reg(R15);
                call(PollRenderJobs.offset,RenderReturn-5);call(PauseEntry,RenderReturn);
            }
            hr=kernel(hr^hash,rw*(stop-d));posted.store(stop);posted.notify_one();d=stop;
        }
        assert(job==jobs&&field(48)==jobs*allocs);
        cpu[1]=(ns()-t)/1e6;const double elapsed=ms(Clock::now()-render_begin);end.arrive_and_wait();
        if(f>=5){times[5].push_back(elapsed-cpu[1]);times[0].push_back(ms(Clock::now()-begin));for(int i=0;i<4;i++)times[i+1].push_back(cpu[i]);}
    }
    assert(ticket==total*gaps);
    producer.join();
    printf("PROFILE %d %u %d %d %d %d %d\n",policy,gaps,
           std::getenv("FRAME_PRODUCER_SHARED")!=nullptr,cpus[0],cpus[1],cpus[2],cpus[3]);
    printf("QUEUE pub=%u mean_ms_per_frame=%.5f max_ms=%.5f parks=%u timeouts=%u\n",
           ticket,gap_ns/1e6/n,gap_max/1e6,render_wait.stats.parks,render_wait.stats.timeouts);
    done.store(true);pressure.join();cmd.join();main_thread.join();assert(sink.seq==draws*total&&published.load()==2*total);
    for(auto& ts:times)std::sort(ts.begin(),ts.end());
    printf("RESULT %llu",(unsigned long long)(hm^hr^hc^sink.h));
    for(auto& ts:times)printf(" %.5f",ts[n/2]);
    printf(" %.5f %.5f\n",times[0][n*95/100],times[0].back());
    return 0;
}
}
int main(int argc,char**argv){return LaneTest::bench(argc,argv);}
