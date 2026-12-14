// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdlib>
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader {

inline bool FragmentEffectsFree(const Info& shader, bool allow_discard = false) {
    using IR::Attribute;
    return !shader.translation_failed && (!shader.has_discard || allow_discard) &&
           !shader.uses_dma && !shader.uses_shader_clock &&
           !shader.stores.GetAny(Attribute::Depth) &&
           !shader.stores.GetAny(Attribute::StencilRef) &&
           !shader.stores.GetAny(Attribute::SampleMask) &&
           std::ranges::none_of(shader.buffers, &BufferResource::is_written) &&
           std::ranges::none_of(shader.images, &ImageResource::is_written);
}

inline bool EldenCutoutVrsEnabled() {
    static const bool enabled = [] {
        const char* option = std::getenv("BB_ELDEN_VRS_CUTOUT");
        return option && option[0] == '1';
    }();
    return enabled;
}

// These material programs discard coverage via EXEC, and are eligible for
// 2x2 only when the player allows the coarser cutout edges.
constexpr bool EldenCutoutVrsShader(u64 hash) {
    switch (u32(hash)) {
    case 0x9c0e8998: case 0xb572822e: case 0x455f6cb8:
        return true;
    default:
        return false;
    }
}

inline bool EldenExpandedRate() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_EXPANDED_VRS");
        return !env || *env != '0';
    }();
    return enabled;
}

inline bool EldenAuxiliaryRate() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_AUX_RATE");
        return !env || *env != '0';
    }();
    return EldenExpandedRate() && enabled;
}

constexpr bool AuxiliaryTarget(u64 hash, u32 exports, bool single, bool opaque) {
    return hash == 0x3e586b92 && exports == 1 && single && opaque;
}

// Only intermediate lighting passes, never presentation, UI or history.
constexpr bool EldenHdrShader(u64 hash, u32 exports) {
    if (exports == 3)
        return hash == 0xc2f0f4b9 || hash == 0x0709c795 || hash == 0x584281fd;
    return exports == 1 && (hash == 0x9b8bdc02 || hash == 0xd50b3795);
}

// Evaluate translated IR, not incomplete Info restored from resource metadata.
inline u32 EldenCoarseBlockers(const Info& shader, const HwFragmentRuntimeInfo& runtime,
                              bool cutout_vrs = EldenCutoutVrsEnabled()) {
    using IR::Attribute;
    u32 bits = 0;
    if (!runtime.allow_coarse_fragment_rate) bits |= 1;
    if (runtime.num_samples != 1) bits |= 2;
    const bool cutout = cutout_vrs && (EldenCutoutVrsShader(shader.pgm_hash) ||
        (EldenAuxiliaryRate() && shader.has_discard && shader.mrt_mask &&
         (shader.pgm_hash == 0x8fb80459 || shader.pgm_hash == 0x44012c3f ||
          shader.pgm_hash == 0x3e586b92)) ||
        (EldenExpandedRate() && shader.has_discard && (shader.mrt_mask & 7u) == 7u));
    if (!FragmentEffectsFree(shader, cutout) || (cutout && (runtime.mrtz_mask & 8u))) bits |= 4;
    if (shader.uses_lane_id || shader.uses_group_shuffle || shader.uses_group_ballot) bits |= 8;
    if (cutout && shader.uses_group_quad) bits |= 8;
    if (shader.loads.GetAny(Attribute::SampleIndex) || shader.loads.GetAny(Attribute::SampleMask) ||
        shader.loads.GetAny(Attribute::PackedAncillary) ||
        shader.loads.GetAny(Attribute::IsHelperInvocation)) bits |= 16;
    if (runtime.clip_distance_emulation) bits |= 32;
    return bits;
}
inline bool AllowsEldenCoarseShading(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    return EldenCoarseBlockers(shader, runtime) == 0;
}

inline bool NativeCenterEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_CENTER_SAMPLE");
        return !env || env[0] != '0';
    }();
    return enabled;
}

// These sample-qualified inputs have exactly one standard sample at pixel center.
// Reuse the coverage/effect checks, ignoring only the permission to use VRS.
// Keep the native 1x1 fragment rate and the original discard operations.
inline bool UsesPixelInterpolation(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    if (runtime.allow_coarse_fragment_rate) return AllowsEldenCoarseShading(shader, runtime);
    return runtime.native_center_interpolation && runtime.constant_sample_index &&
           EldenCutoutVrsShader(shader.pgm_hash) && (shader.mrt_mask & 7u) == 7u &&
           EldenCoarseBlockers(shader, runtime, true) == 1u;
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
inline bool HdrAttachmentsCompatible(u64 hash, u32 exports,
                                      std::span<const CoarseAttachment> attachments) {
    if (!EldenHdrShader(hash, exports) || attachments.size() < 2) return false;
    for (u32 i = 0; i < attachments.size(); ++i) {
        if (!(exports & (1u << i))) continue;
        if (!attachments[i].bound || !attachments[i].single_sample) return false;
        // Fixed-function additive lighting still blends separately per pixel.
        if (!attachments[i].opaque && hash != 0xc2f0f4b9 && hash != 0x0709c795) return false;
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
