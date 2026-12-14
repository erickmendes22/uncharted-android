// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "video_core/renderer_vulkan/elden_draw_work.h"

#include "video_core/renderer_vulkan/elden_shadow_probe.h"

static void CheckShadowWorkaround() {
    struct Rect { unsigned x, y, width, height; };
    struct Recorder {
        unsigned& recorded;
        void setScissorWithCount(unsigned count, const Rect* rect) {
            recorded = count;
            for (unsigned i = 0; i < count; ++i)
                assert(!rect[i].x && !rect[i].y && !rect[i].width && !rect[i].height);
        }
    };
    for (unsigned views = 1; views <= 16; ++views) {
        unsigned recorded = 0;
        Vulkan::EldenShadow::MaskViewports<Rect, 16>(Recorder{recorded}, views);
        assert(recorded == views);
    }
    using namespace Vulkan::EldenShadow;
    static_assert(ParseMode("") == 5 && ParseMode("9") == 5 && ParseMode("22") == 5);
    static_assert(ParseMode("4") == 4 && ParseMode("5") == 5 && ParseMode("14") == 14);
    constexpr auto pick = [](unsigned m, unsigned v, unsigned p) {
        return Select(m,true,4096,4096,v,p,false,false,3,1);
    };
    static_assert(pick(4,0xdc8cd6bd,0x9b4c8ae2)==Action::Normal);
    static_assert(pick(5,0xdc8cd6bd,0x9b4c8ae2)==Action::Normal);
    static_assert(Select(5,true,4096,4096,0xdc8cd6bd,0x9b4c8ae2,true,false,3,1)==Action::Omit);
    static_assert(pick(4,0x05e95f5f,0)==Action::Omit);
    static_assert(pick(4,1,0)==Action::Omit);
    static_assert(pick(5,1,0)==Action::Normal);
    static_assert(pick(4,1,0x4e76b84d)==Action::Normal);
    static_assert(pick(5,1,0x4e76b84d)==Action::Omit);
    static_assert(pick(5,0x004e11d3,0xb927fe9c)==Action::Omit);
    static_assert(pick(5,0x6698e929,0xb28edf25)==Action::Omit);
    static_assert(pick(14,0x6698e929,0xb28edf25)==Action::Discard);
    static_assert(pick(14,0x05e95f5f,0)==Action::Normal);
    static_assert(pick(14,0x6698e929,1)==Action::Normal);
    for (unsigned m : {4u,5u,14u}) {
        for (unsigned i=0;i<7;++i)
            assert(Select(m,i&1,i&2?4096:2048,i&4?4096:1024,0x6698e929,m==4 ? 0 : 0xb28edf25,
                          true,true,0,0)==Action::Normal);
    }
    struct Cmd {
        int& events;
        void setRasterizerDiscardEnable(bool b) { events=10*events+(b?1:3); }
    };
    int events=0;
    auto emit=[&]{events=10*events+2;};
    Execute(Cmd{events},Action::Omit,false,emit);
    assert(events==0);
    Execute(Cmd{events},Action::Discard,false,emit);
    assert(events==123);
    Execute(Cmd{events},Action::Discard,true,emit);
    assert(events==1232);
    std::puts("PASS: shadow modes 4, 5 and 14");
}

static void CheckVertexStreams() {
    using namespace Vulkan::EldenWork;
    static_assert(VertexBytes(1024, 32, 24) == 24);
    static_assert(VertexBytes(1024, 1016, 64) == 8);
    static_assert(VertexBytes(1024, 1024, 64) == 0);
    static_assert(VertexBytes(1024, UINT64_MAX, 64) == 0);
    static_assert(VertexBytes(0, 0, 64) == 0);
    struct Item {
        const void* pNext{};
        unsigned value{};
        bool operator==(const Item&) const = default;
    };
    VertexLayoutMemo<Item, Item, 32> memo;
    std::array<Item, 8> b{}, a{};
    assert(memo.ShouldSet(b,a,true));
    assert(!memo.ShouldSet(b,a,true));
    a[7].value = 1;
    assert(memo.ShouldSet(b,a,true));
    b[1].value = 3;
    assert(memo.ShouldSet(b,a,true));
    assert(memo.ShouldSet(b,std::span(a).first(7),true));
    assert(memo.ShouldSet(b,a,true));
    assert(memo.ShouldSet(b,a,false));
    assert(memo.ShouldSet(b,a,true));
    a[0].pNext = &memo;
    assert(memo.ShouldSet(b,a,true));
    assert(memo.ShouldSet(b,a,true));
    a[0].pNext = nullptr;
    unsigned saved = 0;
    for (unsigned frame = 0; frame < 300; ++frame) {
        for (unsigned i = 0; i < 2048; ++i) {
            if (i % 7 == 0) memo.Invalidate();
            b[0].value = i/3;
            a[0].value = i/5;
            const bool changed = i%7==0 || i%3==0 || i%5==0;
            const bool emit = memo.ShouldSet(b,a,true);
            assert(emit == changed);
            saved += !emit;
        }
    }
    std::printf("PASS: 614400 vertex layouts, %u redundant commands avoided\n",saved);
}

int main() {
    CheckVertexStreams();
    CheckShadowWorkaround();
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
