// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "shader_recompiler/resource.h"

namespace Shader {

// This compute shader initializes floating-point textures during Elden Ring startup.
// Explicit image formats avoid the Qualcomm compiler's formatless storage-image path.
inline constexpr u64 EldenStartupCompute = 0x57357312;

constexpr bool UseEldenTypedStorage(bool enabled, u64 shader_hash, const ImageResource& resource,
                                    const AmdGpu::Image& image) {
    return enabled && shader_hash == EldenStartupCompute && resource.is_written &&
           !resource.is_depth && !resource.is_atomic && !resource.table_count &&
           image.GetDataFmt() == AmdGpu::DataFormat::Format32_32_32_32 &&
           image.GetNumberFmt() == AmdGpu::NumberFormat::Float;
}

} // namespace Shader
