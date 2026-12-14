// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "video_core/renderer_vulkan/elden_draw_work.h"

#include "video_core/renderer_vulkan/elden_shadow_probe.h"

static void CheckShadowWorkaround() {
    using Vulkan::EldenShadow::Skip;
    constexpr unsigned vs = 0xdc8cd6bd, ps = 0x9b4c8ae2;
    for (unsigned mask = 0; mask < 4096; ++mask) {
        const bool skip = Skip(mask & 1, mask & 2 ? 0 : 1, mask & 4, mask & 8,
                               mask & 16 ? 4096 : 2048, mask & 32 ? 4096 : 1024,
                               mask & 64 ? vs : 0x6698e929, mask & 128 ? ps : 0,
                               !(mask & 256), !(mask & 512), mask & 1024 ? 3 : 6,
                               mask & 2048 ? 1 : 2);
        const bool atlas = (mask & 63) == 63;
        assert(skip == (atlas && mask != 4095));
    }
    static_assert(Skip(true,0,true,true,4096,4096,0x6698e929,0xb28edf25,true,false,6,1));
    static_assert(Skip(true,0,true,true,4096,4096,0x05e95f5f,0,true,false,3,1));
    static_assert(!Skip(true,0,true,true,4096,4096,vs,ps,false,false,3,1));
    std::puts("PASS: Elden D16 mesh guard, setup, direct and indirect scope");
}

int main() {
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
