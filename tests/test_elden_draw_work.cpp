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
    static_assert(Mode()==5);
    static_assert(Select(true,4096,4096,0xdc8cd6bd,0x9b4c8ae2,false,false,3,1)==Action::Normal);
    static_assert(Select(true,4096,4096,0xdc8cd6bd,0x9b4c8ae2,true,false,3,1)==Action::Omit);
    static_assert(Select(true,4096,4096,0x05e95f5f,0,true,false,3,1)==Action::Normal);
    for (unsigned i=0;i<128;++i) {
        EarlyDraw d{bool(i&1),bool(i&2),bool(i&4),bool(i&8),bool(i&16),bool(i&32),bool(i&64)};
        assert(d.Allowed()==(i==15));
    }
    for (unsigned i=0;i<16;++i)
        assert((Select(i&1,i&2?4096:2048,i&4?4096:1024,1,i&8?0x4e76b84d:0,
                       true,false,6,1)==Action::Omit)==(i==15));
    for (unsigned i=0;i<1024;++i)
        for (unsigned flags=0;flags<8;++flags)
            assert(EarlyFeed(i,flags&1,flags&2,flags&4)==(i>=96 && i<192 && !flags));
    std::puts("PASS: fixed mode 5, direct shadow guards and empty queue probe");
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
