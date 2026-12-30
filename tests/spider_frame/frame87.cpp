// SPDX-License-Identifier: GPL-2.0-or-later
// Linux CPU replay. .86 and .87 each include their own AOT dispatcher.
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
    allocs=3;plt=true;setup();
    Sink sink{dw};Vulkan::DrawPipe pipe(Sink::draw,&sink,true);
    std::atomic<unsigned> posted{},published{},ready{};
    std::barrier start(3),end(3);
    std::vector<uint8_t> staging(385024),backing(385024);
    uint64_t hm=1,hr=1,hc=1;
    const unsigned total=n+5;
    std::vector<double> times[5];
    double cpu[4]{};
    std::jthread main_thread([&]{
        // 0 reproduces the observed CPU6 co-residency; 2 is a no-conflict
        // control. 1 applies the production mask to the initial pool.
        if(policy==1){
            cpu_set_t mask{};
            assert(BbAndroidCpu::MainOutsideRender(allowed,cpus[2],cpus[3],mask));
            assert(!sched_setaffinity(0,sizeof(mask),&mask));
        } else place(policy==0?2:0);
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
        place(1);
        unsigned seq=0;
        SpiderFlow::SceneReads gate{mode};
        for(unsigned f=1495;f<=1518;f++)gate.Flip(f,draws,false);
        for(unsigned f=0;f<total;f++){
            start.arrive_and_wait();auto t=ns();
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
    place(2);
    for(unsigned f=0;f<total;f++){
        job=0;hash=1;field(28)=field(48)=field(56)=0;
        posted.store(0);
        auto begin=Clock::now();start.arrive_and_wait();
        while(ready.load()<f+1)ready.wait(f);
        auto t=ns();
        for(unsigned d=0;d<draws;){
            unsigned stop=std::min(d+12,draws);limit=uint64_t(jobs)*stop/draws;
            word(0x503e6f8)=job;word(0x503e66c)=limit;word(RenderState)=job<limit?1:2;
            while(word(RenderState)==1){
                reg(RAX)=1;reg(RDI)=0;reg(RSI)=reg(RBX);reg(RDX)=reg(R15);
                call(PollRenderJobs.offset,RenderReturn-5);call(PauseEntry,RenderReturn);
            }
            hr=kernel(hr^hash,rw*(stop-d));posted.store(stop);posted.notify_one();d=stop;
        }
        assert(job==jobs&&field(48)==jobs*allocs);
        cpu[1]=(ns()-t)/1e6;end.arrive_and_wait();
        if(f>=5){times[0].push_back(ms(Clock::now()-begin));for(int i=0;i<4;i++)times[i+1].push_back(cpu[i]);}
    }
    cmd.join();main_thread.join();assert(sink.seq==draws*total&&published.load()==2*total);
    for(auto& ts:times)std::sort(ts.begin(),ts.end());
    printf("RESULT %llu",(unsigned long long)(hm^hr^hc^sink.h));
    for(auto& ts:times)printf(" %.5f",ts[n/2]);
    printf(" %.5f %.5f\n",times[0][n*95/100],times[0].back());
    return 0;
}
}
int main(int argc,char**argv){return LaneTest::bench(argc,argv);}
