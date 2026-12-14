// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstddef>

namespace Vulkan::EldenShadow {
// VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT and VIEWPORT_WITH_COUNT must agree
// even when every rectangle is empty (VUID-vkCmdDrawIndexed-scissorCount-03418).
template<class Rect, std::size_t Capacity, class Command>
inline void MaskViewports(Command cmd, unsigned count) {
    constexpr std::array<Rect, Capacity> empty{};
    cmd.setScissorWithCount(count, empty.data());
}

enum class Action { Normal, Omit };
constexpr unsigned Mode() { return 5; }
constexpr Action Select(bool d16, unsigned width, unsigned height,
                        unsigned vs, unsigned ps, bool indexed, bool indirect,
                        unsigned count, unsigned instances) {
    if (!d16 || width != 4096 || height != 4096 || !ps) return Action::Normal;
    if (!indexed && !indirect && count == 3 && instances == 1 &&
        vs == 0xdc8cd6bd && ps == 0x9b4c8ae2) return Action::Normal;
    return Action::Omit;
}

// Direct indexed meshes only. Preserve register-driven clears and copies,
// non-indexed atlas setup, debug captures and ambiguous attachment state.
struct EarlyDraw {
    bool indexed, depth_only, valid_depth, single_sample, stencil, special, debug;
    constexpr bool Allowed() const {
        return indexed && depth_only && valid_depth && single_sample &&
               !stencil && !special && !debug;
    }
};

// One earlier probe at a naturally closed scope, only when no work is pending.
constexpr bool EarlyFeed(unsigned draws, unsigned long long pending, bool open, bool draining) {
    return draws >= 96 && draws < 192 && !pending && !open && !draining;
}
} // namespace Vulkan::EldenShadow
