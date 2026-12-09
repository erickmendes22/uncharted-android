// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <span>
#include <sirit/sirit.h>
#include "common/types.h"

namespace Shader::Backend::SPIRV {

struct DistanceOutputs {
    u32 clip{};
    u32 cull{};
};

constexpr u32 LimitDistanceMask(u32 mask, u32 count) {
    while (static_cast<u32>(std::popcount(mask)) > count) {
        mask ^= std::bit_floor(mask);
    }
    return mask;
}

constexpr DistanceOutputs PackDistanceOutputs(u32 clip, u32 cull, u32 max_clip, u32 max_cull,
                                               u32 max_combined) {
    clip = LimitDistanceMask(clip, std::min(max_clip, max_combined));
    cull = LimitDistanceMask(cull, std::min(max_cull, max_combined - std::popcount(clip)));
    return {clip, cull};
}

constexpr u32 PackedDistanceIndex(u32 mask, u32 index) {
    return std::popcount(mask & ((1u << index) - 1));
}

inline Sirit::Id DefineDistanceOutput(Sirit::Module& module, Sirit::Id f32, Sirit::Id u32_type,
                                       Sirit::Id zero, u32 mask, spv::BuiltIn builtin) {
    const u32 count = std::popcount(mask);
    const auto type = module.TypeArray(f32, module.Constant(u32_type, count));
    std::array<Sirit::Id, 8> initial_values;
    initial_values.fill(zero);
    const auto initial = module.ConstantComposite(type, std::span{initial_values}.first(count));
    const auto pointer = module.TypePointer(spv::StorageClass::Output, type);
    const auto id = module.AddGlobalVariable(pointer, spv::StorageClass::Output, initial);
    module.AddCapability(builtin == spv::BuiltIn::ClipDistance ? spv::Capability::ClipDistance
                                                            : spv::Capability::CullDistance);
    module.Decorate(id, spv::Decoration::BuiltIn, builtin);
    return id;
}

} // namespace Shader::Backend::SPIRV
