// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "video_core/renderer_vulkan/elden_draw_work.h"

#include "video_core/renderer_vulkan/elden_shadow_probe.h"

static void CheckShadowProbe() {
    using namespace Vulkan::ShadowProbe;
    static_assert(Atlas(true,0,true,true,4096,4096));
    static_assert(!Atlas(true,0,true,true,3072,2048));
    static_assert(!Atlas(true,1,true,true,4096,4096));
    static_assert(!Atlas(false,0,true,true,4096,4096));
    static_assert(!Atlas(true,0,false,true,4096,4096));
    static_assert(!Atlas(true,0,true,false,4096,4096));
    constexpr Draw setup{0xdc8cd6bd,0x9b4c8ae2,3,1,false,false};
    constexpr Draw a{0x05e95f5f,0,1024,3,true,false};
    constexpr Draw b{0x004e11d3,0xb927fe9c,12,1,true,false};
    constexpr Draw c{0x42ce6b82,0x4e76b84d,1,0,true,true};
    static_assert(Select(6,a)==Action::Omit && Select(6,b)==Action::Normal);
    static_assert(Select(7,b)==Action::Omit && Select(7,c)==Action::Normal);
    static_assert(Select(8,c)==Action::Omit && Select(8,a)==Action::Normal);
    static_assert(Select(4,a)==Action::Omit && Select(4,c)==Action::Normal);
    static_assert(Select(5,c)==Action::Omit && Select(5,a)==Action::Normal);
    static_assert(Select(99,a)==Action::Normal);
    constexpr Draw other{1,2,3,2,true,false};
    static_assert(Select(9,a)==Action::Omit && Select(10,a)==Action::Normal);
    for (unsigned m : {9u,10u}) {
        assert(Select(m,b)==Action::Normal && Select(m,c)==Action::Normal);
        assert(Select(m,other)==Action::Omit);
        assert(Select(m,Draw{1,0,3,2,true,false})==Action::Normal);
    }
    Counts groups{};
    groups.Add(other,Action::Normal,true,false);
    groups.Add(other,Action::Omit,true,false);
    groups.Add(a,Action::Omit,true,false);
    assert(groups.last_kept.vs==1 && groups.last.vs==a.vs);
    assert(groups.used==1 && groups.groups[0].kept==1 && groups.groups[0].total==2);
    assert(groups.groups[0].direct_elements==12);
    for (unsigned i=2;i<=11;++i) groups.Add({i,2,1,1,true,true},Action::Normal,true,false);
    assert(groups.overflow==1 && groups.used==10 && groups.other==12);
    assert(groups.groups[1].direct_elements==0);
    constexpr Draw x{0x6698e929,0xb28edf25,6,2,true,false};
    constexpr Draw y{0x41dd2f90,0x8822fc3b,12,1,true,false};
    for (unsigned mode : {11u,12u,13u}) {
        Counts sample = groups; // Histogram already full.
        for (Draw d : {x,y,a,b,c,other,Draw{x.vs,y.ps,3,1,true,false},
                       Draw{y.vs,x.ps,6,1,true,true}}) {
            sample.Add(d,Select(mode,d),true,false);
        }
        assert(sample.pair11==1 && sample.pair12==1);
        assert(sample.kept11==(mode==12) && sample.kept12==(mode==11));
        assert(sample.omitted-groups.omitted==(mode==13?2u:1u));
    }
    static_assert(Select(14,x)==Action::Discard && Select(15,x)==Action::ReadOnly);
    for (unsigned mode : {14u,15u}) {
        Counts t{};
        for (auto d : {y,a,b,c,other,Draw{x.vs,y.ps,3,1,true,false}})
            assert(Select(mode,d)==Action::Normal);
        for (int i=0;i<341;++i) {
            Draw d = i<2 ? setup : i<31 ? x : i<67 ? y : a;
            t.Add(d,Select(mode,d),true,false);
        }
        assert(t.Transition() && !t.omitted && t.kept11==29 && t.kept12==36);
        assert(t.elements11==348 && !t.indirect11 && !t.depth11);
        assert(t.raster11==(mode==14?0u:29u));
        assert(t.discard+t.readonly==29);
        t.Add(a,Action::Normal,true,false);
        assert(!t.Transition());
    }
    static_assert(Select(16,x)==Action::EmptyScissor && Select(17,x)==Action::NoDepth);
    for (unsigned mode : {16u,17u}) {
        assert(Select(mode,y)==Action::Normal && Select(mode,other)==Action::Normal);
        Counts sample{};
        sample.Add(x,Select(mode,x),true,false,true,true);
        assert(sample.empty11==(mode==16) && sample.test11==(mode==16));
        assert(sample.omitted_ps11==1 && sample.kept11==1 && sample.raster11==1);
        assert(sample.depth11==(mode==16));
    }
    Counts late{};
    late.setup=2; late.mesh=337; late.no_ps=167; late.pair11=23; late.pair12=40;
    late.elements11=81096;
    assert(late.LateLoad() && !late.Transition());
    ++late.pair12;
    assert(!late.LateLoad());
    static_assert(Select(18,x)==Action::DepthOnly && Select(19,x)==Action::DisableOptimization);
    static_assert(Select(20,x)==Action::NoSample && Select(21,x)==Action::DepthNoSample);
    Counts load{};
    load.setup=2; load.mesh=308; load.no_ps=106; load.pair11=24; load.pair12=36;
    assert(load.Load18() && !load.Load19());
    load.mesh=332; load.no_ps=177;
    assert(!load.Load18() && load.Load19());
    load.indirect=1;
    assert(!load.Load19());
    for (unsigned mode : {18u,19u,20u,21u}) {
        assert(Select(mode,y)==Action::Normal && Select(mode,other)==Action::Normal);
        assert(Select(mode,Draw{x.vs,y.ps,3,1,true,false})==Action::Normal);
        const auto requested=Select(mode,x);
        assert(Resolve(requested,false)==Action::Normal);
        assert(Resolve(requested,true)==requested);
        Counts variant{};
        variant.Add(x,requested,true,false);
        assert(variant.depth11 && variant.raster11 && variant.test11 && variant.kept11);
        const bool without_ps = mode==18 || mode==21;
        assert(variant.omitted_ps11==without_ps && variant.depth_only11==without_ps);
        assert(variant.sample_off11==(mode>=20));
        assert(variant.no_opt11==(mode==19));
    }
    for (unsigned i=0;i<48;++i) {
        assert(AtOrdinal(22,x,i)==(i<12 ? Action::EmptyScissor : Action::Normal));
        assert(AtOrdinal(23,x,i)==(i>=12 && i<24 ? Action::EmptyScissor : Action::Normal));
        for (Draw d : {setup,y,a,b,c,other}) {
            assert(AtOrdinal(22,d,i)==Action::Normal && AtOrdinal(23,d,i)==Action::Normal);
        }
        for (unsigned m=0;m<=21;++m) assert(AtOrdinal(m,x,i)==Select(m,x));
    }
    Counts comparable_load{};
    comparable_load.setup=2; comparable_load.mesh=301; comparable_load.pair11=24;
    comparable_load.pair12=36; comparable_load.elements11=89193;
    assert(comparable_load.Load91());
    --comparable_load.elements11;
    assert(!comparable_load.Load91());
    struct Cmd {
        bool& discard;
        bool& write;
        bool& test;
        void setDepthTestEnable(bool on) { test=on; }
        void setDepthWriteEnable(bool on) { write=on; }
        void setRasterizerDiscardEnable(bool on) { discard=on; }
    };
    for (unsigned mode=0;mode<=23;++mode) {
        assert(Select(mode,setup)==Action::Normal);
        for (unsigned n : {2u, 128u, 384u, 768u}) {
            Counts stats{};
            unsigned emitted=0;
            for (unsigned j=0;j<n;++j) {
                const Draw d=j<2?setup:(j%4==0?a:j%4==1?b:j%4==2?x:c);
                const Action action=Select(mode,d);
                bool kill=j%11==0,write=j%5!=0;
                const bool orig_kill=kill,orig_write=write;
                stats.Add(d,action,write,kill);
                bool test=j%7!=0;
                const bool orig_test=test;
                Execute(Cmd{kill,write,test},action,kill,write,test,[&]{
                    ++emitted;
                    assert(test==(orig_test && action!=Action::NoDepth));
                    assert(kill==(orig_kill || action==Action::Discard));
                    assert(write==(orig_write && action!=Action::ReadOnly && action!=Action::NoDepth));
                });
                assert(kill==orig_kill && write==orig_write && test==orig_test);
            }
            assert(stats.setup==2 && stats.mesh==n-2);
            assert(emitted+stats.omitted==n);
            if (mode==1) assert(emitted==2);
            if (mode==0 || mode==2 || mode==3) assert(emitted==n);
        }
    }
    std::puts("PASS: shadow scope, setup, mesh subsets and state restoration");
}

int main() {
    CheckShadowProbe();
    using namespace Vulkan::EldenWork;
    for (unsigned mask = 0; mask < 128; ++mask) {
        const DepthTestDrawProof proof{bool(mask & 1), bool(mask & 2), bool(mask & 4),
            bool(mask & 8), bool(mask & 16), bool(mask & 32), bool(mask & 64)};
        assert(proof.CanElide() == (mask == 127));
    }
    GraphicsBindMemo<std::uintptr_t> memo;
    assert(memo.ShouldBind(1, true));
    assert(!memo.ShouldBind(1, true));
    assert(memo.ShouldBind(2, true));
    assert(memo.ShouldBind(1, true));
    memo.Invalidate();
    assert(memo.ShouldBind(1, true));
    assert(memo.ShouldBind(1, false));
    assert(memo.ShouldBind(1, true));
    // Different render scopes, direct host accesses, disabled A/B and pipeline changes.
    // Simulate command state, not a claim about the game's actual binding distribution.
    std::uint32_t rng = 0x12345678;
    unsigned emitted = 0, omitted = 0;
    std::uintptr_t actual = 0;
    for (unsigned i = 0; i < 100000; ++i) {
        rng = rng * 1664525u + 1013904223u;
        if ((rng & 31u) == 0) {
            memo.Invalidate();
            actual = 0;
        }
        const auto requested = std::uintptr_t{1} + ((rng >> 10) & 3u);
        const bool enabled = (rng & 128u) != 0;
        if (memo.ShouldBind(requested, enabled)) {
            actual = requested;
            ++emitted;
        } else {
            ++omitted;
        }
        assert(actual == requested);
    }
    assert(emitted && omitted);
    std::printf("PASS: 128 depth proof combinations and 100000 pipeline transitions; %u synthetic redundant binds omitted\n", omitted);
}
