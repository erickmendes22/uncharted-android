// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <vector>
#include <sirit/sirit.h>

#include "common/assert.h"
#include "common/types.h"

namespace Shader::Backend::SPIRV {

template <class Context, class Store>
void EmitStorageMipSwitch(Context& ctx, Sirit::Id index, u32 levels, Store&& store) {
    std::vector<Sirit::Literal> literals(levels);
    std::vector<Sirit::Id> cases(levels);
    ASSERT(levels > 0);
    const auto end = ctx.OpLabel();
    for (u32 level = 0; level < levels; ++level) {
        literals[level] = level;
        cases[level] = ctx.OpLabel();
    }

    ctx.OpSelectionMerge(end, spv::SelectionControlMask::MaskNone);
    ctx.OpSwitch(index, end, literals, cases);
    for (u32 level = 0; level < levels; ++level) {
        ctx.AddLabel(cases[level]);
        store(level);
        ctx.OpBranch(end);
    }
    ctx.AddLabel(end);
}

} // namespace Shader::Backend::SPIRV
