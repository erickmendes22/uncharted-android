#include <cassert>
#include <cstdio>
#include <chrono>
#include <array>
#include "bbport_android_cpu.h"
#include "bbport_gc_budget_policy.h"
#include "bbport_frame_pacing.h"

static void TestRenderCpuPlacement() {
 using BbAndroidCpu::Core;
 using BbAndroidCpu::RenderMask;
 constexpr std::array dual_prime{Core{2,800,3500},Core{3,800,3500},Core{4,800,3500},
                                Core{5,800,3500},Core{6,800,3500},Core{7,800,3500},
                                Core{8,1024,4300},Core{10,1024,4300}};
 auto mask=RenderMask(dual_prime);
 assert(CPU_COUNT(&mask)==2 && CPU_ISSET(8,&mask) && CPU_ISSET(10,&mask));
 auto single_prime=dual_prime;
 for (unsigned i=0;i<4;++i) single_prime[i].capacity=420;
 single_prime[6].capacity=800;
 mask=RenderMask(single_prime);
 assert(CPU_COUNT(&mask)==4 && CPU_ISSET(6,&mask) && CPU_ISSET(7,&mask) &&
        CPU_ISSET(8,&mask) && CPU_ISSET(10,&mask));
 auto fallback=dual_prime;
 for (auto& core : fallback) core.capacity=0;
 mask=RenderMask(fallback);
 assert(CPU_COUNT(&mask)==2 && CPU_ISSET(8,&mask) && CPU_ISSET(10,&mask));
 fallback[1].max_khz=0;
 mask=RenderMask(fallback);
 assert(CPU_COUNT(&mask)==0);
 for (auto& core : fallback) core.max_khz=3500;
 mask=RenderMask(fallback);
 assert(CPU_COUNT(&mask)==0);
 mask=RenderMask(std::span(dual_prime).first<4>());
 assert(CPU_COUNT(&mask)==0);
 assert(BbAndroidCpu::RenderCoresContended(800'000'000,300'000'000,120));
 assert(!BbAndroidCpu::RenderCoresContended(800'000'000,100'000'000,120));
 assert(!BbAndroidCpu::RenderCoresContended(200'000'000,100'000'000,20));
 std::puts("CPU placement: PASS (dual-prime, single-prime, offline gaps and fallback)");
}

int main(){
 TestRenderCpuPlacement();
 using namespace BbGcBudgetPolicy;
 int relaxed=0;
 auto d=Step(4096*MiB,4096*MiB,0,800*MiB,0,0,-1,relaxed);
 assert(d.bytes==3840*MiB && d.short_memory);
 d=Step(4096*MiB,4096*MiB,0,400*MiB,0,0,-1,relaxed);assert(d.bytes==3584*MiB);
 d=Step(1100*MiB,4096*MiB,0,400*MiB,0,0,-1,relaxed);assert(d.bytes==1024*MiB);
 d=Step(4096*MiB,4096*MiB,3500*MiB,400*MiB,0,0,-1,relaxed);assert(d.bytes==4096*MiB);
 d=Step(4096*MiB,4096*MiB,0,4096*MiB,4096*MiB,200*MiB,-1,relaxed);assert(d.bytes==3584*MiB);
 d=Step(4096*MiB,4096*MiB,0,4096*MiB,0,0,16,relaxed);assert(d.bytes==3584*MiB);
 relaxed=0;for(int i=0;i<4;++i){d=Step(2048*MiB,4096*MiB,0,4096*MiB,0,0,0,relaxed);assert(d.bytes==2048*MiB);}
 d=Step(2048*MiB,4096*MiB,0,4096*MiB,0,0,0,relaxed);assert(d.bytes==2176*MiB);
 d=Step(4000*MiB,4096*MiB,0,4096*MiB,0,0,0,relaxed);assert(d.bytes==4096*MiB && !d.short_memory);
 using namespace std::chrono;const steady_clock::time_point now{seconds(200)};const auto period=nanoseconds(33333333);
 auto next=BbFramePacing::Next(now+seconds(150),now,period);assert(next==now+period); // movie debt cannot survive
 next=BbFramePacing::Next(now-period*2,now,period);assert(next==now+period-period/16); // no very early frame after a late one
 assert(BbFramePacing::Next(now,now,nanoseconds(0))==now);
 std::puts("Mobile policies: PASS (RAM/swap/PSI pressure, usage floor, slow bounded recovery, post-movie pacing)");
}
