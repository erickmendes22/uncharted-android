// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstring>
#include <type_traits>

#include "bbport_toggles.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/resource.h"

namespace Vulkan::ImageDescCache {

// Diagnostic classification of the descriptor classes enabled by this change.
// This must never decide image identity, image views, barriers or cache validity.
inline bool PreviouslyPlain(const AmdGpu::Image& sharp, const Shader::ImageResource& res) {
    return !res.is_written && !res.is_depth && !res.is_array && !res.table_count &&
           sharp.GetBaseType() == AmdGpu::ImageType::Color2D;
}

inline void Record(bool elden, bool hit, const AmdGpu::Image& sharp,
                   const Shader::ImageResource& res) {
    if (!elden) {
        return;
    }
    // Preserve the existing totals. The extra counters are opt-in diagnostics,
    // shared with the CPU test so their actual branches/atomics are measured.
    (hit ? BbStats::desc_decode_hits : BbStats::desc_decode_misses)
        .fetch_add(1, std::memory_order_relaxed);
    if (BbStats::Enabled() && !PreviouslyPlain(sharp, res)) {
        (hit ? BbStats::desc_decode_extended_hits : BbStats::desc_decode_extended_misses)
            .fetch_add(1, std::memory_order_relaxed);
    }
}

// Decode-only cache: ImageInfo/ImageViewInfo depend on all 32 T# bytes and the
// written/depth/array flags. sceKernelIsNeoMode is constant zero in this port.
// Resource-table/mip-fallback options affect sharp fetching or the caller's
// mutable descriptor copy, not these constructors. The identity/view memos
// remain separate and retain their existing eligibility/invalidation rules.
template <class Cache, class Overflow>
auto& FindOrDecode(const AmdGpu::Image& sharp, const Shader::ImageResource& res, u64 hash,
                   Cache& cache, Overflow& overflow, u64 bind_epoch, u64& use_counter,
                   bool elden, bool disabled) {
    std::array<u64, 4> key;
    static_assert(sizeof(key) == sizeof(sharp));
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2;
    auto* set = &cache[(hash % (cache.size() / 2)) * 2];
    const auto matches = [&](const auto& entry) {
        return entry.flags == flags && entry.sharp == key;
    };
    auto* slot = &set[0];
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Keep the existing two-way LRU, pinning and overflow behavior.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (slot->pinned == bind_epoch) {
            slot = &overflow.emplace_back();
        }
    }
    slot->last_use = ++use_counter;
    auto& entry = *slot;
    const bool hit = !disabled && matches(entry);
    Record(elden, hit, sharp, res);
    if (!hit) {
        using Desc = std::remove_cvref_t<decltype(entry.desc)>;
        entry.desc = Desc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.view_memo = {};
    }
    return entry;
}

} // namespace Vulkan::ImageDescCache
