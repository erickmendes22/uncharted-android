// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan::EldenShadow {
// Keep the atlas setup triangle. Mesh draws can be depth-only without a PS.
constexpr bool Skip(bool elden, unsigned colors, bool depth, bool d16,
                    unsigned width, unsigned height, unsigned vs, unsigned ps,
                    bool indexed, bool indirect, unsigned count, unsigned instances) {
    if (!elden || colors || !depth || !d16 || width != 4096 || height != 4096)
        return false;
    const bool setup = !indexed && !indirect && count == 3 && instances == 1 &&
                       vs == 0xdc8cd6bd && ps == 0x9b4c8ae2;
    return !setup;
}
} // namespace Vulkan::EldenShadow
