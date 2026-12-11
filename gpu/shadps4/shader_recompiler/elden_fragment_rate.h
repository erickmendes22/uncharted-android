// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader {

inline bool AllowsEldenCoarseShading(const Info& shader, const HwFragmentRuntimeInfo& runtime) {
    using IR::Attribute;
    return runtime.allow_coarse_fragment_rate && runtime.num_samples == 1 &&
           !shader.has_discard && !shader.uses_dma && !shader.uses_lane_id &&
           !shader.uses_group_shuffle && !shader.uses_group_ballot &&
           !shader.loads.GetAny(Attribute::SampleIndex) &&
           !shader.loads.GetAny(Attribute::SampleMask) &&
           !shader.loads.GetAny(Attribute::BaryCoordSmoothSample) &&
           !shader.loads.GetAny(Attribute::BaryCoordNoPerspSample) &&
           !shader.stores.GetAny(Attribute::Depth) &&
           !shader.stores.GetAny(Attribute::StencilRef) &&
           !shader.stores.GetAny(Attribute::SampleMask) &&
           std::ranges::none_of(shader.buffers, &BufferResource::is_written) &&
           std::ranges::none_of(shader.images, &ImageResource::is_written);
}

inline Qualifier FragmentInterpolation(Qualifier auxiliary, bool coarse) {
    // A single standard sample is at the pixel center. Drop only the Sample
    // decoration so it no longer forces per-sample shading in Vulkan.
    return coarse && auxiliary == Qualifier::Sample ? Qualifier::None : auxiliary;
}

} // namespace Shader
