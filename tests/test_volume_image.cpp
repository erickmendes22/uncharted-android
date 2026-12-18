// SPDX-License-Identifier: GPL-2.0-or-later

#include <cassert>
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/elden_copy.h"
#include "video_core/renderer_vulkan/elden_effects.h"
#include "video_core/renderer_vulkan/elden_cpu_sync.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/texture_cache/cmask.h"
#include "video_core/texture_cache/image_flags.h"
#include "video_core/texture_cache/tile.h"
#include "video_core/texture_cache/volume_image.h"

using namespace VideoCore;

static ImageInfo Bc7Volume(u32 width, u32 height, u32 depth) {
    ImageInfo info{};
    info.type = AmdGpu::ImageType::Color3D;
    info.props.is_volume = true;
    info.props.is_block = true;
    info.props.is_tiled = true;
    info.pixel_format = vk::Format::eBc7UnormBlock;
    info.size = {width, height, depth};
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
    static_assert(EldenPerf::FeedGeometry(288, 0));
    static_assert(!EldenPerf::FeedGeometry(415, 1));
    static_assert(EldenPerf::FeedGeometry(416, 1));
    static_assert(EldenPerf::FeedGeometry(608, 1));
    static_assert(!EldenPerf::FeedGeometry(609, 1));
    static_assert(!EldenPerf::FeedGeometry(512, 2));
    static_assert(EldenPerf::SpillLimit(1024 * 1024, false) == 4 * 1024 * 1024);
    static_assert(EldenPerf::ProbeQueue(288, 288, false));
    static_assert(!EldenPerf::ProbeQueue(673, 288, false));
    static_assert(EldenPerf::ProbeQueue(760, 384, true));
    static_assert(EldenPerf::SetIndex(3, true) == 1 && EldenPerf::SetIndex(5, true) == 2);
    static_assert(EldenPerf::SpillLimit(1024 * 1024, true) == 6 * 1024 * 1024);
    static_assert(EldenPerf::SpillLimit(7 * 1024 * 1024, true) == 8 * 1024 * 1024);
    static_assert(EldenPerf::FeedEmptyQueue(0, false));
    static_assert(!EldenPerf::FeedEmptyQueue(1, false));
    static_assert(EldenPerf::FeedEmptyQueue(1, true));
    static_assert(!EldenPerf::FeedEmptyQueue(2, true));
    static_assert(!EldenPerf::CanStreamMesh(0, 16384, true));
    static_assert(!EldenPerf::CanStreamMesh(0, 16385, false));
    static_assert(EldenPerf::CanStreamMesh(0, 262144, true));
    static_assert(!EldenPerf::CanStreamMesh(0, 262145, true));
    static_assert(!EldenPerf::CanStreamMesh(~0ull, 32768, true));
    static_assert(EldenPerf::CanStreamMesh(3*1024*1024-32768, 32768, true));
    static_assert(!EldenPerf::CanStreamMesh(3*1024*1024-32767, 32768, true));
    {
        using EldenCpu::MakeSamplerKey;
        AmdGpu::Sampler guest{};
        guest.max_aniso.Assign(AmdGpu::AnisoRatio::Eight);
        guest.max_lod.Assign(2048);
        guest.mip_filter.Assign(AmdGpu::MipFilter::Linear);
        guest.xy_min_filter.Assign(AmdGpu::Filter::AnisoLinear);
        guest.xy_mag_filter.Assign(AmdGpu::Filter::AnisoLinear);
        const auto key = MakeSamplerKey(guest, 0.0f, false);
        assert(key.raw0 == guest.raw0 && key.raw1 == guest.raw1 && key.bias == 0);
        assert(key != MakeSamplerKey(guest, 1.5f, false));
        assert(key != MakeSamplerKey(guest, 0.0f, true));
        auto other = guest;
        other.max_aniso.Assign(AmdGpu::AnisoRatio::One);
        assert(key != MakeSamplerKey(other, 0.0f, false));
        other = guest;
        other.mip_filter.Assign(AmdGpu::MipFilter::Point);
        assert(key != MakeSamplerKey(other, 0.0f, false));
        other = guest;
        other.xy_min_filter.Assign(AmdGpu::Filter::Point);
        assert(key != MakeSamplerKey(other, 0.0f, false));
    }
    static_assert(CanCheckMaybeCpuDirty(ImageFlagBits::MaybeCpuDirty));
    static_assert(!CanCheckMaybeCpuDirty(static_cast<ImageFlagBits>(
        u32(ImageFlagBits::MaybeCpuDirty) | u32(ImageFlagBits::GpuDirty))));
    static_assert(!CanCheckMaybeCpuDirty(static_cast<ImageFlagBits>(
        u32(ImageFlagBits::MaybeCpuDirty) | u32(ImageFlagBits::CpuDirty))));
    static_assert(!CanCheckMaybeCpuDirty(ImageFlagBits::GpuDirty));
    using namespace Vulkan::EldenCopy;
    static_assert(IsLinearU32Word(0x24004));
    static_assert(IsLinearU32Word(0x28024004)); // memory type does not change linear access
    static_assert(!IsLinearU32Word(0x00824004)); // ADD_TID changes address calculation
    static_assert(!IsLinearU32Word(0x40024004)); // not a buffer
    constexpr std::array<u32, 4> params{0x70000000, 0x00040010, 201, 0x24004};
    constexpr std::array<u32, 4> src{0x71000000, 0x00040010, 13176, 0x24004};
    constexpr std::array<u32, 4> dst{0x861ab340, 0x00040010, 473497667, 0x24004};
    constexpr std::array<BoundDescriptor, 3> usage_order{{
        {params, true, false}, {src, true, false}, {dst, true, true},
    }};
    constexpr std::array<BoundDescriptor, 4> sgpr_order{{
        {src, true, false}, {params, true, false}, {{}, false, false}, {dst, true, true},
    }};
    static_assert(FindSlot(usage_order, params, false) == 0);
    static_assert(FindSlot(usage_order, dst, true) == 2);
    static_assert(FindSlot(sgpr_order, params, false) == 1);
    static_assert(FindSlot(sgpr_order, dst, true) == 3);
    static_assert(FindSlot(usage_order, params, true) == InvalidSlot);
    using Vulkan::EldenEffects::NoiseQuarter;
    static_assert(NoiseQuarter(320, 180) && NoiseQuarter(480, 270));
    static_assert(!NoiseQuarter(640, 360) && !NoiseQuarter(320, 181));
    using Vulkan::EldenEffects::Action;
    using Vulkan::EldenEffects::DrawAction;
    static_assert(Action(0x680d67cb, 0x00b5045b) == DrawAction::SkipNoiseFog);
    static_assert(Action(0x680d67cb, 0x36431c64) == DrawAction::None);
    static_assert(Action(0xbb6763bc, 0x389e7cbf) == DrawAction::ClearFogIntermediate);
    static_assert(Action(0xbb6763bc, 0x256a4cc7) == DrawAction::ResolveNoiseFog);
    static_assert(Action(0xbb6763bc, 0x9b8bdc02) == DrawAction::None);
    static_assert(Action(0x8af5628d, 0x44d8355d) == DrawAction::SkipVolumeComposite);
    static_assert(Action(0x94ccd458, 0x36431c64) == DrawAction::SkipNoiseFog);
    static_assert(Action(0x94ccd458, 0x00b5045b) == DrawAction::SkipNoiseFog);
    static_assert(Action(0x3f341b50, 0x00b5045b) == DrawAction::None);
    static_assert(Action(0xbb6763bc, 0x44236b15) == DrawAction::ClearFogIntermediate);
    static_assert(Action(0x37e9fb2c, 0xb86a58ce) == DrawAction::ResolveTemporal);
    static_assert(Action(0xbb6763bc, 0xc0d21719) == DrawAction::ResolveNoiseFog);
    static_assert(Action(0xe8b088cf, 0x65b63fb0) == DrawAction::None);
    static_assert(Action(0xbb6763bc, 0x9b8bdc02) == DrawAction::None);
    static_assert(Action(0x8af5628d, 0xedf1fda0) == DrawAction::None);
    static_assert(Vulkan::EldenEffects::IsGbufferDraw(0x3e561c71, 0x9c0e8998));
    static_assert(Vulkan::EldenEffects::IsGbufferDraw(0xd3286979, 0x455f6cb8));
    static_assert(!Vulkan::EldenEffects::IsGbufferDraw(0x3e561c71, 0xb86a58ce));
    using Vulkan::EldenEffects::IsExposureReadbackDispatch;
    static_assert(IsExposureReadbackDispatch(0x23a45031, 1, 1, 1));
    static_assert(!IsExposureReadbackDispatch(0x23a45031, 112, 63, 1));
    static_assert(!IsExposureReadbackDispatch(0x41db471c, 1, 1, 1));
    static_assert(IsLinearU32XYZWord(0x6c1ac));
    static_assert(!IsLinearU32XYZWord(0x24004));
    static_assert(RecordRange(0,0,63,64,13176,563587740).size == 256);
    static_assert(RecordRange(0x1f8de6d5,0,63,64,32728,563587740).dst ==
                  u64(0x1f8de6d5)*4);
    static_assert(RecordRange(0x1f8de6d5,0,63,64,32728,563587740).size == 256);
    static_assert(!Contiguous(RecordRange(0,128,63,64,32728,563587740),
                             RecordRange(0x1f8de6d5,0,63,64,32728,563587740)));
    static_assert(FitsParameterWindow(0, 199, 199, 3));
    static_assert(!FitsParameterWindow(1, 199, 199, 3));
    static_assert(DestinationRecords(std::array{0u, 0u, 63u, 64u, 64u, 47u},
                                     64, 0x1f1ee740, 3) == 112);
    constexpr auto xyz199 = [] {
        std::array<u32, 597> table{};
        for (u32 i = 0; i < 199; ++i) {
            table[i*3] = i*64;
            table[i*3+1] = i*64;
            table[i*3+2] = 63;
        }
        return table;
    }();
    static_assert(DestinationRecords(xyz199, 64, 473497667, 3) == 199u * 64u);
    static_assert(FitsParameterWindow(0, 199, 201));
    static_assert(!FitsParameterWindow(1, 199, 201));
    static_assert(!FitsParameterWindow(0xffffffffu, 199, 201));
    constexpr auto table199 = [] {
        std::array<u32, 201> table{};
        for (u32 i = 0; i < table.size(); ++i) table[i] = i * 64;
        return table;
    }();
    static_assert(DestinationRecords(table199, 64, 473497667) == 199u * 64u);
    constexpr u32 advertised = 0x1f1ee740;
    static_assert(DestinationRecords(std::array{0u, 599u, 99u}, 64, advertised) == 64);
    static_assert(DestinationRecords(std::array{17u, 0u, 31u}, 64, advertised) == 49);
    static_assert(DestinationRecords(std::array{4u, 8u, 12u, 2u}, 64, advertised) == 17);
    static_assert(DestinationRecords(std::array{advertised - 9, 8u, 31u}, 64, advertised) ==
                  advertised);
    static_assert(DestinationRecords(std::array{0xfffffff0u, 0u, 63u}, 64, advertised) ==
                  advertised);
    static_assert(DestinationRecords(std::array{17u, 0u, 31u}, 0, advertised) == advertised);
    static_assert(DestinationRecords(std::array{17u, 0u}, 64, advertised) == advertised);

    // The 960x540 RGBA16F surface has a 1024x1024 padded base and six mip levels.
    constexpr auto mode = AmdGpu::TileMode::Thin2DThin;
    static_assert(IsMacroTiledMip(1024, 1024, 64, 1, mode, 0, false));
    static_assert(IsMacroTiledMip(128, 128, 64, 1, mode, 3, false));
    static_assert(!IsMacroTiledMip(64, 64, 64, 1, mode, 4, false));
    static_assert(!IsMacroTiledMip(32, 16, 64, 1, mode, 5, false));
    static_assert(std::get<2>(ImageSizeMacroTiled(1024, 1024, 64, 1, mode, false)) == 0x800000);
    static_assert(std::get<2>(ImageSizeMicroTiled(64, 64, 1, 64, 1)) == 0x8000);
    static_assert(std::get<2>(ImageSizeMicroTiled(32, 16, 1, 64, 1)) == 0x1000);

    ImageInfo row{};
    row.type = AmdGpu::ImageType::Color1D;
    row.size = {1024, 1, 1};
    row.num_bits = 16;
    row.pixel_format = vk::Format::eR16Sfloat;
    row.props.is_tiled = true;
    row.tile_mode = AmdGpu::TileMode::Thin2DThin;
    row.array_mode = AmdGpu::ArrayMode::Array2DTiledThin1;
    row.pitch = 1024;
    row.guest_address = 0x10883b0000;
    row.guest_size = 0x40000;
    row.mips_layout[0] = {row.guest_size, 1024, 128, 0};
    auto row_as_2d = row;
    row_as_2d.type = AmdGpu::ImageType::Color2D;
    assert(row_as_2d.IsSingleRowAliasOf(row));
    assert(row.IsSingleRowAliasOf(row_as_2d));
    auto different = row_as_2d;
    different.guest_address += 256;
    assert(!different.IsSingleRowAliasOf(row));
    different = row_as_2d;
    different.mips_layout[0].height = 64;
    assert(!different.IsSingleRowAliasOf(row));
    different = row_as_2d;
    different.resources.levels = 2;
    assert(!different.IsSingleRowAliasOf(row));
    different = row_as_2d;
    different.props.is_depth = true;
    assert(!different.IsSingleRowAliasOf(row));
    different = row_as_2d;
    different.size.height = 540;
    assert(!different.IsSingleRowAliasOf(row));
    different = row_as_2d;
    different.bank_swizzle = 1;
    assert(!different.IsSingleRowAliasOf(row));

    const auto cached = Bc7Volume(24, 28, 16);
    const auto requested = Bc7Volume(24, 28, 20);
    assert(cached.guest_size == 0x4000 && requested.guest_size == 0x5000);
    assert(CanCopyVolumeAlias(cached, requested));
    assert(CanCopyVolumeAlias(requested, cached));
    assert((VolumeCopyExtent(cached.size, requested.size, 0) == Extent3D{24, 28, 16}));
    assert((VolumeCopyExtent(requested.size, cached.size, 1) == Extent3D{12, 14, 8}));
    assert((VolumeCopyExtent(cached.size, requested.size, 5) == Extent3D{1, 1, 1}));

    const auto narrower = Bc7Volume(16, 28, 16);
    const auto wider_and_deeper = Bc7Volume(24, 28, 28);
    assert(wider_and_deeper.guest_size == 0x7000);
    assert(CanCopyVolumeAlias(narrower, wider_and_deeper));
    assert(CanCopyVolumeAlias(wider_and_deeper, narrower));
    assert((VolumeCopyExtent(narrower.size, wider_and_deeper.size, 0) ==
            Extent3D{16, 28, 16}));
    assert(CanCopyVolumeAlias(cached, Bc7Volume(32, 32, 16)));
    assert(!CanCopyVolumeAlias(narrower, Bc7Volume(13, 28, 28)));
    assert(!CanCopyVolumeAlias(narrower, Bc7Volume(24, 26, 28)));

    auto mismatch = requested;
    mismatch.resources.levels = 2;
    assert(!CanCopyVolumeAlias(cached, mismatch));
    mismatch = requested;
    mismatch.bank_swizzle = 1;
    assert(!CanCopyVolumeAlias(cached, mismatch));
    mismatch = requested;
    mismatch.size.height = 29;
    mismatch.mips_layout[0].height = 64;
    assert(!CanCopyVolumeAlias(cached, mismatch));
    mismatch = requested;
    mismatch.guest_size += 0x400;
    mismatch.mips_layout[0].size = mismatch.guest_size;
    assert(!CanCopyVolumeAlias(cached, mismatch));
    static_assert(!SubresourceExtent{4, 1}.Contains({2, 6}));
    static_assert(!SubresourceExtent{2, 6}.Contains({4, 1}));
    static_assert(SubresourceExtent{4, 6}.Contains({2, 6}));
}
