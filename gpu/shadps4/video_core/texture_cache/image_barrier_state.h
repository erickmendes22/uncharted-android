// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <optional>
#include <ranges>
#include <vector>

#include "common/assert.h"
#include "video_core/texture_cache/image_info.h"

namespace VideoCore::ImageBarrierState {

constexpr bool ReadOnlyDepthLayout(vk::ImageLayout layout) {
    return layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
           layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal;
}

// NONE preserves the previously stored image only if this entire attachment
// use performs no writes, including its load/store operations. Mixed stencil
// writes, clears and redirected/proxy targets retain the original STORE path.
constexpr bool UseStoreNone(bool elden, bool native, bool depth_valid, bool depth_write,
                            bool stencil_write, bool depth_clear, bool stencil_clear,
                            vk::ImageLayout layout) {
    return elden && native && depth_valid && !depth_write && !stencil_write &&
           !depth_clear && !stencil_clear && ReadOnlyDepthLayout(layout);
}

// BindTextures calls this before the attachment transition. Its existing
// AllCommands destination stage covers both readers, including when the first
// RAW is still pending until Draw's FlushBarriers. Do not merge CPU states later
// or rely on a chain between barriers in one VkDependencyInfo.
constexpr vk::AccessFlags2 SampledDepthAccess(bool read_only_target) {
    return vk::AccessFlagBits2::eShaderRead |
           (read_only_target ? vk::AccessFlagBits2::eDepthStencilAttachmentRead
                             : vk::AccessFlagBits2::eNone);
}

// A rebind/upload between the sampled and attachment phases may replace the
// backing or its state. In that case keep STORE and the original write barrier.
template <class State>
bool SampledDepthScopeReady(bool sampled, vk::ImageLayout layout, const State& state,
                            SubresourceExtent resources, bool partially_transited) {
    // The original partial-to-full collapse adopts the final caller's stages.
    // Keep its original masks for arrays/mips, where an earlier shader reader
    // may otherwise disappear from that aggregate source stage.
    return !sampled || (!partially_transited && resources == SubresourceExtent{} &&
                       state.layout == layout && state.access_mask == SampledDepthAccess(true) &&
                       bool(state.pl_stage & vk::PipelineStageFlagBits2::eAllCommands));
}

// Production image transition machine, independent of Vulkan object ownership.
// The caller supplies Image::State, its real subresource state vector and its
// actual VkImageMemoryBarrier2 container. All original write/layout/range
// decisions remain below; no destination scope is rewritten here.
template <class State, class Barriers>
u32 Transition(State& last_state, std::vector<State>& subresource_states, Barriers& barriers,
               vk::Image image, vk::ImageAspectFlags aspect_mask, SubresourceExtent resources,
               vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
               vk::PipelineStageFlags2 dst_stage, std::optional<SubresourceRange> subres_range,
               bool merge_layers) {
    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != resources);
    const bool partially_transited = !subresource_states.empty();
    u32 combined = 0;
    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(resources.levels * resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }
        const auto mips = needs_partial_transition
            ? std::ranges::views::iota(subres_range->base.level,
                                      subres_range->base.level + subres_range->extent.levels)
            : std::views::iota(0u, resources.levels);
        const auto layers = needs_partial_transition
            ? std::views::iota(subres_range->base.layer,
                               subres_range->base.layer + subres_range->extent.layers)
            : std::views::iota(0u, resources.layers);
        const size_t first_barrier = barriers.size();
        for (u32 mip : mips) {
            for (u32 layer : layers) {
                const auto subres_idx = mip * resources.layers + layer;
                ASSERT(subres_idx < subresource_states.size());
                auto& state = subresource_states[subres_idx];
                constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                             vk::AccessFlagBits2::eShaderWrite |
                                             vk::AccessFlagBits2::eMemoryWrite;
                const bool is_write = static_cast<bool>(state.access_mask & write_flags);
                if (state.layout != dst_layout || state.access_mask != dst_mask || is_write) {
                    if (merge_layers && barriers.size() > first_barrier) {
                        auto& prev = barriers.back();
                        auto& range = prev.subresourceRange;
                        if (range.baseMipLevel == mip &&
                            range.baseArrayLayer + range.layerCount == layer &&
                            prev.oldLayout == state.layout && prev.srcStageMask == state.pl_stage &&
                            prev.srcAccessMask == state.access_mask) {
                            ++range.layerCount;
                            ++combined;
                            state = {dst_stage, dst_mask, dst_layout};
                            continue;
                        }
                    }
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = state.pl_stage,
                        .srcAccessMask = state.access_mask,
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = state.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = image,
                        .subresourceRange{.aspectMask = aspect_mask, .baseMipLevel = mip,
                                          .levelCount = 1, .baseArrayLayer = layer, .layerCount = 1},
                    });
                    state = {dst_stage, dst_mask, dst_layout};
                }
            }
        }
        if (!needs_partial_transition) subresource_states.clear();
    } else {
        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const bool is_write = static_cast<bool>(last_state.access_mask & write_flags);
        if (last_state.layout == dst_layout && last_state.access_mask == dst_mask && !is_write) {
            return 0;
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
            .image = image,
            .subresourceRange{.aspectMask = aspect_mask, .baseMipLevel = 0,
                              .levelCount = VK_REMAINING_MIP_LEVELS, .baseArrayLayer = 0,
                              .layerCount = VK_REMAINING_ARRAY_LAYERS},
        });
    }
    last_state = {dst_stage, dst_mask, dst_layout};
    return combined;
}

} // namespace VideoCore::ImageBarrierState
