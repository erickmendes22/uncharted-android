// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/elden_image_cache.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/texture_cache/image_flags.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/volume_image.h"

namespace VideoCore::ImageIdentity {

template <class Binding>
struct Entry {
    VAddr address = 0;
    u64 size = 0;
    Extent3D extent{};
    vk::Format format{};
    AmdGpu::ImageType type{};
    AmdGpu::ImageType view_type{};
    bool exact_fmt = false;
    bool is_volume = false;
    Binding binding{};
    u32 samples = 0;
    u32 levels = 0;
    u32 layers = 0;
    u64 generation = ~0ULL;
    ImageId image_id{};
    int view_mip = -1;
    int view_slice = -1;
    bool exact_candidate = false;
    bool aliased_exact = false;
};

template <class Desc>
u64 Hash(const Desc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    u64 hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
               u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
               u64(exact_fmt) << 63 ^ u64(desc.view_info.type) << 36 ^ u64(info.num_samples) << 53;
    hash = (hash ^ hash >> 33) * 0xFF51AFD7ED558CCDull;
    hash = (hash ^ hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    return hash ^ hash >> 33;
}

template <class Binding, class Desc>
bool KeyMatches(const Entry<Binding>& cached, const Desc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    return cached.address == info.guest_address && cached.size == info.guest_size &&
           cached.extent == info.size && cached.format == info.pixel_format &&
           cached.type == info.type && cached.view_type == desc.view_info.type &&
           cached.samples == info.num_samples && cached.exact_fmt == exact_fmt &&
           cached.is_volume == bool(info.props.is_volume) &&
           cached.binding == desc.type && cached.levels == info.resources.levels &&
           cached.layers == info.resources.layers;
}

template <class Binding, class Desc, class Images>
bool StillExact(const Entry<Binding>& cached, const Desc& desc, const Images& images) {
    if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id ||
        !images.is_allocated(cached.image_id)) {
        return false;
    }
    const auto& image = images[cached.image_id];
    const auto& info = desc.info;
    return True(image.flags & ImageFlagBits::Registered) &&
           image.info.guest_address == info.guest_address && image.info.guest_size == info.guest_size &&
           image.info.size == info.size && image.info.pixel_format == info.pixel_format &&
           image.info.type == info.type && image.info.num_samples == info.num_samples;
}

// Call only after a complete key match, with the registry mutex held. The entry
// must come from the perfect-match scan, never ResolveOverlap or a new image.
// FindImage takes a non-recursive mutex and cannot run inside a region-walk
// callback while that walk temporarily marks other candidates Picked.
// With an unchanged regional epoch, the ordered registry and immutable identity
// fields are unchanged, so its last perfect match remains the same even when
// other images alias that region. Content refresh and metadata are NOT memoized.
// For non-volume images the key preserves every requested input of the perfect
// predicate. For volumes, the selected image matched the old tiling tuple; an
// equal tuple now preserves the same predicate for every candidate. is_volume
// in the key prevents switching that test off or on between queries. Other
// layout fields, metadata and contents do not affect perfect-match selection;
// callers still handle refresh, metadata, views and barriers separately.
template <class Binding, class Desc, class Images>
bool CanReuseExact(const Entry<Binding>& cached, const Desc& desc, const Images& images,
                   u64 current_epoch) {
    return cached.exact_candidate && cached.generation == current_epoch &&
           StillExact(cached, desc, images) &&
           False(images[cached.image_id].flags & ImageFlagBits::Picked) &&
           (!desc.info.props.is_volume ||
            SameVolumeTiling(images[cached.image_id].info, desc.info));
}

// Diagnostic only: count cache hits outside the former color-only scope.
// Hits gained within that old scope are not part of this counter.
// Runtime and the CPU lookup test share this code, including the classification
// and enabled atomics. Call only after a successful Elden identity-cache hit.
template <class Desc>
void RecordExtendedHit(const Desc& desc) {
    if (!BbStats::Enabled() || EldenImageCache::IsExactColorLookup(desc)) {
        return;
    }
    using Binding = decltype(desc.type);
    BbStats::find_image_extended_hits.fetch_add(1, std::memory_order_relaxed);
    switch (desc.type) {
    case Binding::Texture:
        BbStats::find_image_extended_texture_hits.fetch_add(1, std::memory_order_relaxed);
        break;
    case Binding::Storage:
        BbStats::find_image_extended_storage_hits.fetch_add(1, std::memory_order_relaxed);
        break;
    case Binding::RenderTarget:
        BbStats::find_image_extended_render_target_hits.fetch_add(1, std::memory_order_relaxed);
        break;
    case Binding::DepthTarget:
        BbStats::find_image_extended_depth_target_hits.fetch_add(1, std::memory_order_relaxed);
        break;
    case Binding::VideoOut:
        BbStats::find_image_extended_video_out_hits.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}

template <class Desc>
auto Remember(const Desc& desc, bool exact_fmt, ImageId id, u64 epoch,
              int view_mip, int view_slice, bool exact_candidate, bool aliased_exact) {
    const auto& info = desc.info;
    return Entry<decltype(desc.type)>{
        .address = info.guest_address, .size = info.guest_size, .extent = info.size,
        .format = info.pixel_format, .type = info.type, .view_type = desc.view_info.type,
        .exact_fmt = exact_fmt, .is_volume = bool(info.props.is_volume),
        .binding = desc.type, .samples = info.num_samples,
        .levels = info.resources.levels, .layers = info.resources.layers,
        .generation = epoch, .image_id = id, .view_mip = view_mip, .view_slice = view_slice,
        .exact_candidate = exact_candidate, .aliased_exact = exact_candidate && aliased_exact,
    };
}

} // namespace VideoCore::ImageIdentity
