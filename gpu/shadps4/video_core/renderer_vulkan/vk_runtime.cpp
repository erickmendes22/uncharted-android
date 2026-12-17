// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "elden_pair.h"
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cstdlib>
#include "video_core/renderer_vulkan/elden210.h"
#include <boost/container/small_vector.hpp>
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/volume_image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static std::pair<u32, u32> SanitizeCopyLayers(const VideoCore::ImageInfo& src_info,
                                              const VideoCore::ImageInfo& dst_info,
                                              const u32 depth) {
    const auto vk_src_type = ConvertImageType(src_info.type);
    const auto vk_dst_type = ConvertImageType(dst_info.type);

    u32 src_layers = src_info.resources.layers;
    u32 dst_layers = dst_info.resources.layers;

    // 3D images can only use 1 layer.
    if (vk_src_type == vk::ImageType::e3D && src_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D source layers {} to 1.", src_layers);
        src_layers = 1;
    }
    if (vk_dst_type == vk::ImageType::e3D && dst_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D destination layers {} to 1.", dst_layers);
        dst_layers = 1;
    }

    // If the image type is equal, layer count must match. Take the minimum of both.
    if (vk_src_type == vk_dst_type) {
        if (src_layers != dst_layers) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy source layers {} and destination layers {} to minimum.",
                        src_layers, dst_layers);
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
    } else {
        // For 2D <-> 3D copies, 2D layer count must equal 3D depth.
        if (vk_src_type == vk::ImageType::e2D && vk_dst_type == vk::ImageType::e3D &&
            src_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D source layers {} to 3D destination depth {}", src_layers,
                        depth);
            src_layers = std::min(src_layers, depth);
        }
        if (vk_src_type == vk::ImageType::e3D && vk_dst_type == vk::ImageType::e2D &&
            dst_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D destination layers {} to 3D source depth {}", dst_layers,
                        depth);
            dst_layers = std::min(dst_layers, depth);
        }
    }

    return std::make_pair(src_layers, dst_layers);
}

static u64 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u64 row_pitch = ((u64(row_length) + block[0] - 1) / block[0]) * block_size;
    const u64 slice_pitch = ((u64(height) + block[1] - 1) / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 num_slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    const auto* er_exact = std::getenv("BB_ELDEN_EXACT_READS");
    exact_reads = BbSettings::Get().elden_ring && (!er_exact || *er_exact == '1');
    narrow_war = exact_reads && Er210::Enabled("BB_ELDEN_WAR211");
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);

    memory_barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
    memory_barrier.dstAccessMask =
        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
    if (BbSettings::Get().elden_ring && ++input_frames == 300) {
        std::printf("ER77 previously untracked input conflicts over 300 frames: %llu\n",
                    static_cast<unsigned long long>(input_conflicts));
        if (exact_reads) {
            std::printf("ER211 over 300 frames pureWAR=%u narrow=%u disjointQueries=%u\n",
                        pure_war_count, narrow_count, candidate_pages);
            for (unsigned i = 0; i < 2; ++i) {
                auto& p = probes[i];
                std::printf("ER211 %s queries=%u priorWrite=%u shaderRead=%u inputRead=%u adjacent=%u\n",
                            i ? "shader" : "other", p.tested, p.prior_write, p.shader, p.input, p.adjacent);
                p = {};
            }
            pure_war_count = narrow_count = candidate_pages = 0;
            std::printf("ER216 d32275e0 45x1x1 input WAR checked=%u scoped=%u over 300 frames\n",
                        input_checks, input_scoped);
            std::printf("ER216 shader buffer barriers scoped=%u over 300 frames\n", shader_scoped);
            std::printf("ER219 scoped copy barriers=%u over 300 frames\n", scoped_copies);
            scoped_copies = 0;
            shader_scoped = input_checks = input_scoped = 0;
        }
        if (Trail::Active(scheduler))
            Trail::PeriodicDepth(scheduler.GetWorkSemaphore()->KnownGpuTick());
        input_frames = 0;
        input_conflicts = 0;
    }
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    if (copies.empty()) return;
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);
    const auto plan = EldenWork::PlanCopies(copies);
    bool needs_flush = false;
    EldenWork::VisitCopySide<false>(copies, plan.source, [&](u64 offset, u64 size) {
        if (!needs_flush) needs_flush = IsBufferAccessed(src, offset, size);
    });
    EldenWork::VisitCopySide<true>(copies, plan.destination, [&](u64 offset, u64 size) {
        if (!needs_flush) needs_flush = IsBufferAccessed(dst, offset, size, true);
    });
    if (needs_flush) FlushBarriers();

    scheduler.RecordGuest([src_handle = src->Handle(), dst_handle = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src_handle, dst_handle, regions.size(), regions.data());
    });
    if (Trail::Active(scheduler)) {
        ComputeTrace::Sample trace{};
        trace.epoch = access_epoch;
        for (u32 i = 0; i < copies.size() && i < trace.ranges.size() / 2; ++i) {
            const auto& region = copies[i];
            for (const bool write : {false, true}) {
                const auto* buf = write ? dst : src;
                const auto off = write ? region.dstOffset : region.srcOffset;
                trace.Add({buf->cpu_addr ? buf->cpu_addr + off : 0, region.size, off, region.size,
                           buf->SizeBytes(), reinterpret_cast<u64>(buf), i, 0, write});
            }
        }
        trace.expected = trace.count = u32(copies.size()) * 2;
        Trail::Note({"copy", src->cpu_addr, dst->cpu_addr, copies.front().dstOffset,
                     scheduler.CurrentTick(), u32(copies.size()), u32(copies.front().size), 0}, &trace);
        Trail::Boundary(scheduler);
    }

    EldenWork::VisitCopySide<false>(copies, plan.source, [&](u64 offset, u64 size) {
        AccessBuffer(src, offset, size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    });
    EldenWork::VisitCopySide<true>(copies, plan.destination, [&](u64 offset, u64 size) {
        AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    });
    if (copies.size() > 4 && (plan.source.exact || plan.destination.exact) && BbStats::Enabled()) {
        BbStats::sparse_copy_batches.fetch_add(1, std::memory_order_relaxed);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, size, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(handle, offset, size, value);
    });

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    if (IsBufferAccessed(dst, offset, sizeof(value), true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.updateBuffer(handle, offset, sizeof(value), &value);
    });

    AccessBuffer(dst, offset, sizeof(value), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    BeforeImageAccess();
    if (scene_targets) scene_targets->NativeAccess(*image, dst_access);
    if (BbSettings::Get().elden_ring && Er210::Fast() && !image->scene_proxy &&
        !image->usage.storage && !image->usage.render_target && !image->info.props.is_depth &&
        dst_layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
        dst_access == vk::AccessFlagBits2::eShaderRead && image->backing->subresource_states.empty()) {
        const auto& state=image->backing->state;
        if (state.layout==dst_layout && state.access_mask==dst_access && state.pl_stage==dst_stage) {
            ++Er210::stats.readonly;
            return false;
        }
    }
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    return image_barriers.size() != prev_num_barriers;
}

Runtime::TransferMark::TransferMark(Runtime& runtime, const char* what,
                                    const VideoCore::Image& image) {
    profiler = GpuProfiler::Get();
    if (!profiler || !profiler->Records(&runtime.scheduler)) {
        profiler = nullptr;
        return;
    }
    resume = profiler->Current();
    const auto& info = image.info;
    const u64 key = (u64(reinterpret_cast<uintptr_t>(what)) << 20) ^
                    (u64(info.pixel_format) << 40) ^ (u64(info.size.width) << 16) ^
                    info.size.height ^ 0x7A5Full;
    profiler->Mark(key, [&] {
        return fmt::format("{} {} {}x{}", what, vk::to_string(info.pixel_format),
                           info.size.width, info.size.height);
    });
}

Runtime::TransferMark::~TransferMark() {
    if (profiler && resume) {
        profiler->Resume(resume);
    }
}

static std::optional<VideoCore::SubresourceRange>
SingleCopyRange(std::span<const vk::BufferImageCopy> copies) {
    if (!BbSettings::Get().spider_man || copies.size() != 1) {
        return std::nullopt;
    }
    const auto& range = copies.front().imageSubresource;
    return VideoCore::SubresourceRange{
        .base = {.level = range.mipLevel, .layer = range.baseArrayLayer},
        .extent = {.levels = 1, .layers = range.layerCount},
    };
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);
    const TransferMark mark{*this, "image upload", *dst};

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite, SingleCopyRange(upload_copies));
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_handle = src->Handle(), image = dst->GetImage(),
                      regions = scheduler.RecordData(upload_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_handle, image, vk::ImageLayout::eTransferDstOptimal,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);
    const TransferMark mark{*this, "image download", *src};

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead, SingleCopyRange(download_copies));
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([image = src->GetImage(), buffer = dst->Handle(),
                      regions = scheduler.RecordData(download_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    const bool same_units = src->info.props.is_block == dst->info.props.is_block;
    const u32 base_width = same_units ? std::min(src->info.size.width, dst->info.size.width)
                                      : src->info.size.width;
    const u32 base_height = same_units ? std::min(src->info.size.height, dst->info.size.height)
                                       : src->info.size.height;
    const u32 base_depth =
        dst->info.type == AmdGpu::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    const bool src_is_2d = ConvertImageType(src->info.type) == vk::ImageType::e2D;
    const bool src_is_3d = ConvertImageType(src->info.type) == vk::ImageType::e3D;

    const bool dst_is_2d = ConvertImageType(dst->info.type) == vk::ImageType::e2D;
    const bool dst_is_3d = ConvertImageType(dst->info.type) == vk::ImageType::e3D;

    const bool is_2d_to_3d = src_is_2d && dst_is_3d;
    const bool is_3d_to_2d = src_is_3d && dst_is_2d;
    const bool is_same_type = !is_2d_to_3d && !is_3d_to_2d;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const u32 mip_w = std::max(base_width >> mip, 1u);
        const u32 mip_h = std::max(base_height >> mip, 1u);
        const u32 mip_d = std::max(base_depth >> mip, 1u);

        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, mip_d);

        vk::ImageCopy region{};
        region.srcSubresource.aspectMask = src_aspect;
        region.srcSubresource.mipLevel = mip;
        region.srcSubresource.baseArrayLayer = 0;
        region.dstSubresource.aspectMask = dst_aspect;
        region.dstSubresource.mipLevel = mip;
        region.dstSubresource.baseArrayLayer = 0;

        if (is_same_type) {
            // 2D->2D OR 3D->3D
            if (src_is_3d) {
                // 3D images must use layerCount=1
                region.srcSubresource.layerCount = 1;
                region.dstSubresource.layerCount = 1;
                if (src->info.pixel_format == dst->info.pixel_format) {
                    const auto common = VideoCore::VolumeCopyExtent(src->info.size, dst->info.size,
                                                                    mip);
                    region.extent = vk::Extent3D(common.width, common.height, common.depth);
                } else {
                    const u32 copy_depth =
                        std::min(mip_d, std::max(src->info.size.depth >> mip, 1u));
                    region.extent = vk::Extent3D(mip_w, mip_h, copy_depth);
                }
            } else {
                // Array images
                const u32 copy_layers = std::min(src_layers, dst_layers);
                region.srcSubresource.layerCount = copy_layers;
                region.dstSubresource.layerCount = copy_layers;
                region.extent = vk::Extent3D(mip_w, mip_h, 1);
            }
        } else if (is_2d_to_3d) {
            // 2D array -> 3D volume
            region.srcSubresource.layerCount = src_layers;
            region.dstSubresource.layerCount = 1;
            region.extent = vk::Extent3D(mip_w, mip_h, src_layers);
        } else if (is_3d_to_2d) {
            // 3D volume -> 2D array
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.layerCount = dst_layers;
            region.extent = vk::Extent3D(mip_w, mip_h, dst_layers);
        }

        regions.push_back(region);
    }

    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      regions](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, regions);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                  const VideoCore::Buffer* buffer, u64 offset) {
    const auto resources = VideoCore::SubresourceExtent{
        std::min(src->info.resources.levels, dst->info.resources.levels),
        std::min(src->info.resources.layers, dst->info.resources.layers),
    };
    for (u32 mip = 0; mip < resources.levels; ++mip) {
        const auto extent = VideoCore::VolumeCopyExtent(src->info.size, dst->info.size, mip);
        vk::BufferImageCopy copy = {
            .bufferOffset = offset,
            .imageSubresource = {
                .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = resources.layers,
            },
            .imageExtent = {extent.width, extent.height, extent.depth},
        };
        // The transfer helpers order both directions of access before reusing scratch.
        DownloadImage(src, buffer, std::span{&copy, 1});
        copy.imageSubresource.aspectMask = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
        UploadImage(dst, buffer, std::span{&copy, 1});
    }

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    if (mip >= dst->info.resources.levels) return;
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == (src->info.size.width >> src_dim));
    ASSERT(mip_block_h == (src->info.size.height >> src_dim));
    ASSERT(mip_block_p == (src->info.pitch >> src_dim));

    const bool volume_src = src->info.type == AmdGpu::ImageType::Color3D;
    const bool volume_dst = dst->info.type == AmdGpu::ImageType::Color3D;
    const u32 count = EldenWork::CopySlices(
        volume_src ? src->info.size.depth : src->info.resources.layers,
        volume_dst ? std::max(1u, dst->info.size.depth >> mip) : dst->info.resources.layers, slice);
    if (!count) return;
    const u32 src_layers = volume_src ? 1u : count;
    const u32 dst_layers = volume_dst ? 1u : count;
    const u32 width = src_dim == dst_dim ? std::min(src->info.size.width,
        std::max(1u, dst->info.size.width >> mip)) : src->info.size.width;
    const u32 height = src_dim == dst_dim ? std::min(src->info.size.height,
        std::max(1u, dst->info.size.height >> mip)) : src->info.size.height;

    const vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = src_layers,
        },
        .dstSubresource{
            .aspectMask = dst->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = volume_dst ? 0u : slice,
            .layerCount = dst_layers,
        },
        .dstOffset = {0, 0, volume_dst ? static_cast<int>(slice) : 0},
        .extent = {width, height, (volume_src || volume_dst) ? count : 1u},
    };

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      image_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, image_copy);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if (instance.IsMaintenance8Supported() ||
            src->info.props.is_depth == dst->info.props.is_depth) {
            CopyImage(src, dst);
        } else {
            // Perform depth from/to color copy using the intermediate copy buffer.
            static constexpr size_t COPY_BUFFER_SIZE = 128_MB;
            const auto copy_ref =
                staging_pool.Request(COPY_BUFFER_SIZE, VideoCore::MemoryType::DeviceLocal);
            CopyImageWithBuffer(src, dst, copy_ref.buffer, copy_ref.offset);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy");
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .dstOffset = {0, 0, 0},
        .extent = {dst->info.size.width, dst->info.size.height, 1},
    };

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const u32 src_layers = std::min(
        EldenWork::CopySlices(src_range.extent.layers, src->info.resources.layers, src_range.base.layer),
        EldenWork::CopySlices(dst_range.extent.layers, dst->info.resources.layers, dst_range.base.layer));
    if (!src_layers) return;
    const u32 dst_layers = src_layers;
    if (!needs_resolve) {
        const vk::ImageCopy region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {std::min(src->info.size.width, dst->info.size.width),
                       std::min(src->info.size.height, dst->info.size.height), 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                             vk::ImageLayout::eTransferDstOptimal, region);
        });
    } else {
        const vk::ImageResolve region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {std::min(src->info.size.width, dst->info.size.width),
                       std::min(src->info.size.height, dst->info.size.height), 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.resolveImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                                vk::ImageLayout::eTransferDstOptimal, region);
        });
    }

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.EndRendering(BbStats::RenderBreak::Transfer);

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    scheduler.Record([image = dst->GetImage(), color = clear_value.color,
                      vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color, vk_range);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    BeforeImageAccess();
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci);

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering(BbStats::RenderBreak::Transfer);
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        new_backing->state.pl_stage = dst_stage;
    }

    backing = new_backing;
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                               bool check_read_access, bool shader_write) {
    const AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };
    bool has_access = !barrier_tracker.Empty() && barrier_tracker.FindRange(range, Access::Write);
    auto& probe = probes[shader_write ? 1 : 0];
    if (exact_reads && check_read_access && size) {
        ++probe.tested;
        probe.prior_write += has_access;
    }
    if (check_read_access && !has_access) {
        has_access = exact_reads ? exact_buffers.Overlaps(range) : barrier_tracker.FindRange(range, Access::Read);
        if (exact_reads && size) probe.shader += has_access;
        if (!has_access && size && (exact_reads ? exact_inputs.Overlaps(range) : input_reads.Overlaps(range))) {
            if (exact_reads) ++probe.input;
            ++input_conflicts;
            if (Trail::Active(scheduler)) {
                Trail::input_tick.store(scheduler.CurrentTick(), std::memory_order_relaxed);
                Trail::input_size.store(size, std::memory_order_relaxed);
                Trail::input_hits.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
    }
    // A counterfactual lookup, not a count of barriers actually removed.
    if (exact_reads && check_read_access && !has_access && size) {
        const AddressRange page{range.resource, offset & ~u64{4095}, range.range_end | 4095};
        const bool adjacent = exact_buffers.Overlaps(page);
        probe.adjacent += adjacent;
        candidate_pages += adjacent;
    }
    return has_access;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access) {
    AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    // bbport: reads are tracked at 4 KiB granularity. Constant data comes from ring allocations
    // at a new offset every draw; rounded, they land in ranges already present and the
    // insert returns early instead of growing the tree until the next barrier flush.
    // Wider read ranges only add barriers, never drop one.
    if (!exact_reads && !(src_access & WRITE_MASK) && !BbToggle::Disabled(BbToggle::CoarseReadTracking)) {
        range.range_start &= ~u64{0xFFF};
        range.range_end |= 0xFFF;
    }
    const auto insert = [&](Access access) {
        if (BbToggle::Disabled(BbToggle::AccessMemo)) {
            barrier_tracker.InsertRange(range, access);
            return;
        }
        u64 hash = range.resource ^ range.range_start * 0x9E3779B97F4A7C15ull ^
                   range.range_end << 13 ^ u64(access) << 61;
        hash = (hash ^ hash >> 31) * 0xFF51AFD7ED558CCDull;
        auto& memo = access_memo[(hash ^ hash >> 29) % access_memo.size()];
        if (memo.epoch == access_epoch && memo.resource == range.resource &&
            memo.start == range.range_start && memo.end == range.range_end &&
            memo.access == u32(access)) {
            return;
        }
        barrier_tracker.InsertRange(range, access);
        memo = {range.resource, range.range_start, range.range_end, access_epoch, u32(access)};
    };
    if (src_access & WRITE_MASK) {
        insert(Access::Write);
    }
    if (src_access & READ_MASK) {
        if (exact_reads) exact_buffers.Add(range);
        else insert(Access::Read);
    }

    memory_barrier.srcStageMask |= src_stage;
    memory_barrier.srcAccessMask |= src_access & WRITE_MASK;
}

// Only the one validated output is writable. A previous writer or any
// overlapping non-input read needs the normal dependency. Keep ALL tracking
// alive: this execution barrier orders only input fetch before this write,
// and must not count as synchronizing unrelated ranges or later writers.
bool Runtime::OrderInputBeforeWrite(const VideoCore::Buffer* buffer, u64 offset, u64 size, bool copy) {
    BeforeImageAccess();
    ++input_checks;
    if (!narrow_war || !exact_reads || !buffer || !size || offset + size < offset ||
        !input_stages || !image_barriers.empty() || memory_barrier.srcAccessMask ||
        !barrier_tracker.Empty()) return false;
    const AddressRange out{reinterpret_cast<u64>(buffer), offset, offset+size-1};
    if (!exact_inputs.Overlaps(out) || exact_buffers.Overlaps(out)) return false;
    ++input_scoped;
    ++pure_war_count;
    ++narrow_count;
    scheduler.EndRendering(BbStats::RenderBreak::Barrier);
    scheduler.RecordGuest([src = input_stages, copy](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 order{
            .srcStageMask = src,
            .dstStageMask = copy ? vk::PipelineStageFlagBits2::eCopy
                                 : vk::PipelineStageFlagBits2::eComputeShader,
        };
        const vk::DependencyInfo dep{.memoryBarrierCount = 1U, .pMemoryBarriers = &order};
        cmdbuf.pipelineBarrier2(dep);
    });
    return true;
}

// Called immediately after OrderInputBeforeWrite accepted a single output.
// At that point no write or image dependency is outstanding. Retire older
// reads with execution ordering only. Publish memory for the exact copied
// span to every possible buffer consumer, including later transfers.
void Runtime::PublishInputCopy(vk::Buffer src, vk::Buffer dst, vk::BufferCopy region) {
    ASSERT(exact_reads && barrier_tracker.Empty() && !memory_barrier.srcAccessMask &&
           image_barriers.empty() && !scheduler.IsRendering());
    scheduler.RecordGuest([src, dst, region, reads = memory_barrier.srcStageMask](vk::CommandBuffer cmd) {
        using S = vk::PipelineStageFlagBits2;
        using A = vk::AccessFlagBits2;
        cmd.copyBuffer(src, dst, 1, &region);
        constexpr auto writers = S::ePreRasterizationShaders | S::eFragmentShader |
                                 S::eComputeShader | S::eAllTransfer;
        const vk::MemoryBarrier2 prior_reads{
            .srcStageMask = reads, .dstStageMask = writers,
        };
        const vk::BufferMemoryBarrier2 output{
            .srcStageMask = S::eCopy, .srcAccessMask = A::eTransferWrite,
            .dstStageMask = writers | S::eVertexInput | S::eDrawIndirect,
            .dstAccessMask = A::eIndirectCommandRead | A::eIndexRead | A::eVertexAttributeRead |
                             A::eUniformRead | A::eShaderRead | A::eShaderWrite |
                             A::eTransferRead | A::eTransferWrite,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = dst, .offset = region.dstOffset, .size = region.size,
        };
        cmd.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1, .pMemoryBarriers = &prior_reads,
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &output,
        });
    });
    memory_barrier.srcStageMask = {};
    exact_buffers.Clear();
    exact_inputs.Clear();
    input_stages = {};
    ++access_epoch;
    retained_image_flushes = 0;
    ++scoped_copies;
}

void Runtime::FlushBarriers(bool buffer_dependency) {
    BeforeImageAccess();
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_SPLIT_IMAGE_BARRIERS");
        return !env || env[0] != '0';
    }();
    const bool flush_buffer_history = EldenWork::FlushBufferHistory(
        enabled && BbSettings::Get().elden_ring, buffer_dependency,
        !image_barriers.empty(), bool(memory_barrier.srcAccessMask), retained_image_flushes);
    vk::DependencyInfo dep_info{};

    if (flush_buffer_history && memory_barrier.srcStageMask) {
        using S = vk::PipelineStageFlagBits2;
        memory_barrier.dstStageMask = S::eAllCommands;
        static const bool scoped = Er210::Enabled("BB_ELDEN_BUFFER216");
        // This dependency is for buffers only. Include *all* consumers in the
        // buffer tracker's destination access mask, including future readers.
        // Image transitions and unknown writers retain the conservative path.
        if (scoped && EldenPair::Baseline216() && exact_reads && buffer_dependency && image_barriers.empty() &&
            memory_barrier.srcAccessMask == vk::AccessFlagBits2::eShaderWrite) {
            memory_barrier.dstStageMask = S::eDrawIndirect | S::eVertexInput |
                S::ePreRasterizationShaders | S::eFragmentShader | S::eComputeShader |
                S::eAllTransfer;
            ++shader_scoped;
        }
        if (exact_reads && buffer_dependency && !memory_barrier.srcAccessMask &&
            image_barriers.empty() && barrier_tracker.Empty()) {
            ++pure_war_count;
            // Execution only. Every buffer writer used here executes in a
            // shader or transfer. Indirect argument fetch is read-only.
            if (narrow_war) {
                memory_barrier.dstStageMask = S::ePreRasterizationShaders |
                    S::eFragmentShader | S::eComputeShader | S::eAllTransfer;
                ++narrow_count;
            }
        }
        if (BbSettings::Get().elden_ring) {
            using A = vk::AccessFlagBits2;
            memory_barrier.dstAccessMask = !memory_barrier.srcAccessMask
                ? vk::AccessFlags2{}
                : A::eIndirectCommandRead | A::eIndexRead | A::eVertexAttributeRead |
                  A::eUniformRead | A::eShaderRead | A::eShaderWrite |
                  A::eTransferRead | A::eTransferWrite;
        }
        dep_info.pMemoryBarriers = &memory_barrier;
        dep_info.memoryBarrierCount = 1U;
    }
    if (!image_barriers.empty()) {
        dep_info.pImageMemoryBarriers = image_barriers.data();
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
    }

    if (!dep_info.memoryBarrierCount && !dep_info.imageMemoryBarrierCount) {
        return;
    }

    scheduler.EndRendering(BbStats::RenderBreak::Barrier);
    scheduler.RecordGuest([memory = memory_barrier, has_memory = dep_info.memoryBarrierCount != 0,
                      images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                          image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
        const vk::DependencyInfo info = {
            .memoryBarrierCount = has_memory ? 1U : 0U,
            .pMemoryBarriers = has_memory ? &memory : nullptr,
            .imageMemoryBarrierCount = static_cast<u32>(images.size()),
            .pImageMemoryBarriers = images.data(),
        };
        cmdbuf.pipelineBarrier2(info);
    });

    image_barriers.clear();
    if (flush_buffer_history) {
        memory_barrier.srcStageMask = vk::PipelineStageFlagBits2::eNone;
        memory_barrier.srcAccessMask = vk::AccessFlagBits2::eNone;
        barrier_tracker.Clear();
        if (exact_reads) {
            exact_buffers.Clear();
            exact_inputs.Clear();
            input_stages = {};
        } else input_reads.Clear();
        ++access_epoch;
        retained_image_flushes = 0;
    } else {
        // Keep read ranges, stage scopes, and memo epoch alive for a later WAR.
        ++retained_image_flushes;
    }
}

} // namespace Vulkan
