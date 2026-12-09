// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_settings.h"
#include "bbport_toggles.h"
#include <cstdio>
#include <cstdlib>
#include <ranges>
#include <string>
#include "common/assert.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

using namespace Vulkan;

Common::IncrementalIdProvider<u64> Image::global_image_uid{};

static vk::ImageUsageFlags ImageUsageFlags(const Vulkan::Instance& instance,
                                           const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            // Always create images with storage flag to avoid needing re-creation in case of e.g
            // compute clears This sacrifices a bit of performance but is less work. ExtendedUsage
            // flag is also used.
            usage |= vk::ImageUsageFlagBits::eStorage;
        }
    } else {
        // Similarly to above, we specify storage usage. This is typically not supported by
        // compressed formats, but may be used for uncompressed views. In order to satisfy this,
        // we will also specify the extended usage bit.
        usage |= vk::ImageUsageFlagBits::eStorage;
    }

    return usage;
}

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
        UNREACHABLE();
    }
}

static vk::FormatFeatureFlags2 FormatFeatureFlags(const vk::ImageUsageFlags usage_flags) {
    vk::FormatFeatureFlags2 feature_flags{};
    if (usage_flags & vk::ImageUsageFlagBits::eTransferSrc) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eTransferDst) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eSampled) {
        feature_flags |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eColorAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    // Note: StorageImage is intentionally ignored for now since it is always set, and can mess up
    // compatibility checks.
    return feature_flags;
}

UniqueImage::~UniqueImage() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
        BbStats::image_bytes -= static_cast<s64>(size_bytes);
        --BbStats::image_count;
    }
}

void UniqueImage::Destroy() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
        BbStats::image_bytes -= static_cast<s64>(size_bytes);
        --BbStats::image_count;
        image = vk::Image{};
        allocation = {};
    }
}

void UniqueImage::Create(const vk::ImageCreateInfo& image_ci) {
    this->image_ci = image_ci;
    ASSERT(!image);
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
    VkImage unsafe_image{};
    VmaAllocationInfo alloc_info{};
    VkResult result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                     &allocation, &alloc_info);
    ASSERT_MSG(result == VK_SUCCESS, "Failed allocating image with error {}",
               vk::to_string(vk::Result{result}));
    image = vk::Image{unsafe_image};
    size_bytes = alloc_info.size;
    BbStats::image_bytes += static_cast<s64>(size_bytes);
    ++BbStats::image_count;
}

Image::Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, const ImageInfo& info_)
    : guest_begin{info_.guest_address}, guest_end{info_.guest_address + info_.guest_size},
      info{info_}, runtime{&runtime_}, slot_image_views{&slot_image_views_} {
    BbStats::Timer timer{BbStats::t_image_create};
    if (info.pixel_format == vk::Format::eUndefined) {
        return;
    }

    image_uid = global_image_uid.Next();
    mip_hashes.resize(info.resources.levels);
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }

    usage_flags = ImageUsageFlags(instance, info);
    format_features = FormatFeatureFlags(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    constexpr auto tiling = vk::ImageTiling::eOptimal;
    auto supported_format = instance.GetSupportedFormat(info.pixel_format, format_features);
    // g2-arm64 experiment (BB_NO_SRGB_IMAGES=1): 8-bit sRGB images are created with their UNORM
    // format (sRGB views stay possible: the image has a mutable format).
    static const bool no_srgb_images = std::getenv("BB_NO_SRGB_IMAGES") != nullptr;
    if (no_srgb_images) {
        if (supported_format == vk::Format::eR8G8B8A8Srgb) {
            supported_format = vk::Format::eR8G8B8A8Unorm;
        } else if (supported_format == vk::Format::eB8G8R8A8Srgb) {
            supported_format = vk::Format::eB8G8R8A8Unorm;
        }
    }
    vk::PhysicalDeviceImageFormatInfo2 format_info{
        .format = supported_format,
        .type = ConvertImageType(info.type),
        .tiling = tiling,
        .usage = usage_flags,
        .flags = flags,
    };
    auto image_format_properties =
        instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
    // bbport: storage usage is speculative (see ImageUsageFlags). Drivers that refuse it for a
    // format (AMD's Windows driver for BC6H) get the image without it: creating the unsupported
    // combination anyway loses the device a few frames later.
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported &&
        (usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        format_info.usage = usage_flags & ~vk::ImageUsageFlagBits::eStorage;
        image_format_properties = instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
        if (image_format_properties.result == vk::Result::eSuccess) {
            usage_flags = format_info.usage;
            format_features = FormatFeatureFlags(usage_flags);
        } else {
            format_info.usage = usage_flags;
        }
    }
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} is not supported (flags {}, usage {})",
                  vk::to_string(supported_format), vk::to_string(format_info.type),
                  vk::to_string(format_info.flags), vk::to_string(format_info.usage));
    }
    supported_samples = image_format_properties.result == vk::Result::eSuccess
                            ? image_format_properties.value.imageFormatProperties.sampleCounts
                            : vk::SampleCountFlagBits::e1;

    const vk::ImageCreateInfo image_ci = {
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = supported_format,
        .extent{
            .width = info.size.width,
            .height = info.size.height,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = LiverpoolToVK::NumSamples(info.num_samples, supported_samples),
        .tiling = tiling,
        .usage = usage_flags,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = UniqueImage{instance.GetDevice(), instance.GetAllocator()};
    backing->image.Create(image_ci);
    // bbport diagnosis: BB_IMAGE_LOG=1 names every image with its Vulkan handle (matched against
    // the GPU crash address report).
    static const bool image_log = [] {
        const char* env = std::getenv("BB_IMAGE_LOG");
        return env && env[0] == '1';
    }();
    if (image_log) {
        std::printf("Image 0x%llx: %ux%ux%u %s guest 0x%llx+0x%llx mips %u layers %u samples %u "
                    "tile %s usage %s host 0x%llx bytes\n",
                    static_cast<unsigned long long>(
                        reinterpret_cast<uintptr_t>(static_cast<VkImage>(GetImage()))),
                    info.size.width, info.size.height, info.size.depth,
                    vk::to_string(supported_format).c_str(),
                    static_cast<unsigned long long>(info.guest_address),
                    static_cast<unsigned long long>(info.guest_size), info.resources.levels,
                    info.resources.layers, info.num_samples,
                    std::string(AmdGpu::NameOf(info.tile_mode)).c_str(),
                    vk::to_string(usage_flags).c_str(),
                    static_cast<unsigned long long>(backing->image.size_bytes));
    }

    Vulkan::SetObjectName(instance.GetDevice(), GetImage(),
                          "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{}", info.size.width,
                          info.size.height, info.size.depth, AmdGpu::NameOf(info.tile_mode),
                          vk::to_string(info.pixel_format), info.guest_address, info.guest_size,
                          info.resources.layers, info.resources.levels, info.num_samples);
}

Image::~Image() = default;

ImageView& Image::FindView(const ImageViewInfo& view_info, bool ensure_guest_samples) {
    if (ensure_guest_samples && backing->num_samples > 1 != info.num_samples > 1) {
        runtime->SetBackingSamples(this, info.num_samples);
    }
    const auto& view_infos = backing->image_view_infos;
    if (backing->last_view < view_infos.size() && view_infos[backing->last_view] == view_info) {
        return (*slot_image_views)[backing->image_view_ids[backing->last_view]];
    }
    const auto it = std::ranges::find(view_infos, view_info);
    if (it != view_infos.end()) {
        backing->last_view = static_cast<u32>(std::distance(view_infos.begin(), it));
        const auto view_id = backing->image_view_ids[backing->last_view];
        return (*slot_image_views)[view_id];
    }
    const auto view_id = slot_image_views->insert(runtime->GetInstance(), view_info, *this);
    backing->image_view_infos.emplace_back(view_info);
    backing->image_view_ids.emplace_back(view_id);
    return (*slot_image_views)[view_id];
}

void Image::GetBarriers(Barriers& barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage,
                        std::optional<SubresourceRange> subres_range) {
    auto& last_state = backing->state;
    auto& subresource_states = backing->subresource_states;

    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != info.resources);
    const bool partially_transited = !subresource_states.empty();
    if (subres_range && (!subres_range->extent.levels || !subres_range->extent.layers)) {
        return;
    }

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(info.resources.levels, MipState{last_state, {}});
        }

        const u32 first_mip = needs_partial_transition ? subres_range->base.level : 0;
        const u32 mip_count =
            needs_partial_transition ? subres_range->extent.levels : info.resources.levels;
        const u32 first_layer = needs_partial_transition ? subres_range->base.layer : 0;
        const u32 layer_count =
            needs_partial_transition ? subres_range->extent.layers : info.resources.layers;
        const bool full_mip = first_layer == 0 && layer_count == info.resources.layers;
        ASSERT(first_mip + mip_count <= subresource_states.size());
        ASSERT(first_layer + layer_count <= info.resources.layers);

        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const State next_state{dst_stage, dst_mask, dst_layout};
        const auto needs_barrier = [&](const State& state) {
            return state.layout != dst_layout || state.access_mask != dst_mask ||
                   bool(state.access_mask & write_flags);
        };

        const bool merge_layers = BbSettings::Get().spider_man;
        const size_t first_barrier = barriers.size();
        u32 combined = 0;
        for (u32 mip = first_mip; mip < first_mip + mip_count; ++mip) {
            const size_t mip_begin = barriers.size();
            auto& mip_state = subresource_states[mip];
            const auto emit = [&](const State& previous, u32 base, u32 count) {
                if (merge_layers) {
                    combined += count - 1;
                }
                const u32 step = merge_layers ? count : 1;
                for (u32 layer = base; layer < base + count; layer += step) {
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = previous.pl_stage,
                        .srcAccessMask = previous.access_mask,
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = previous.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = GetImage(),
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = step,
                        },
                    });
                }
            };

            if (mip_state.layers.empty()) {
                if (!needs_barrier(mip_state.uniform)) {
                    continue;
                }
                emit(mip_state.uniform, first_layer, layer_count);
                if (full_mip) {
                    mip_state.uniform = next_state;
                } else {
                    mip_state.layers.assign(info.resources.layers, mip_state.uniform);
                    std::fill_n(mip_state.layers.begin() + first_layer, layer_count, next_state);
                }
            } else {
                const u32 end = first_layer + layer_count;
                for (u32 layer = first_layer; layer < end;) {
                    const State previous = mip_state.layers[layer];
                    if (!needs_barrier(previous)) {
                        ++layer;
                        continue;
                    }
                    const u32 base = layer++;
                    while (layer < end && mip_state.layers[layer] == previous) {
                        ++layer;
                    }
                    emit(previous, base, layer - base);
                    std::fill_n(mip_state.layers.begin() + base, layer - base, next_state);
                }
                if (full_mip &&
                    std::ranges::all_of(mip_state.layers, [&](const State& state) {
                        return state == next_state;
                    })) {
                    mip_state.uniform = next_state;
                    mip_state.layers.clear();
                }
            }

            if (merge_layers && mip_begin > first_barrier && barriers.size() == mip_begin + 1) {
                auto& previous = barriers[mip_begin - 1];
                const auto& current = barriers.back();
                auto& range = previous.subresourceRange;
                const auto& next = current.subresourceRange;
                if (range.baseMipLevel + range.levelCount == next.baseMipLevel &&
                    range.baseArrayLayer == next.baseArrayLayer &&
                    range.layerCount == next.layerCount && previous.oldLayout == current.oldLayout &&
                    previous.srcStageMask == current.srcStageMask &&
                    previous.srcAccessMask == current.srcAccessMask) {
                    ++range.levelCount;
                    barriers.pop_back();
                    ++combined;
                }
            }
        }

        if (combined != 0) {
            BbStats::image_barriers_merged.fetch_add(combined, std::memory_order_relaxed);
        }
        if (!needs_partial_transition) {
            subresource_states.clear();
        }
    } else { // Full resource transition
        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const bool is_write = static_cast<bool>(last_state.access_mask & write_flags);
        if (last_state.layout == dst_layout && last_state.access_mask == dst_mask && !is_write) {
            return;
        }

        barriers.emplace_back(vk::ImageMemoryBarrier2{
            .srcStageMask = last_state.pl_stage,
            .srcAccessMask = last_state.access_mask,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = last_state.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }

    last_state.layout = dst_layout;
    last_state.access_mask = dst_mask;
    last_state.pl_stage = dst_stage;
}

} // namespace VideoCore
