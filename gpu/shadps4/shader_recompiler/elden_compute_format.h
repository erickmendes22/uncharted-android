// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "shader_recompiler/resource.h"

namespace Shader {

// Startup compute 57357312 uses different storage image formats in different
// permutations. 0.1.49 log (891.14): data=2 number=0 => R16_UNORM, NOT RGBA32F.
// Keep the exact format in specialization equality. Values are SPIR-V ImageFormat.
inline constexpr u64 EldenStartupCompute = 0x57357312;
enum class EldenStorageFormat : u8 { Unknown = 0, Rgba32f = 1, R16 = 14 };

constexpr EldenStorageFormat SelectEldenStorageFormat(bool rgba32f, bool r16, u64 shader_hash,
                                                      const ImageResource& resource,
                                                      const AmdGpu::Image& image) {
    if (shader_hash != EldenStartupCompute || !resource.is_written || resource.is_depth ||
        resource.is_atomic || resource.table_count) return EldenStorageFormat::Unknown;
    if (rgba32f && image.GetDataFmt() == AmdGpu::DataFormat::Format32_32_32_32 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Float) return EldenStorageFormat::Rgba32f;
    if (r16 && image.GetDataFmt() == AmdGpu::DataFormat::Format16 &&
        image.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) return EldenStorageFormat::R16;
    return EldenStorageFormat::Unknown;
}

} // namespace Shader
