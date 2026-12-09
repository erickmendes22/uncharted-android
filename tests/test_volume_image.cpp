// SPDX-License-Identifier: GPL-2.0-or-later

#include <cassert>
#include "video_core/amdgpu/resource.h"
#include "video_core/texture_cache/volume_image.h"

using namespace VideoCore;

static ImageInfo Bc7Volume(u32 depth) {
    ImageInfo info{};
    info.type = AmdGpu::ImageType::Color3D;
    info.props.is_volume = true;
    info.props.is_block = true;
    info.props.is_tiled = true;
    info.pixel_format = vk::Format::eBc7UnormBlock;
    info.size = {24, 28, depth};
    info.num_bits = 128;
    info.pitch = 32;
    info.tile_mode = AmdGpu::TileMode::Thin1DThin;
    info.array_mode = AmdGpu::ArrayMode::Array1DTiledThin1;
    info.guest_address = 0x10000;
    info.guest_size = 0x400 * depth;
    info.mips_layout[0] = {info.guest_size, 32, 32, 0};
    return info;
}

int main() {
    const auto cached = Bc7Volume(16);
    const auto requested = Bc7Volume(20);
    assert(cached.guest_size == 0x4000 && requested.guest_size == 0x5000);
    assert(CanExpandVolumeDepth(cached, requested));
    assert(!CanExpandVolumeDepth(requested, cached));
    assert(!CanExpandVolumeDepth(cached, cached));
    static_assert(VolumeCopyDepth(16, 20, 0) == 16);
    static_assert(VolumeCopyDepth(20, 16, 0) == 16);
    static_assert(VolumeCopyDepth(16, 20, 1) == 8);
    static_assert(VolumeCopyDepth(16, 20, 5) == 1);

    auto mismatch = requested;
    mismatch.resources.levels = 2;
    assert(!CanExpandVolumeDepth(cached, mismatch));
    mismatch = requested;
    mismatch.bank_swizzle = 1;
    assert(!CanExpandVolumeDepth(cached, mismatch));
    mismatch = requested;
    mismatch.size.height = 29;
    assert(!CanExpandVolumeDepth(cached, mismatch));
    mismatch = requested;
    mismatch.guest_size += 0x400;
    mismatch.mips_layout[0].size = mismatch.guest_size;
    assert(!CanExpandVolumeDepth(cached, mismatch));
}
