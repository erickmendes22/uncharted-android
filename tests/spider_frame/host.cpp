#include "guest_cpu.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
using U=unsigned;
using Q=unsigned long long;
using Clock=std::chrono::steady_clock;
extern "C" Q scene(void*,void*,U,U,U,void(*)(U,U));
extern "C" {
void runtime_report(){}
void runtime_mutex_init_stats(){}
int runtime_fiber_describe(char*,size_t,uint64_t){return 0;}
int runtime_mutex_register_args(const void*){return 0;}
int runtime_self_register_args(const void*){return 0;}
int runtime_libc_register_args(const void*){return 0;}
int runtime_clock_register_args(const void*){return 0;}
int runtime_sema_register_args(const void*){return 0;}
}

// Only pin test workers, preserving the runner's allowed set.
static void pin(unsigned index) {
    cpu_set_t allowed;
    if(sched_getaffinity(0,sizeof allowed,&allowed) || CPU_COUNT(&allowed)<4) return;
    for(int i=0;i<CPU_SETSIZE;++i) if(CPU_ISSET(i,&allowed) && index--==0) {
        CPU_ZERO(&allowed); CPU_SET(i,&allowed);
        if(sched_setaffinity(0,sizeof allowed,&allowed)) std::abort();
        return;
    }
}
static std::atomic<U> batch;
static void publish(U count,U) {
    batch.store(count,std::memory_order_release);
    batch.notify_one();
}
static void ignore(U,U) {}
static double ms(Clock::duration t){return std::chrono::duration<double,std::milli>(t).count();}
static void initialize(U* a,U role) {
    U x=349+role;
    auto rand=[&](){x=x*1664525u+1013904223u;return x^(x>>16);};
    for(U i=0;i<32768;i++){
        auto p=a+i*32;
        p[0]=(i+1)&32767; p[1]=(i+1+(rand()%23))&32767;
        p[2]=rand(); p[3]=rand();
        for(U j=4;j<16;j++){
            float f=(rand()%128)*(j<8?0.5f:j<12?0.00390625f:0.015625f);
            memcpy(p+j,&f,sizeof f);
        }
        for(U j=16;j<32;j++) p[j]=rand();
    }
}
extern "C" void inspect_guest(uintptr_t);
int main(int argc,char **argv) {
    if(argc!=6) return 2;
    std::setvbuf(stdout,nullptr,_IOLBF,0);
    U draws=atoi(argv[2]), visits[2]={(U)atoi(argv[3]),(U)atoi(argv[4])},frames=atoi(argv[5]);
    if(!draws || !frames || !visits[0] || !visits[1]) return 3;
    std::ifstream file(argv[1],std::ios::binary);
    void* code=mmap(nullptr,65536,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    if(code==MAP_FAILED || !file) return 4;
    file.read((char*)code,65536);
    if(file.gcount()<=0 || file.gcount()==65536 || mprotect(code,65536,PROT_READ|PROT_EXEC)) return 5;
    if(guest_cpu_init()) return 6;
    auto cb=guest_host_function((const void*)publish,"publish",GUEST_ABI_SYSV);
    std::barrier start(4),end(4);
    std::vector<U> backing[2],output[2];
    U *nodes[2];
    std::array<double,3> times{};
    std::array<Q,2> sums{};
    for(U role:{0u,1u}){
        if(getenv("PAGE_MODEL")) {
            constexpr size_t len=32768*128;
            void *area=mmap(nullptr,len,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
            if(area==MAP_FAILED) return 19;
            if(getenv("TEST_HUGE") && madvise(area,len,MADV_HUGEPAGE)) return 20;
            nodes[role]=(U*)area;
        } else {
            backing[role].resize(32768*32);
            nodes[role]=backing[role].data();
        }
        initialize(nodes[role],role);
        output[role].resize(draws*64);
    }
    // The host copy worker is concurrent. Scale from 21.7 MiB of texture
    // staging in the captured window. This does not measure a GPU or driver.
    std::vector<U> upload(5688524,0x1952), staging(upload.size());
    constexpr U warmup=10;
    U total=warmup+frames;
    auto worker=[&](U role){
        pin(role);
        uint64_t args[]={(uintptr_t)nodes[role],(uintptr_t)output[role].data(),
                         draws,visits[role],role,cb};
        for(U frame=0;frame<total;frame++){
            start.arrive_and_wait();
            auto t=Clock::now();
            sums[role]=guest_call((uintptr_t)code,args,6);
            times[role]=ms(Clock::now()-t);
            if(frame==0 && role && getenv("DUMP_GUEST")) inspect_guest((uintptr_t)code);
            end.arrive_and_wait();
        }
    };
    std::thread main_worker(worker,0),render_worker(worker,1),copy_worker([&]{
        pin(2);
        for(U frame=0;frame<total;frame++){
            start.arrive_and_wait();
            auto t=Clock::now();
            U done=0;
            while(done<draws){
                U ready=batch.load(std::memory_order_acquire);
                if(ready==done){ batch.wait(done,std::memory_order_acquire);continue; }
                if(ready<done||ready>draws) std::abort();
                size_t first=upload.size()*done/draws, last=upload.size()*ready/draws;
                for(U j=done;j<ready;j++) if(output[1][j*64+3]!=j) std::abort();
                upload[first]=output[1][(ready-1)*64];
                memcpy(staging.data()+first,upload.data()+first,(last-first)*sizeof(U));
                done=ready;
            }
            times[2]=ms(Clock::now()-t);
            end.arrive_and_wait();
        }
    });
    pin(3);
    std::vector<double> samples[4];
    for(U frame=0;frame<total;frame++){
        batch.store(0,std::memory_order_relaxed);
        auto begin=Clock::now();
        start.arrive_and_wait();
        end.arrive_and_wait();
        double elapsed=ms(Clock::now()-begin);
        if(!frame){
            for(U r:{0u,1u}){
                std::vector<U> check(32768*32),packets(draws*64);
                initialize(check.data(),r);
                Q expected=scene(check.data(),packets.data(),draws,visits[r],r,ignore);
                if(expected!=sums[r]||!std::equal(check.begin(),check.end(),nodes[r])||packets!=output[r]){
                    printf("oracle mismatch %u %llx %llx\n",r,expected,sums[r]);return 10;
                }
            }
        }
        if(frame>=warmup) {
            for(U r:{0u,1u,2u}) samples[r].push_back(times[r]);
            samples[3].push_back(elapsed);
        }
    }
    main_worker.join();render_worker.join();copy_worker.join();
    if(upload!=staging) return 11;
    // Check the full final arrays as well as the guest's two return values.
    // This runs outside the timed region.
    for(U r:{0u,1u}) {
        for(size_t i=0;i<32768*32;i++) sums[r]=(sums[r]^nodes[r][i])*1099511628211ULL;
        for(auto word:output[r]) sums[r]=(sums[r]^word)*1099511628211ULL;
    }
    printf("RESULT %u %u %u %llx %llx",draws,visits[0],visits[1],sums[0],sums[1]);
    for(auto& v:samples){
        std::sort(v.begin(),v.end());
        printf(" %.4f %.4f %.4f",v[frames/2],v[frames*95/100],v[frames*99/100]);
    }
    puts("");
    fflush(stdout);
    _exit(0);
}
