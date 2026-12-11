// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include <utility>

#include "shader_recompiler/frontend/fetch_shader.h"

namespace Vulkan {

// GetProgram returns an owning value. The caller does not reuse that temporary;
// transfer its attribute vector instead of allocating and copying it once more.
// A stage without a fetch shader leaves the earlier stage's selection intact.
inline void TakeFetchShader(std::optional<Shader::Gcn::FetchShaderData>& selected,
                            std::optional<Shader::Gcn::FetchShaderData>&& result) {
    if (result) {
        selected = std::move(result);
    }
}

} // namespace Vulkan
