// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/regs_color.h"

namespace Shader {

inline bool FragmentEffectsFree(const Info& shader) {
    using IR::Attribute;
    return !shader.translation_failed && !shader.has_discard &&
           !shader.uses_dma && !shader.uses_shader_clock &&
           !shader.stores.GetAny(Attribute::Depth) &&
           !shader.stores.GetAny(Attribute::StencilRef) &&
           !shader.stores.GetAny(Attribute::SampleMask) &&
           std::ranges::none_of(shader.buffers, &BufferResource::is_written) &&
           std::ranges::none_of(shader.images, &ImageResource::is_written);
}

// Evaluate translated IR, not incomplete Info restored from resource metadata.
inline u32 EldenCoarseBlockers(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    using IR::Attribute;
    u32 bits = 0;
    if (!runtime.allow_coarse_fragment_rate) bits |= 1;
    if (runtime.num_samples != 1) bits |= 2;
    if (!FragmentEffectsFree(shader)) bits |= 4;
    if (shader.uses_lane_id || shader.uses_group_shuffle || shader.uses_group_ballot) bits |= 8;
    if (shader.loads.GetAny(Attribute::SampleIndex) || shader.loads.GetAny(Attribute::SampleMask) ||
        shader.loads.GetAny(Attribute::PackedAncillary) ||
        shader.loads.GetAny(Attribute::IsHelperInvocation)) bits |= 16;
    if (runtime.clip_distance_emulation) bits |= 32;
    return bits;
}
inline bool AllowsEldenCoarseShading(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    return EldenCoarseBlockers(shader, runtime) == 0;
}

// The attachment gate establishes standard single-sample rasterization.
// At 1x1 the sample is the pixel center. At the existing coarse rate these
// inputs use ordinary coarse interpolation, as for Sample varyings.
constexpr IR::Attribute FragmentSampleAlias(IR::Attribute attr, bool coarse) {
    using IR::Attribute;
    if (!coarse) return attr;
    if (attr == Attribute::BaryCoordSmoothSample) return Attribute::BaryCoordSmooth;
    if (attr == Attribute::BaryCoordNoPerspSample) return Attribute::BaryCoordNoPersp;
    return attr;
}
inline Qualifier FragmentInterpolation(Qualifier auxiliary, bool coarse) {
    return coarse && auxiliary == Qualifier::Sample ? Qualifier::None : auxiliary;
}
struct CoarseAttachment { bool bound{}, single_sample{}, opaque{}; };
inline bool ActiveColorTargetsSingleSample(
    std::span<const AmdGpu::ColorBuffer, AmdGpu::NUM_COLOR_BUFFERS> colors,
    AmdGpu::ColorBufferMask mask) {
    for (u32 i = 0; i < colors.size(); ++i) {
        if (mask.GetMask(i) && colors[i] && colors[i].NumSamples() != 1) {
            return false;
        }
    }
    return true;
}

inline bool CoarseAttachmentsCompatible(bool base, u32 exports,
                                        std::span<const CoarseAttachment> attachments) {
    if (!base || (exports & 7) != 7 || attachments.size() < 3) return false;
    for (u32 i = 0; i < attachments.size(); ++i) {
        if (!(exports & (1u << i))) continue;
        const auto& a = attachments[i];
        if (i < 3 && !a.bound) return false;
        if (a.bound && (!a.single_sample || !a.opaque)) return false;
    }
    return true;
}
inline bool AllowsEldenEarlyTests(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    // The first three MRTZ bits allow exports. Actual depth, stencil and mask
    // stores are checked in the translated shader. Coverage-to-mask is separate.
    return runtime.allow_early_fragment_tests && !(runtime.mrtz_mask & 8u) &&
           !runtime.clip_distance_emulation && FragmentEffectsFree(shader) &&
           !shader.uses_lane_id && !shader.uses_group_shuffle &&
           !shader.uses_group_ballot && !shader.uses_group_quad &&
           !shader.loads.GetAny(IR::Attribute::IsHelperInvocation) &&
           !shader.loads.GetAny(IR::Attribute::SampleMask);
}
inline bool AllowsEldenDepthFragmentElision(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    // Pipeline selection separately requires all color targets to be disabled.
    return AllowsEldenEarlyTests(shader, runtime) && runtime.num_samples == 1;
}
} // namespace Shader
