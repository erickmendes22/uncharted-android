// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>

#include "common/types.h"

namespace Common::ShaderCacheVersion {

inline constexpr u32 Binary = 16u;
inline constexpr u32 PipelineKey = 8u;
inline constexpr u32 NativeSrt = 2u;
#if defined(BB_NATIVE_SRT) || defined(BB_GUEST_AOT)
inline constexpr u32 Metadata = 0xA0700003u;
#else
inline constexpr u32 Metadata = 11u;
#endif

inline std::string GenerationSuffix() {
    auto suffix = "-spv" + std::to_string(Binary);
#if defined(BB_NATIVE_SRT) || defined(BB_GUEST_AOT)
    // A pipeline key refers to shader permutation indices, not their complete
    // specialization. Rebuilding only metadata can reassign those indices while
    // old keys still exist. Keep binaries, metadata, profile and keys in one
    // generation whenever any native cache schema changes.
    suffix += "-meta" + std::to_string(Metadata) + "-key" + std::to_string(PipelineKey) +
              "-srt" + std::to_string(NativeSrt);
#endif
    // Keep the legacy backend's existing cache namespace unchanged.
    return suffix;
}

} // namespace Common::ShaderCacheVersion
