// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "bbport_toggles.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/image_flags.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/volume_image.h"

namespace VideoCore::ImageLookup {

// The existing FindImage perfect-match predicate. Overlap resolution and image
// creation are deliberately outside this candidate lookup.
inline bool IsPerfectMatch(const ImageInfo& current, const ImageInfo& requested,
                           AmdGpu::ImageType view_type, bool exact_fmt) {
    return current.guest_address == requested.guest_address &&
           current.guest_size == requested.guest_size && current.size == requested.size &&
           current.resources.Contains(requested.resources) &&
           (!requested.props.is_volume || SameVolumeTiling(current, requested)) &&
           IsVulkanFormatCompatible(current.pixel_format, requested.pixel_format) &&
           current.type == requested.type && current.num_samples == requested.num_samples &&
           IsViewTypeCompatible(view_type, current.type) &&
           (!exact_fmt || requested.pixel_format == current.pixel_format);
}

struct Result {
    ImageId exact{};
    u64 page_entries = 0; // includes repeated IDs in different pages
};

// Collect exactly the same ordered IDs as ForEachImageInRegion. An image is
// registered once in each covered page: a single-page query needs no temporary
// Picked marks. Multi-page queries retain the original Picked deduplication,
// using the output list itself to clear the marks instead of a second vector.
// Existing Picked flags are always honored and remain unchanged.
//
// The output ids must initially be empty. The caller must hold the image
// registry mutex. No callback may mutate the
// registry while this collection runs. The one returned ID list is
// also the input to ResolveOverlap when there is no perfect match.
template <u32 PageBits, bool CountEntries = false, class PageTable, class Images, class ImageIds>
Result Collect(const ImageInfo& requested, AmdGpu::ImageType view_type, bool exact_fmt,
               PageTable& page_table, Images& images, ImageIds& ids) {
    const VAddr address = requested.guest_address;
    const VAddr end = address + requested.guest_size;
    const u64 first_page = address >> PageBits;
    const u64 last_page = (end - 1) >> PageBits;
    const bool multiple_pages = first_page != last_page;
    Result result;
    for (u64 page = first_page; page <= last_page; ++page) {
        const auto* entry = page_table.find(page);
        if (!entry) {
            continue;
        }
        if constexpr (CountEntries) {
            result.page_entries += entry->size();
        }
        for (const ImageId id : *entry) {
            auto& image = images[id];
            if (image.flags & ImageFlagBits::Picked) {
                continue;
            }
            // These immutable bounds already live next to flags in Image's hot
            // fields. Its constructor initializes them from info.address/size;
            // resizing/replacing an image creates and registers a new image.
            if (image.guest_begin >= end || address >= image.guest_end) {
                continue;
            }
            if (multiple_pages) {
                image.flags |= ImageFlagBits::Picked;
            }
            ids.push_back(id);
            if (IsPerfectMatch(image.info, requested, view_type, exact_fmt)) {
                result.exact = id; // preserve the original last-perfect-match choice
            }
        }
    }
    if (multiple_pages) {
        for (const auto id : ids) {
            images[id].flags &= ~ImageFlagBits::Picked;
        }
    }
    return result;
}

// Shared by production and the CPU test so instrumentation's actual sampled
// branches/atomics are included when measuring the new path. No atomic or
// timer is used per image, and unsampled queries do not count page entries.
template <u32 PageBits, class PageTable, class Images, class ImageIds>
Result CollectWithDiagnostics(const ImageInfo& requested, AmdGpu::ImageType view_type,
                              bool exact_fmt, PageTable& page_table, Images& images,
                              ImageIds& ids, u64& sample_sequence) {
    const bool sample = BbStats::Enabled() && (++sample_sequence & 63) == 0;
    const auto result = sample
        ? Collect<PageBits, true>(requested, view_type, exact_fmt, page_table, images, ids)
        : Collect<PageBits, false>(requested, view_type, exact_fmt, page_table, images, ids);
    if (sample) {
        BbStats::find_image_region_samples.fetch_add(1, std::memory_order_relaxed);
        BbStats::find_image_region_entries.fetch_add(result.page_entries, std::memory_order_relaxed);
        BbStats::find_image_region_overlaps.fetch_add(ids.size(), std::memory_order_relaxed);
        if (result.exact) {
            BbStats::find_image_region_exact.fetch_add(1, std::memory_order_relaxed);
            if (ids.size() > 1) {
                BbStats::find_image_region_aliased_exact.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return result;
}

} // namespace VideoCore::ImageLookup
