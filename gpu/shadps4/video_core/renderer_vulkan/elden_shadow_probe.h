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

// One earlier probe at a naturally closed scope, only when no work is pending.
constexpr bool EarlyFeed(unsigned draws, unsigned long long pending, bool open, bool draining) {
    return draws >= 96 && draws < 192 && !pending && !open && !draining;
}
} // namespace Vulkan::EldenShadow
