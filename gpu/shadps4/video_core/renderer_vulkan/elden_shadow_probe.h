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

// Match the depth-only atlas and shader pair together. Draw order varies by scene.
constexpr bool MaskFragments(bool elden, unsigned colors, bool depth, bool d16,
                    unsigned width, unsigned height, unsigned vs, unsigned ps) {
    return elden && colors == 0 && depth && d16 && width == 4096 && height == 4096 &&
           vs == 0x6698e929 && ps == 0xb28edf25;
}
} // namespace Vulkan::EldenShadow
