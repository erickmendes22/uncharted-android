// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Production image state machine, real VkImageMemoryBarrier2 and RenderState.
// No device, driver, GPU timings or synthetic rendering/pixel costs.
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_barrier_state.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <string_view>

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
// Logging is an inert platform boundary in this state-only test. Failed asserts
// still abort, including the production subresource bounds assertion.
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {}
}

using namespace VideoCore;
using Layout = vk::ImageLayout;
using Access = vk::AccessFlagBits2;
using Stage = vk::PipelineStageFlagBits2;
constexpr auto DepthReads = Access::eShaderRead | Access::eDepthStencilAttachmentRead;
constexpr auto DepthStages = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests;

struct Request {
    Layout layout;
    vk::AccessFlags2 access;
    vk::PipelineStageFlags2 stage;
    std::optional<SubresourceRange> range;
};

struct Machine {
    Image::State last_state{};
    std::vector<Image::State> subresource_states;
    Image::Barriers barriers;
    SubresourceExtent resources{3, 4};
    vk::ImageAspectFlags aspect_mask = vk::ImageAspectFlagBits::eDepth;
    vk::Image image{reinterpret_cast<VkImage>(std::uintptr_t{0x1234})};
    bool merge_layers = false;
    u64 merged = 0;

    SHAD_NO_INLINE void New(Request request) {
        merged += ImageBarrierState::Transition(last_state, subresource_states, barriers,
            image, aspect_mask, resources, request.layout, request.access, request.stage,
            request.range, merge_layers);
    }
    // Independent original Image::GetBarriers implementation, prior to extraction.
    // Only object ownership and the diagnostic counter's destination are replaced.
    SHAD_NO_INLINE void Old(Request request) {
        const auto dst_layout = request.layout;
        const auto dst_mask = request.access;
        const auto dst_stage = request.stage;
        const auto subres_range = request.range;
    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != resources);
    const bool partially_transited = !subresource_states.empty();

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(resources.levels * resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }

        // In case of partial transition, we need to change the specified subresources only.
        // Otherwise all subresources need to be set to the same state so we can use a full
        // resource transition for the next time.
        const auto mips =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.level,
                                           subres_range->base.level + subres_range->extent.levels)
                : std::views::iota(0u, resources.levels);
        const auto layers =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.layer,
                                           subres_range->base.layer + subres_range->extent.layers)
                : std::views::iota(0u, resources.layers);

        const size_t first_barrier = barriers.size();
        u32 combined = 0;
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
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = 1,
                        },
                    });
                    state.layout = dst_layout;
                    state.access_mask = dst_mask;
                    state.pl_stage = dst_stage;
                }
            }
        }

        if (combined != 0) {
            merged += combined;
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
            .image = image,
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

};

bool SameState(const Image::State& a, const Image::State& b) {
    return a.layout == b.layout && a.access_mask == b.access_mask && a.pl_stage == b.pl_stage;
}
void Same(const Machine& a, const Machine& b) {
    assert(SameState(a.last_state, b.last_state));
    assert(a.subresource_states.size() == b.subresource_states.size());
    for (size_t i = 0; i < a.subresource_states.size(); ++i) {
        assert(SameState(a.subresource_states[i], b.subresource_states[i]));
    }
    assert(a.barriers.size() == b.barriers.size());
    for (size_t i = 0; i < a.barriers.size(); ++i) assert(a.barriers[i] == b.barriers[i]);
    assert(a.merged == b.merged);
}

u64 Differential() {
    std::mt19937 random{0x4526};
    const std::array requests{
        Request{Layout::eTransferDstOptimal, Access::eTransferWrite, Stage::eCopy, {}},
        Request{Layout::eTransferSrcOptimal, Access::eTransferRead, Stage::eCopy, {}},
        Request{Layout::eGeneral, Access::eShaderRead | Access::eShaderWrite, Stage::eComputeShader, {}},
        Request{Layout::eGeneral, Access::eMemoryWrite, Stage::eAllCommands, {}},
        Request{Layout::eDepthReadOnlyOptimal, Access::eShaderRead, Stage::eComputeShader, {}},
        Request{Layout::eDepthReadOnlyOptimal, Access::eDepthStencilAttachmentRead, DepthStages, {}},
        Request{Layout::eDepthStencilReadOnlyOptimal, DepthReads, Stage::eAllGraphics, {}},
        Request{Layout::eDepthStencilReadOnlyOptimal,
                DepthReads | Access::eDepthStencilAttachmentWrite, Stage::eAllGraphics, {}},
        Request{Layout::eDepthReadOnlyStencilAttachmentOptimal,
                DepthReads | Access::eDepthStencilAttachmentWrite, Stage::eAllGraphics, {}},
        Request{Layout::eDepthStencilAttachmentOptimal,
                Access::eDepthStencilAttachmentRead | Access::eDepthStencilAttachmentWrite,
                DepthStages, {}},
        Request{Layout::eColorAttachmentOptimal,
                Access::eColorAttachmentRead | Access::eColorAttachmentWrite,
                Stage::eColorAttachmentOutput, {}},
        Request{Layout::eShaderReadOnlyOptimal, Access::eShaderRead, Stage::eFragmentShader, {}},
    };
    u64 count = 0;
    for (bool sampled_target : {false, true}) {
        for (bool merge : {false, true}) {
            for (auto aspect : {vk::ImageAspectFlagBits::eColor, vk::ImageAspectFlagBits::eDepth,
                                vk::ImageAspectFlagBits::eStencil}) {
                for (u32 sequence = 0; sequence < 12; ++sequence) {
                    Machine old, next;
                    old.resources = next.resources = {1 + u32(random()) % 4, 1 + u32(random()) % 6};
                    old.aspect_mask = next.aspect_mask = aspect;
                    if (aspect == vk::ImageAspectFlagBits::eDepth && sequence % 2) {
                        old.aspect_mask |= vk::ImageAspectFlagBits::eStencil;
                        next.aspect_mask = old.aspect_mask;
                    }
                    old.merge_layers = next.merge_layers = merge;
                    for (u32 operation = 0; operation < 256; ++operation) {
                        auto r = requests[u32(random()) % requests.size()];
                        if (u32(random()) % 4) {
                            SubresourceRange range{};
                            range.base = {u32(random()) % old.resources.levels,
                                          u32(random()) % old.resources.layers};
                            range.extent = {1 + u32(random()) % (old.resources.levels - range.base.level),
                                            1 + u32(random()) % (old.resources.layers - range.base.layer)};
                            r.range = range;
                        }
                        auto expected = r;
                        // Exercise the original and the new sampled input masks, with
                        // the actual machine unchanged for every layout/range/write path.
                        if (sampled_target && aspect == vk::ImageAspectFlagBits::eDepth &&
                            (r.layout == Layout::eDepthReadOnlyOptimal ||
                             r.layout == Layout::eDepthStencilReadOnlyOptimal) &&
                            r.access == Access::eShaderRead) {
                            expected.access = DepthReads;
                            r.access = ImageBarrierState::SampledDepthAccess(true);
                        }
                        old.Old(expected);
                        next.New(r);
                        Same(old, next);
                        ++count;
                        // Both pending and emitted barriers; bounded storage between batches.
                        if (u32(random()) % 3 == 0) {
                            old.barriers.clear();
                            next.barriers.clear();
                        }
                    }
                }
            }
        }
    }
    return count;
}

void PolicyAndRenderState() {
    assert(ImageBarrierState::SampledDepthAccess(false) == Access::eShaderRead);
    assert(ImageBarrierState::SampledDepthAccess(true) == DepthReads);
    Image::State scope{Stage::eAllCommands, DepthReads, Layout::eDepthReadOnlyOptimal};
    assert(ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {}, false));
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {2, 1}, false));
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {1, 2}, false));
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {}, true));
    scope.access_mask = Access::eShaderRead;
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {}, false));
    scope.access_mask = DepthReads; scope.pl_stage = Stage::eAllGraphics;
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {}, false));
    scope.pl_stage = Stage::eAllCommands; scope.layout = Layout::eTransferDstOptimal;
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal, scope, {}, false));
    assert(ImageBarrierState::SampledDepthScopeReady(false, Layout::eDepthReadOnlyOptimal, scope, {3, 4}, true));
    for (u32 flags = 0; flags < 128; ++flags) {
        const bool elden = flags & 1, native = flags & 2, depth = flags & 4;
        const bool depth_write = flags & 8, stencil_write = flags & 16;
        const bool depth_clear = flags & 32, stencil_clear = flags & 64;
        for (auto layout : {Layout::eDepthReadOnlyOptimal, Layout::eDepthStencilReadOnlyOptimal,
                            Layout::eDepthReadOnlyStencilAttachmentOptimal,
                            Layout::eDepthAttachmentOptimal, Layout::eGeneral}) {
            const bool expected = flags == 7 && (layout == Layout::eDepthReadOnlyOptimal ||
                                                layout == Layout::eDepthStencilReadOnlyOptimal);
            assert(ImageBarrierState::UseStoreNone(elden, native, depth, depth_write,
                stencil_write, depth_clear, stencil_clear, layout) == expected);
        }
    }
    Vulkan::RenderState stored{};
    stored.width = 640; stored.height = 360; stored.num_layers = 1;
    stored.num_color_attachments = 3;
    stored.depth_stencil_attachment.image_view =
        vk::ImageView{reinterpret_cast<VkImageView>(std::uintptr_t{0x4567})};
    stored.depth_stencil_attachment.image_layout = Layout::eDepthStencilReadOnlyOptimal;
    stored.depth_stencil_attachment.has_depth = true;
    stored.depth_stencil_attachment.has_stencil = true;
    auto cleared = stored;
    cleared.depth_stencil_attachment.depth_clear = true;
    cleared.depth_stencil_attachment.stencil_clear = true;
    cleared.depth_stencil_attachment.clear_value = {0x3f800000, 42, 0, 0};
    cleared.color_attachments[1].is_clear = 1;
    cleared.color_attachments[1].clear_value = {1, 2, 3, 4};
    auto continued = cleared;
    assert(Vulkan::ContinueClearedRenderState(continued, stored));
    assert(continued == stored);
    assert(!Vulkan::ContinueClearedRenderState(continued, stored));
    auto none = stored;
    none.depth_store_op = none.stencil_store_op = vk::AttachmentStoreOp::eNone;
    assert(none != stored);
    continued = cleared;
    assert(!Vulkan::ContinueClearedRenderState(continued, none));
    assert(continued == cleared); // cannot lose writes from a cleared STORE pass
    continued = none;
    assert(!Vulkan::ContinueClearedRenderState(continued, cleared));
    assert(continued == none);
    auto changed = none;
    changed.depth_stencil_attachment.image_layout = Layout::eDepthReadOnlyStencilAttachmentOptimal;
    changed.stencil_store_op = vk::AttachmentStoreOp::eStore;
    assert(!Vulkan::ContinueClearedRenderState(continued, changed));
    changed = none; changed.depth_stencil_attachment.image_view = vk::ImageView{};
    assert(!Vulkan::ContinueClearedRenderState(continued, changed));
    changed = none; changed.num_layers = 2;
    assert(!Vulkan::ContinueClearedRenderState(continued, changed));
}

void PendingAndHazards() {
    for (auto layout : {Layout::eDepthReadOnlyOptimal, Layout::eDepthStencilReadOnlyOptimal}) {
        Machine machine;
        machine.resources = {1, 1};
        if (layout == Layout::eDepthStencilReadOnlyOptimal)
            machine.aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        machine.last_state = {Stage::eCopy, Access::eTransferWrite, Layout::eTransferDstOptimal};
        machine.New({layout, ImageBarrierState::SampledDepthAccess(true), Stage::eAllCommands, {}});
        assert(machine.barriers.size() == 1);
        const auto pending = machine.barriers.front();
        assert(pending.srcAccessMask == Access::eTransferWrite);
        assert(pending.dstAccessMask == DepthReads && pending.dstStageMask == Stage::eAllCommands);
        machine.New({layout, DepthReads, DepthStages | Stage::eAllGraphics, {}});
        assert(machine.barriers.size() == 1 && machine.barriers.front() == pending);
        // The first pending RAW already covers both readers, even before flush.
        machine.barriers.clear();
        machine.New({layout, ImageBarrierState::SampledDepthAccess(true), Stage::eAllCommands, {}});
        assert(machine.barriers.empty());
        machine.New({Layout::eGeneral, Access::eShaderRead | Access::eShaderWrite,
                     Stage::eComputeShader, {}});
        assert(machine.barriers.size() == 1);
        assert(machine.barriers.front().srcAccessMask == DepthReads);
        assert(machine.barriers.front().srcStageMask == Stage::eAllCommands); // WAR
        machine.barriers.clear();
        machine.New({Layout::eGeneral, Access::eShaderRead | Access::eShaderWrite,
                     Stage::eComputeShader, {}});
        assert(machine.barriers.size() == 1); // repeated shader WAW retained
        machine.barriers.clear();
        machine.New({layout, DepthReads | Access::eDepthStencilAttachmentWrite, DepthStages, {}});
        assert(machine.barriers.size() == 1); // STORE/clear write access is never normalized
        assert(machine.last_state.access_mask & Access::eDepthStencilAttachmentWrite);
        machine.barriers.clear();
        machine.New({layout, ImageBarrierState::SampledDepthAccess(true), Stage::eAllCommands, {}});
        assert(machine.barriers.size() == 1); // RAW after STORE retained
        assert(machine.barriers.front().srcAccessMask & Access::eDepthStencilAttachmentWrite);
    }
    Machine partial;
    partial.resources = {3, 4};
    partial.last_state = {Stage::eCopy, Access::eTransferWrite, Layout::eTransferDstOptimal};
    const SubresourceRange a{{1, 2}, {1, 1}}, b{{2, 2}, {1, 1}};
    partial.New({Layout::eDepthReadOnlyOptimal, ImageBarrierState::SampledDepthAccess(false),
                 Stage::eAllCommands, a});
    assert(partial.barriers.size() == 1 && partial.subresource_states.size() == 12);
    assert(partial.barriers[0].subresourceRange.baseMipLevel == 1);
    assert(partial.barriers[0].subresourceRange.baseArrayLayer == 2);
    assert(!ImageBarrierState::SampledDepthScopeReady(true, Layout::eDepthReadOnlyOptimal,
        partial.last_state, partial.resources, !partial.subresource_states.empty()));
    partial.New({Layout::eDepthReadOnlyOptimal, DepthReads | Access::eDepthStencilAttachmentWrite,
                 DepthStages | Stage::eAllGraphics, a});
    assert(partial.barriers.size() == 2); // array/mip fallback retains STORE and its barrier
    partial.New({Layout::eDepthReadOnlyOptimal, DepthReads | Access::eDepthStencilAttachmentWrite,
                 DepthStages | Stage::eAllGraphics, b});
    assert(partial.barriers.size() == 3); // another mip still needs its RAW
    assert(partial.subresource_states[0].layout == Layout::eTransferDstOptimal);
    assert(partial.barriers[2].subresourceRange.baseMipLevel == 2);
    const auto before = partial.barriers.size();
    partial.New({Layout::eDepthStencilReadOnlyOptimal, Access::eShaderRead, Stage::eFragmentShader, a});
    assert(partial.barriers.size() == before + 1); // real layout transition is not elided

    // Binding changes between draws. Draw flushes all pending transitions before
    // issuing the previous draw, so its narrow destination is already emitted.
    // OFF -> ON must still emit a barrier, rather than silently retagging it.
    Machine switched;
    switched.resources = {1, 1};
    switched.last_state = {Stage::eCopy, Access::eTransferWrite, Layout::eTransferDstOptimal};
    const Request depth_read{Layout::eDepthReadOnlyOptimal,
                             Access::eDepthStencilAttachmentRead, DepthStages, {}};
    const Request shader_read{Layout::eDepthReadOnlyOptimal,
                              ImageBarrierState::SampledDepthAccess(true), Stage::eAllCommands, {}};
    switched.New(depth_read);
    assert(switched.barriers.size() == 1);
    assert(switched.last_state.access_mask == Access::eDepthStencilAttachmentRead);
    switched.barriers.clear(); // Runtime::FlushBarriers before the prior draw
    switched.New(shader_read);
    assert(switched.barriers.size() == 1);
    assert(switched.barriers.back().srcAccessMask == Access::eDepthStencilAttachmentRead);
    assert(switched.barriers.back().dstAccessMask == DepthReads);
    assert(switched.barriers.back().dstStageMask == Stage::eAllCommands);
    const auto first = switched.barriers.front();
    switched.New({Layout::eDepthReadOnlyOptimal, DepthReads, DepthStages | Stage::eAllGraphics, {}});
    assert(switched.barriers.size() == 1 && switched.barriers.front() == first);
    switched.barriers.clear(); // same first RAW covers sampled + attachment reads
    switched.New(depth_read); // ON -> OFF retains the exact original narrow transition
    assert(switched.barriers.size() == 1);
    assert(switched.last_state.access_mask == Access::eDepthStencilAttachmentRead);
    assert(switched.last_state.pl_stage == DepthStages);
    switched.barriers.clear();
    switched.New(depth_read);
    assert(switched.barriers.empty());

}

struct Counts {
    u64 barriers = 0, breaks = 0, passes = 0, eligible = 0, checksum = 0;
};

// Isolated submission fragment, not full Runtime or a GPU replay. Each draw's
// sampled-depth and attachment transitions share the same pending barrier batch,
// as in Rasterizer::Draw; a nonempty batch ends any open pass before BeginRendering.
// Eligibility/run length are explicit hypothetical inputs, not captured facts.
Counts Fragment(bool optimized, u32 draws, u32 eligible_percent, u32 run_length, u32 frames) {
    Counts out;
    for (u32 frame = 0; frame < frames; ++frame) {
        Machine machine;
        machine.resources = {1, 1};
        machine.last_state = {DepthStages,
                              Access::eDepthStencilAttachmentRead | Access::eDepthStencilAttachmentWrite,
                              Layout::eDepthAttachmentOptimal};
        Machine unrelated_texture;
        unrelated_texture.aspect_mask = vk::ImageAspectFlagBits::eColor;
        unrelated_texture.resources = {1, 1};
        unrelated_texture.image = vk::Image{reinterpret_cast<VkImage>(std::uintptr_t{0x5678})};
        unrelated_texture.last_state = {Stage::eAllCommands, Access::eShaderRead,
                                       Layout::eShaderReadOnlyOptimal};
        Vulkan::RenderState state{};
        state.width = 640; state.height = 360; state.num_layers = 1;
        state.depth_stencil_attachment.has_depth = true;
        state.depth_stencil_attachment.image_layout = Layout::eDepthReadOnlyOptimal;
        bool rendering = false;
        Vulkan::RenderState current{};
        for (u32 draw = 0; draw < draws; ++draw) {
            const bool eligible = ((draw / run_length) % 100) < eligible_percent;
            const auto layout = eligible ? Layout::eDepthReadOnlyOptimal
                                         : Layout::eDepthAttachmentOptimal;
            out.eligible += eligible;
            // Ineligible draws write depth and sample a DIFFERENT image. This
            // avoids inventing a depth-write/sampling feedback loop in a control.
            Machine& sampled = eligible ? machine : unrelated_texture;
            const Request sample{eligible ? Layout::eDepthReadOnlyOptimal : Layout::eShaderReadOnlyOptimal,
                                 ImageBarrierState::SampledDepthAccess(optimized && eligible),
                                 Stage::eAllCommands, {}};
            if (optimized) sampled.New(sample);
            else sampled.Old(sample);
            const bool none = optimized && ImageBarrierState::UseStoreNone(
                true, ImageBarrierState::SampledDepthScopeReady(eligible, layout, machine.last_state,
                                                               machine.resources, !machine.subresource_states.empty()),
                true, !eligible, false, false, false, layout);
            vk::AccessFlags2 access = Access::eDepthStencilAttachmentRead;
            if (eligible) access |= Access::eShaderRead;
            if (!none) access |= Access::eDepthStencilAttachmentWrite;
            const Request target{layout, access,
                                 eligible ? DepthStages | Stage::eAllGraphics : DepthStages, {}};
            if (optimized) machine.New(target);
            else machine.Old(target);
            assert(unrelated_texture.barriers.empty());
            out.barriers += machine.barriers.size();
            if (!machine.barriers.empty()) {
                out.breaks += rendering;
                rendering = false;
                machine.barriers.clear();
            }
            state.depth_store_op = state.stencil_store_op = none
                ? vk::AttachmentStoreOp::eNone : vk::AttachmentStoreOp::eStore;
            state.depth_stencil_attachment.image_layout = layout;
            if (!rendering || current != state) {
                out.breaks += rendering;
                rendering = true;
                current = state;
                ++out.passes;
            }
            out.checksum += u64(VkImageLayout(machine.last_state.layout));
        }
    }
    return out;
}

static void D16StoreReuse() {
    Vulkan::EldenDepth::Stores<vk::Image> stores;
    const auto a = vk::Image{reinterpret_cast<VkImage>(std::uintptr_t{0x1000})};
    const auto b = vk::Image{reinterpret_cast<VkImage>(std::uintptr_t{0x2000})};
    assert(!stores.Begin({}, true));
    assert(!stores.Begin(a, true));
    assert(!stores.Begin(b, true));
    assert(stores.Begin(a, true)); // same image across an intervening target
    assert(stores.Begin(a, false)); // resume with a read, no further STORE
    assert(!stores.Begin(a, false));
    for (std::uintptr_t i = 1; i <= 16; ++i)
        assert(!stores.Begin(vk::Image{reinterpret_cast<VkImage>(i)}, true));
    assert(stores.Begin(b, true));
    assert(stores.Begin(b, true));
    const auto dep = Vulkan::EldenDepth::StoreDependency();
    assert(dep.srcStageMask == DepthStages && dep.dstStageMask == DepthStages);
    assert(dep.srcAccessMask == Access::eDepthStencilAttachmentWrite);
    assert(dep.dstAccessMask == (Access::eDepthStencilAttachmentWrite |
                                 Access::eDepthStencilAttachmentRead));

    for (bool partial : {false, true}) {
        Machine m;
        m.resources = {1, partial ? 2u : 1u};
        m.merge_layers = true;
        Request req{Layout::eDepthAttachmentOptimal, dep.dstAccessMask, DepthStages,
                    SubresourceRange{.base = {0, 0}, .extent = {1, 1}}};
        Vulkan::EldenDepth::Stores<vk::Image> scopes;
        m.New(req);
        assert(!scopes.Begin(m.image, true));
        m.barriers.clear();
        // A buffer transfer ended rendering. The unchanged layout may
        // produce no transition. The new scope must still see the STORE.
        m.New(req);
        const bool ordered = scopes.Begin(m.image, true);
        assert(ordered || !m.barriers.empty());
    }
}

int main() {
    D16StoreReuse();
    PolicyAndRenderState();
    PendingAndHazards();
    const auto compared = Differential();
    std::printf("image barrier state: %llu differential transitions, pending RAW/WAR/WAW, "
                "mips/layers, STORE_NONE guards and render-state continuity passed\n",
                static_cast<unsigned long long>(compared));
    std::printf("Synthetic state decisions only; eligibility and run length are hypothetical.\n");
    for (u32 run : {1u, 8u}) {
        for (u32 eligible : {0u, 25u, 50u, 100u}) {
            const auto old = Fragment(false, 2048, eligible, run, 1);
            const auto next = Fragment(true, 2048, eligible, run, 1);
            assert(old.eligible == next.eligible && old.checksum == next.checksum);
            assert(next.barriers <= old.barriers && next.breaks <= old.breaks);
            if (!eligible) assert(next.barriers == old.barriers && next.breaks == old.breaks);
            std::printf("eligible=%llu/2048 run=%u: barriers %llu->%llu, "
                        "render-break decisions %llu->%llu, passes %llu->%llu\n",
                        static_cast<unsigned long long>(next.eligible), run,
                        static_cast<unsigned long long>(old.barriers),
                        static_cast<unsigned long long>(next.barriers),
                        static_cast<unsigned long long>(old.breaks),
                        static_cast<unsigned long long>(next.breaks),
                        static_cast<unsigned long long>(old.passes),
                        static_cast<unsigned long long>(next.passes));
        }
    }
}
