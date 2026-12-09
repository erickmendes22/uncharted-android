// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include "video_core/texture_cache/image_info.h"

namespace VideoCore {

inline bool CanExpandVolumeDepth(const ImageInfo& current, const ImageInfo& requested) {
    if (!current.props.is_volume || !requested.props.is_volume || current.props.is_depth ||
        requested.props.is_depth || current.guest_address != requested.guest_address ||
        current.pixel_format != requested.pixel_format || current.type != requested.type ||
        current.size.width != requested.size.width || current.size.height != requested.size.height ||
        current.size.depth == 0 || current.size.depth >= requested.size.depth ||
        current.resources != SubresourceExtent{} || requested.resources != SubresourceExtent{} ||
        current.num_samples != 1 || requested.num_samples != 1 ||
        current.num_bits != requested.num_bits || current.pitch != requested.pitch ||
        current.tile_mode != requested.tile_mode || current.array_mode != requested.array_mode ||
        current.alt_tile != requested.alt_tile || current.bank_swizzle != requested.bank_swizzle ||
        current.props.is_block != requested.props.is_block ||
        current.props.is_pow2 != requested.props.is_pow2 ||
        current.props.is_tiled != requested.props.is_tiled) {
        return false;
    }

    // A compatible single-mip volume has the same tiled slice stride in guest memory.
    const auto& src = current.mips_layout[0];
    const auto& dst = requested.mips_layout[0];
    return src.offset == 0 && dst.offset == 0 && src.pitch == dst.pitch &&
           src.height == dst.height && src.size != 0 && src.size == current.guest_size &&
           dst.size == requested.guest_size &&
           u64(src.size) * requested.size.depth == u64(dst.size) * current.size.depth;
}

constexpr u32 VolumeCopyDepth(u32 source_depth, u32 destination_depth, u32 mip) {
    return std::max(std::min(source_depth, destination_depth) >> mip, 1u);
}

} // namespace VideoCore
