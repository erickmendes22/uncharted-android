// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Vulkan::EldenEffects {

enum class DrawAction {
    None,
    SkipVolumeComposite,
    SkipNoiseFog,
    ClearFogIntermediate,
    ResolveNoiseFog,
    ResolveTemporal,
};

constexpr DrawAction Action(u64 vertex, u64 pixel) {
    if (vertex == 0x8af5628d && pixel == 0x44d8355d) {
        return DrawAction::SkipVolumeComposite;
    }
    if (vertex == 0x94ccd458 && (pixel == 0x36431c64 || pixel == 0x00b5045b)) {
        return DrawAction::SkipNoiseFog;
    }
    if (vertex == 0xbb6763bc && pixel == 0x44236b15) {
        return DrawAction::ClearFogIntermediate;
    }
    if (vertex == 0xbb6763bc && pixel == 0xc0d21719) {
        return DrawAction::ResolveNoiseFog;
    }
    if (vertex == 0x37e9fb2c && pixel == 0xb86a58ce) {
        return DrawAction::ResolveTemporal;
    }
    return DrawAction::None;
}

// Select one mip while preserving within-level filtering. This operates on
// a local sampler copy before hashing, never on a prepared guest descriptor.
template<class Sampler>
bool FilterMaterial(Sampler& sampler) {
    using Mip = decltype(sampler.mip_filter.Value());
    using Mode = decltype(sampler.filter_mode.Value());
    using Aniso = decltype(sampler.max_aniso.Value());
    if (sampler.force_unnormalized.Value() || sampler.filter_mode.Value() != Mode::Blend ||
        sampler.mip_filter.Value() != Mip::Linear ||
        sampler.MaxLod() - sampler.MinLod() < 1.0f) return false;
    sampler.mip_filter.Assign(Mip::Point);
    if (sampler.max_aniso.Value() > Aniso::Two) sampler.max_aniso.Assign(Aniso::Two);
    return true;
}

// Only for mipmapped G-buffer materials. Minify with one tap. Keep linear
// magnification for close surfaces if the guest requested it.
template<class Sampler>
void ReduceMaterialTaps(Sampler& s) {
    using Filter = decltype(s.xy_min_filter.Value());
    using Ratio = decltype(s.max_aniso.Value());
    const auto plain = [](Filter mode) {
        return mode == Filter::AnisoLinear ? Filter::Bilinear :
               mode == Filter::AnisoPoint ? Filter::Point : mode;
    };
    s.xy_min_filter.Assign(Filter::Point);
    s.xy_mag_filter.Assign(plain(s.xy_mag_filter.Value()));
    s.max_aniso.Assign(Ratio::One);
}

// Slots 4 and 5 of b86a58ce are current scene color and previous accumulation, respectively.
constexpr u32 CurrentHdrSlot = 4;
constexpr u32 HistoryHdrSlot = 5;

// G-buffer variants that dominated the 720p capture. The larger CPU-fed bindings
// here can use the constant ring instead of splitting a pass for an arena upload.
constexpr bool IsGbufferDraw(u64 vertex, u64 pixel) {
    return (vertex == 0x3e561c71 && pixel == 0x9c0e8998) ||
           (vertex == 0x607ff1d8 && pixel == 0x7910cdc9) ||
           (vertex == 0xd3286979 && pixel == 0x455f6cb8);
}

// The same PS4 copy program is also dispatched over full-size surfaces.
// Its 1x1 RG32F output is the exposure result copied to the game's readback allocation.
constexpr bool IsExposureReadbackDispatch(u64 shader, u32 x, u32 y, u32 z) {
    return shader == 0x23a45031 && x == 1 && y == 1 && z == 1;
}

} // namespace Vulkan::EldenEffects
