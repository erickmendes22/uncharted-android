// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include "video_core/texture_cache/image_info.h"

namespace VideoCore {

inline bool SameVolumeTiling(const ImageInfo& current, const ImageInfo& requested) {
    return current.pitch == requested.pitch && current.tile_mode == requested.tile_mode &&
           current.array_mode == requested.array_mode && current.alt_tile == requested.alt_tile &&
           current.bank_swizzle == requested.bank_swizzle &&
           current.props.is_block == requested.props.is_block &&
           current.props.is_pow2 == requested.props.is_pow2 &&
           current.props.is_tiled == requested.props.is_tiled;
}

constexpr Extent3D VolumeCopyExtent(Extent3D source, Extent3D destination, u32 mip) {
    return {
        std::max(std::min(source.width, destination.width) >> mip, 1u),
        std::max(std::min(source.height, destination.height) >> mip, 1u),
        std::max(std::min(source.depth, destination.depth) >> mip, 1u),
    };
}

inline bool CanCopyVolumeAlias(const ImageInfo& current, const ImageInfo& requested) {
    if (!current.props.is_volume || !requested.props.is_volume || current.props.is_depth ||
        requested.props.is_depth || current.guest_address != requested.guest_address ||
        current.pixel_format != requested.pixel_format || current.type != requested.type ||
        current.size.depth == 0 || requested.size.depth == 0 ||
        current.resources != SubresourceExtent{} || requested.resources != SubresourceExtent{} ||
        current.num_samples != 1 || requested.num_samples != 1 ||
        current.num_bits != requested.num_bits || !SameVolumeTiling(current, requested)) {
        return false;
    }

    const auto common = VolumeCopyExtent(current.size, requested.size, 0);
    if (current.props.is_block &&
        ((current.size.width != requested.size.width && common.width % 4 != 0) ||
         (current.size.height != requested.size.height && common.height % 4 != 0))) {
        // A partial BC block must end at the image edge on both sides of the copy.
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

} // namespace VideoCore
