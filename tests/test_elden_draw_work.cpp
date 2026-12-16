// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <array>
#include <vector>
#include "video_core/texture_cache/elden_tiles.h"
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
    for (unsigned i=0;i<1024;++i)
        for (unsigned flags=0;flags<8;++flags)
            assert(EarlyFeed(i,flags&1,flags&2,flags&4)==(i>=96 && i<192 && !flags));
    std::puts("PASS: full shadows, diagnostic scissor and empty queue probe");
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

// Reference scatter in hardware tile order. Compare every color and alpha byte,
// including the clear border around an icon and the padding at the end of a mip.
template<unsigned B>
static void Atlas(unsigned w, unsigned h, unsigned layers) {
    const unsigned size=w*h*layers*B;
    std::vector<unsigned char> expected(size), tiled(size), out(size+16,0xca);
    assert(EldenTiles::Packed(w,h,layers,B,size));
    assert(!EldenTiles::Packed(w,h,layers,B,size-1));
    for(unsigned p=0;p<size/B;p++){
        const unsigned code=p%64, tile=p/64;
        unsigned x=(tile%(w/8))*8, y=(tile/(w/8))*8;
        for (unsigned bit=0;bit<3;bit++) {
            x|=((code>>(2*bit))&1)<<bit;
            y|=((code>>(2*bit+1))&1)<<bit;
        }
        for(unsigned k=0;k<B;k++){
            const unsigned value=(x*37+y*89+k*11)^(x*y+13);
            tiled[p*B+k]=expected[(y*w+x)*B+k]=static_cast<unsigned char>(value);
        }
    }
    EldenTiles::Linearize<B>(tiled.data(),out.data(),w,h*layers);
    assert(std::memcmp(expected.data(),out.data(),size)==0);
    for(unsigned i=size;i<out.size();i++) assert(out[i]==0xca);
}
static void TestAtlas() {
    for(unsigned w:{8u,24u,64u,128u,256u}) for(unsigned h:{8u,48u,128u})
        for(unsigned n:{1u,2u,6u}){
            Atlas<4>(w,h,n); Atlas<8>(w,h,n); Atlas<16>(w,h,n);
        }
    struct Info {
        unsigned pitch=64,tile_mode=13,array_mode=2,num_bits=128,bank_swizzle=0,alt_tile=0,size=64;
        struct { bool is_block=true,is_tiled=true,is_pow2=false; } props;
        struct { unsigned layers=1,levels=2; } resources;
        struct Mip {unsigned pitch,height,size,offset;};
        Mip mips_layout[2]={{64,64,4096,0},{32,32,1024,4096}};
    } a,b;
    assert(EldenTiles::SameLayout(a,b));
    b.mips_layout[1].offset++;
    assert(!EldenTiles::SameLayout(a,b));
    b=a; b.bank_swizzle=1;
    assert(!EldenTiles::SameLayout(a,b));
    b=a; b.tile_mode=8;
    assert(!EldenTiles::SameLayout(a,b));
    b=a; b.pitch=128;
    assert(!EldenTiles::SameLayout(a,b));
    assert(!EldenTiles::Packed(7,8,1,16,896));
    std::puts("PASS: 135 atlas layouts, mip alias checks, guards");
}
int main() {
    TestAtlas();
    using Vulkan::EldenWork::CopySlices;
    static_assert(CopySlices(8, 6, 4) == 2 && CopySlices(2, 1, 1) == 0);
    static_assert(CopySlices(1, 6, 2) == 1);
    Vulkan::EldenWork::PushMemo<int> pushes;
    unsigned data[65]{};
    assert(pushes.ShouldPush(1, data, 256));
    assert(!pushes.ShouldPush(1, data, 256));
    data[63] = 1;
    assert(pushes.ShouldPush(1, data, 256));
    assert(pushes.ShouldPush(2, data, 256));
    assert(pushes.ShouldPush(2, data, sizeof(data)));
    assert(pushes.ShouldPush(2, data, 256));
    pushes.Invalidate();
    assert(pushes.ShouldPush(2, data, 256));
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
