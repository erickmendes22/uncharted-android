// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Vulkan::EldenEffects {

enum class DrawAction { None, SkipVolumeComposite, SkipNoiseFog, ClearFogIntermediate, CopyCurrentHdr };

constexpr DrawAction Action(u64 vertex, u64 pixel) {
    if (vertex == 0x8af5628d && pixel == 0x44d8355d) {
        return DrawAction::SkipVolumeComposite;
    }
    if (vertex == 0x94ccd458 && pixel == 0x36431c64) {
        return DrawAction::SkipNoiseFog;
    }
    if (vertex == 0xbb6763bc && pixel == 0x44236b15) {
        return DrawAction::ClearFogIntermediate;
    }
    if (vertex == 0x37e9fb2c && pixel == 0xb86a58ce) {
        return DrawAction::CopyCurrentHdr;
    }
    return DrawAction::None;
}

// Slots 4 and 5 of b86a58ce are current scene color and previous accumulation, respectively.
constexpr u32 CurrentHdrSlot = 4;

} // namespace Vulkan::EldenEffects
