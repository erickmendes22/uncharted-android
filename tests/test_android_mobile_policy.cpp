#include <cassert>
#include <cstdio>
#include <chrono>
#include <array>
#include "bbport_android_cpu.h"
#include "bbport_gc_budget_policy.h"
#include "bbport_frame_pacing.h"

static void TestRenderCpuPlacement() {
 {
    using namespace BbAndroidCpu;
    std::array<std::uint64_t,90> samples{};
    for (unsigned i = 0; i < 24; ++i) samples[i] = 24-i;
    assert(FrameP95(std::span{samples}.first(24)) == 23);
    samples.fill(42);
    assert(FrameP95(std::span{samples}.first(90)) == 42);
    RenderLoad w{};
    w.frame_ns = 39'800'000;
    w.draws = 2705;
    w.cpu[GuestRender] = {34'250'000,170'000};
    w.cpu[Recorder] = {21'290'000,3'870'000};
    w.cpu[Command] = {10'260'000,13'680'000};
    w.cpu[Main] = {16'940'000,550'000};
    assert(GuestLimited(w) && !RecorderLimited(w));
    std::array<cpu_set_t, RenderRoleCount> allowed{};
    std::array<Core, 8> cores{};
    for (unsigned i = 0; i < 8; ++i) {
        cores[i] = {i, i < 6 ? 800u : 1024u, 0};
        for (auto& mask : allowed) CPU_SET(i, &mask);
    }
    const auto lanes = SplitRenderLanes(cores, 4);
    const auto shared = PlanRenderExchange(w, lanes, {5,7,4,7}, allowed);
    assert(shared.target == 6 && shared.source == 4 && shared.displaced == Command);
    assert(CPU_COUNT(&shared.masks[GuestRender]) == 1 && CPU_ISSET(6,&shared.masks[GuestRender]));
    assert(CPU_COUNT(&shared.masks[Command]) == 1 && CPU_ISSET(4,&shared.masks[Command]));
    assert(!CPU_ISSET(6,&shared.masks[Recorder]) && CPU_ISSET(7,&shared.masks[Recorder]));
    auto blocked = allowed;
    CPU_CLR(6, &blocked[GuestRender]);
    assert(PlanRenderExchange(w, lanes, {5,7,4,7}, blocked).target == 7);
    assert(PlanRenderExchange(w, lanes, {6,7,4,7}, allowed).target == 7);
    const auto draw = PlanRenderExchange(w, lanes, {5,2,4,7}, allowed);
    assert(draw.displaced == Recorder && CPU_ISSET(4,&draw.masks[Recorder]));
    const auto both = PlanRenderExchange(w, lanes, {6,7,4,0}, allowed);
    assert(both.displaced == Command && both.target == 7);
    assert(PlanRenderExchange(w, lanes, {5,7,6,0}, allowed).target == -1);
    assert(PlanRenderExchange(w, lanes, {5,7,-1,0}, allowed).target == -1);
    CPU_CLR(4,&allowed[Command]);
    auto restricted = PlanRenderExchange(w, lanes, {5,7,4,7}, allowed);
    assert(restricted.displaced == Recorder && !CPU_ISSET(4,&restricted.masks[Command]));
    CPU_ZERO(&allowed[Command]);
    CPU_SET(7,&allowed[Command]);
    restricted = PlanRenderExchange(w, lanes, {5,7,4,7}, allowed);
    assert(restricted.target == 6 && restricted.displaced == RenderRoleCount);
    assert(CPU_EQUAL(&restricted.masks[Command],&allowed[Command]));
    std::puts("Render CPU exchange and restricted masks: PASS");
    w.cpu[Command].wait = 23'000'000;
    assert(!GuestLimited(w));
    w.cpu[Command].wait = 0;
    w.cpu[GuestRender].wait = 1'000'000;
    assert(!GuestLimited(w));
    w.cpu[GuestRender] = {17'550'000,580'000};
    w.cpu[Recorder] = {21'020'000,230'000};
    assert(!GuestLimited(w) && RecorderLimited(w));
 }
 using BbAndroidCpu::Core;
 using BbAndroidCpu::RenderMask;
 constexpr std::array dual_prime{Core{2,800,3500},Core{3,800,3500},Core{4,800,3500},
                                Core{5,800,3500},Core{6,800,3500},Core{7,800,3500},
                                Core{8,1024,4300},Core{10,1024,4300}};
 auto mask=RenderMask(dual_prime);
 assert(CPU_COUNT(&mask)==0); // A narrow command mask must leave two CPUs outside it.
 auto ranked=dual_prime;
 const auto split=BbAndroidCpu::SplitRenderLanes(ranked);
 cpu_set_t overlap{};
 CPU_AND(&overlap,&split.guest,&split.recorder);
 assert(CPU_COUNT(&overlap)==6 && CPU_COUNT(&split.guest)==7 &&
        CPU_COUNT(&split.recorder)==7 && CPU_ISSET(8,&split.guest) &&
        CPU_ISSET(10,&split.recorder) && !CPU_ISSET(8,&split.recorder) &&
        !CPU_ISSET(10,&split.guest));
 const auto current_core = BbAndroidCpu::SplitRenderLanes(ranked,10);
 assert(current_core.guest_prime == 10 && current_core.recorder_prime == 8);
 assert(CPU_EQUAL(&split.guest,&current_core.recorder) &&
        CPU_EQUAL(&split.recorder,&current_core.guest));
 auto single_prime=dual_prime;
 for (unsigned i=0;i<4;++i) single_prime[i].capacity=420;
 single_prime[6].capacity=800;
 mask=RenderMask(single_prime);
 assert(CPU_COUNT(&mask)==4 && CPU_ISSET(6,&mask) && CPU_ISSET(7,&mask) &&
        CPU_ISSET(8,&mask) && CPU_ISSET(10,&mask));
 auto fallback=dual_prime;
 for (auto& core : fallback) core.capacity=0;
 mask=RenderMask(fallback);
 assert(CPU_COUNT(&mask)==0);
 auto no_capacity=fallback;
 const auto fallback_split=BbAndroidCpu::SplitRenderLanes(no_capacity);
 assert(CPU_EQUAL(&split.guest,&fallback_split.guest) &&
        CPU_EQUAL(&split.recorder,&fallback_split.recorder));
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

static void TestRecorderQueueTrial() {
    using namespace BbAndroidCpu;
    RenderLoad before{
        .frame_ns = 30'010'000,
        .frame_p95_ns = 40'000'000,
        .cpu = {{
            {12'000'000, 1'000'000},
            {5'000'000, 850'000},
            {22'000'000, 1'250'000},
            {9'000'000, 2'500'000},
        }},
        .draws = 1505,
        .dispatches = 49,
        .upload_bytes = 17'000'000,
    };
    auto split = before;
    split.frame_ns = 28'660'000;
    split.frame_p95_ns = 39'000'000;
    split.cpu[Recorder].wait = 1'840'000;
    split.draws = 1675;
    split.dispatches = 50;
    auto after = before;
    after.frame_ns = 30'100'000;
    after.cpu[Recorder].wait = 2'520'000;

    assert(RenderContended(before));
    assert(ConfirmRenderSplit(before, split, after));
    assert(!ConfirmRenderSplit(before, split, split)); // Scene became cheaper on its own.

    auto worse = split;
    worse.upload_bytes *= 2;
    assert(!ConfirmRenderSplit(before, worse, after));
    worse = split;
    worse.cpu[GuestRender].wait += 1'010'000;
    assert(!ConfirmRenderSplit(before, worse, after));
    worse = split;
    worse.cpu[Recorder].run += 800'000;
    worse.cpu[Recorder].wait = before.cpu[Recorder].wait;
    assert(!ConfirmRenderSplit(before, worse, after));
    worse = split;
    worse.frame_p95_ns += 5'000'000;
    assert(!ConfirmRenderSplit(before, worse, after));
    worse = split;
    worse.frame_ns = before.frame_ns;
    assert(!ConfirmRenderSplit(before, worse, after));
    auto command_wait = before;
    command_wait.cpu[Recorder].wait = 120'000;
    command_wait.cpu[Command].wait = 2'200'000;
    assert(RenderContended(command_wait));
    auto command_split = command_wait;
    command_split.cpu[Command].wait = 1'500'000;
    command_split.frame_ns -= 800'000;
    assert(ConfirmRenderSplit(command_wait, command_split, command_wait));
    std::puts("Recorder queue: PASS (repeatable gain, workload changes, cost transfers and tail)");
}

static void TestRecorderLimits() {
    using namespace BbAndroidCpu;
    const RenderLoad base{
        .frame_ns = 33'200'000, .frame_p95_ns = 42'000'000,
        .cpu = {{{11'230'000, 1'880'000}, {7'490'000, 2'240'000},
                 {17'550'000, 580'000}, {21'020'000, 230'000}}},
        .draws = 2492, .dispatches = 62, .upload_bytes = 25 * 1024 * 1024};
    assert(!RenderContended(base) && RecorderLimited(base));
    auto cost = base;
    cost.cpu[GuestRender].run = 34'250'000;
    assert(!RecorderLimited(cost));
    cost = base;
    cost.cpu[Recorder].wait = 3'870'000;
    assert(!RecorderLimited(cost));
    PlacementGuard guard{};
    cost = base;
    cost.cpu[Command].wait = 12'070'000;
    for (int i = 0; i < 8; ++i) assert(!guard.Revert(base, i < 4 ? cost : base));
    for (int i = 0; i < 7; ++i) assert(!guard.Revert(base, i < 3 ? base : cost));
    assert(guard.Revert(base, cost));
    assert(!ConfirmRenderSplit(base, cost, base));
    auto before = base, after = base;
    before.draws = 1350;
    after.draws = 2606;
    for (int i = 0; i < 8; ++i) assert(!guard.Revert(before, i < 4 ? after : before));
    for (int i = 0; i < 7; ++i) assert(!guard.Revert(before, after));
    assert(guard.Revert(before, after));
    after.draws = before.draws;
    after.upload_bytes *= 3;
    for (int i = 0; i < 8; ++i) assert(!guard.Revert(before, after));
    std::puts("DrawRec saturation, scene change and early rollback: PASS");
}

int main(){
 {
    using namespace BbAndroidCpu;
    std::array<Core,8> cores{};
    std::array<cpu_set_t,RenderRoleCount> allowed{};
    for(unsigned i=0;i<8;i++){
        cores[i]={i,i<6?800u:1024u,0};
        for(auto& mask:allowed) CPU_SET(i,&mask);
    }
    for(unsigned bits=0;bits<256;++bits){
        cpu_set_t original{};
        for(unsigned i=0;i<8;++i) if(bits&(1u<<i)) CPU_SET(i,&original);
        const auto placed=WorkerLayout(original,6,7);
        const unsigned expected=__builtin_popcount(bits&63)>=2 ? (bits&63) : bits;
        for(unsigned i=0;i<8;++i)
            assert(bool(CPU_ISSET(i,&placed))==bool(expected&(1u<<i)));
    }
    std::puts("Worker cpusets: 256 restrictions PASS");
    auto p=FixedRenderLayout(cores,allowed);
    assert(p.render==6 && p.draw==7 && p.command==4);
    for(auto role:{GuestRender,Recorder,Command}) assert(CPU_COUNT(&p.masks[role])==1);
    for(unsigned i=0;i<8;++i){
        unsigned count=0;
        for(const auto& m:p.masks) count+=CPU_ISSET(i,&m)?1:0;
        assert(count==1);
    }
    CPU_CLR(4,&allowed[Command]);
    auto q=FixedRenderLayout(cores,allowed);
    assert(q.command==-1 && !CPU_ISSET(4,&q.masks[Command]));
    CPU_CLR(6,&allowed[GuestRender]);
    assert(FixedRenderLayout(cores,allowed).render==-1);
    assert(FixedRenderLayout(std::span(cores).first(2),allowed).render==-1);
    std::puts("Fixed Render 6, DrawRec 7, command 4, no overlap: PASS");
 }
 TestRecorderLimits();
 TestRenderCpuPlacement();
 TestRecorderQueueTrial();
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
