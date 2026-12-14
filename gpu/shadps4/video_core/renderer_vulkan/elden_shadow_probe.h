// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>

namespace Vulkan::EldenShadow {
inline bool Enabled() {
    static const bool enabled = [] {
        const auto* flag = std::getenv("BB_ELDEN_SHADOW_WORKAROUND");
        return flag && flag[0] == '1' && !flag[1];
    }();
    return enabled;
}

// Match the depth-only atlas and shader pair together. Draw order varies by scene.
constexpr bool Skip(bool enabled, unsigned colors, bool depth, bool d16,
                    unsigned width, unsigned height, unsigned vs, unsigned ps) {
    return enabled && colors == 0 && depth && d16 && width == 4096 && height == 4096 &&
           vs == 0x6698e929 && ps == 0xb28edf25;
}
} // namespace Vulkan::EldenShadow
