// SPDX-License-Identifier: GPL-2.0-or-later
#include "spider_render_relief.h"
#include <cassert>
using namespace BbAndroidCpu;
using R = RenderRelief;
R::Action window(R& state, RenderLoad f) {
    for(unsigned i=0;i<R::Count;++i) {
        const auto action=state.Feed(f);
        if(action!=R::Stay) return action;
    }
    return R::Stay;
}
int main(){
    std::array<Core,8> cores{};
    for(unsigned i=0;i<8;i++) cores[i]={i,i>=6?1024u:800u,i>=6?4600u:3600u};
    const auto pool=RenderPool(cores,6,7,5,4);
    assert(CPU_COUNT(&pool)==4);
    for(int i=0;i<8;++i) assert(bool(CPU_ISSET(i,&pool))==(i<4));
    auto none=RenderPool(cores,6,7,-1,3);assert(!CPU_COUNT(&none));
    for(auto& c:cores) if(c.id<6)c.max_khz=2000;
    none=RenderPool(cores,6,7,2,4);assert(!CPU_COUNT(&none));
    RenderLoad bad{};
    bad.draws=2150;bad.dispatches=85;bad.frame_ns=28'000'000;
    bad.cpu[GuestRender]={4'500'000,20'000'000};
    auto good=bad;
    good.frame_ns=21'000'000;good.cpu[GuestRender]={6'000'000,4'000'000};
    R control{};
    for(int i=0;i<50;++i) assert(window(control,good)==R::Stay);
    for(int j=0;j<17;++j)assert(control.Feed(bad)==R::Stay);
    for(int j=0;j<7;++j)assert(control.Feed(good)==R::Stay);
    R repeated{};
    for(unsigned fail=0;fail<6;++fail){
        assert(window(repeated,bad)==R::ProbeSpare);
        assert(repeated.pooled==(fail>0));
        assert(window(repeated,bad)==R::Restore);
        while(repeated.cooldown) assert(repeated.Feed(bad)==R::Stay);
    }
    assert(window(repeated,bad)==R::ProbeSpare);
    assert(window(repeated,good)==R::Keep);
    auto stall=good;
    stall.frame_ns=87'810'000;
    assert(repeated.Feed(stall)==R::Restore);
    assert(repeated.failures==1);
    for(unsigned i=0;i<10;++i){
        R state{};
        assert(window(state,bad)==R::ProbeSpare);
        auto trial=good;
        if(i==0) {
            assert(window(state,good)==R::Keep);
            assert(window(state,good)==R::Stay);
            assert(window(state,bad)==R::Restore);
            continue;
        }
        if(i==1) trial.frame_ns=0;
        if(i==2) trial.frame_ns=28'100'000;
        if(i==3) trial.cpu[GuestRender].wait=14'000'000;
        if(i==4) trial.draws=1450;
        if(i==5) trial.dispatches=48;
        if(i==6) trial.cpu[Recorder].wait=3'000'000;
        if(i==7) trial.cpu[Command].wait=2'000'000;
        if(i==8) trial.cpu[Main].wait=2'000'000;
        if(i==9) {auto peak=good;peak.frame_ns=32'000'000;assert(state.Feed(peak)==R::Stay);}
        assert(window(state,trial)==R::Restore);
        assert(window(state,bad)==R::Stay);
    }
}
