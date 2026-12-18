// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "elden_versioned_input.h"
#include "er239.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <source_location>
#include <span>
#include <utility>
#include <vector>
#include <mutex>
#include <thread>
#include <queue>

#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/elden_record_queue.h"
#include "video_core/renderer_vulkan/elden_pass_bounds.h"
#include "bbport_completion.h"
#include "elden_copy_batch.h"
#include "bbport_tsc.h"
#include "common/assert.h"
#include "common/interval_set.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/renderer_vulkan/elden_draw_work.h"
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/elden_descriptor_delta.h"
#include "video_core/renderer_vulkan/elden_packed_push.h"
#include "video_core/renderer_vulkan/vk_descriptor_recording.h"
#include "bbport_copy.h"
#include "video_core/renderer_vulkan/elden_candidate.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/renderer_vulkan/elden_depth_reuse.h"
#include "video_core/texture_cache/elden_coherence.h"

namespace tracy {
class VkCtxScope;
}

namespace Vulkan {

class Instance;

struct RenderAttachment {
    vk::ImageView image_view;
    vk::ImageLayout image_layout;
    std::array<u32, 4> clear_value;
    union {
        u32 is_clear;
        struct {
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
    };
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u16 num_color_attachments;
    // Part of render-state equality: a pass that cleared/wrote depth must not
    // be continued as a NONE-store pass merely because its clear was consumed.
    vk::AttachmentStoreOp depth_store_op = vk::AttachmentStoreOp::eStore;
    vk::AttachmentStoreOp stencil_store_op = vk::AttachmentStoreOp::eStore;
    EldenWork::ShadowArea shadow_area{};

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

// Shared with state tests; Scheduler additionally requires an open pass.
inline bool ContinueClearedRenderState(RenderState& current, const RenderState& next) {
    if (current == next || current.num_color_attachments != next.num_color_attachments ||
        next.depth_stencil_attachment.depth_clear || next.depth_stencil_attachment.stencil_clear) {
        return false;
    }
    RenderState continued = current;
    for (u32 i = 0; i < continued.num_color_attachments; ++i) {
        if (next.color_attachments[i].is_clear) return false;
        continued.color_attachments[i].is_clear = 0;
        continued.color_attachments[i].clear_value = next.color_attachments[i].clear_value;
    }
    continued.depth_stencil_attachment.depth_clear = false;
    continued.depth_stencil_attachment.stencil_clear = false;
    continued.depth_stencil_attachment.clear_value = next.depth_stencil_attachment.clear_value;
    if (continued != next) return false;
    current = next;
    return true;
}

struct SubmitInfo {
    std::array<vk::Semaphore, 4> wait_semas;
    std::array<u64, 4> wait_ticks;
    std::array<vk::Semaphore, 4> signal_semas;
    std::array<u64, 4> signal_ticks;
    vk::Fence fence;
    u32 num_wait_semas;
    u32 num_signal_semas;

    void AddWait(vk::Semaphore semaphore, u64 tick = 1) {
        ASSERT_MSG(num_wait_semas < wait_semas.size(), "Vulkan wait capacity exceeded");
        wait_semas[num_wait_semas] = semaphore;
        wait_ticks[num_wait_semas++] = tick;
    }

    void AddSignal(vk::Semaphore semaphore, u64 tick = 1) {
        ASSERT_MSG(num_signal_semas < signal_semas.size(), "Vulkan signal capacity exceeded");
        signal_semas[num_signal_semas] = semaphore;
        signal_ticks[num_signal_semas++] = tick;
    }

    void AddSignal(vk::Fence fence) {
        this->fence = fence;
    }
};

using Viewports = boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS>;
using Scissors = boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS>;
using ColorWriteMasks = std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS>;
struct StencilOps {
    vk::StencilOp fail_op{};
    vk::StencilOp pass_op{};
    vk::StencilOp depth_fail_op{};
    vk::CompareOp compare_op{};

    bool operator==(const StencilOps& other) const {
        return fail_op == other.fail_op && pass_op == other.pass_op &&
               depth_fail_op == other.depth_fail_op && compare_op == other.compare_op;
    }
};
struct DynamicState {
    struct {
        bool viewports : 1;
        bool scissors : 1;

        bool depth_test_enabled : 1;
        bool depth_write_enabled : 1;
        bool depth_compare_op : 1;

        bool depth_bounds_test_enabled : 1;
        bool depth_bounds : 1;

        bool depth_bias_enabled : 1;
        bool depth_bias : 1;

        bool stencil_test_enabled : 1;
        bool stencil_front_ops : 1;
        bool stencil_front_reference : 1;
        bool stencil_front_write_mask : 1;
        bool stencil_front_compare_mask : 1;
        bool stencil_back_ops : 1;
        bool stencil_back_reference : 1;
        bool stencil_back_write_mask : 1;
        bool stencil_back_compare_mask : 1;

        bool primitive_restart_enable : 1;
        bool rasterizer_discard_enable : 1;
        bool cull_mode : 1;
        bool front_face : 1;

        bool blend_constants : 1;
        bool color_write_masks : 1;
        bool line_width : 1;
        bool feedback_loop_enabled : 1;
    } dirty_state{};

    Viewports viewports{};
    Scissors scissors{};

    bool depth_test_enabled{};
    bool depth_write_enabled{};
    vk::CompareOp depth_compare_op{};

    bool depth_bounds_test_enabled{};
    float depth_bounds_min{};
    float depth_bounds_max{};

    bool depth_bias_enabled{};
    float depth_bias_constant{};
    float depth_bias_clamp{};
    float depth_bias_slope{};

    bool stencil_test_enabled{};
    StencilOps stencil_front_ops{};
    u32 stencil_front_reference{};
    u32 stencil_front_write_mask{};
    u32 stencil_front_compare_mask{};
    StencilOps stencil_back_ops{};
    u32 stencil_back_reference{};
    u32 stencil_back_write_mask{};
    u32 stencil_back_compare_mask{};

    bool primitive_restart_enable{};
    bool rasterizer_discard_enable{};
    vk::CullModeFlags cull_mode{};
    vk::FrontFace front_face{};

    std::array<float, 4> blend_constants{};
    ColorWriteMasks color_write_masks{};
    float line_width{};
    bool feedback_loop_enabled{};

    /// Commits the dynamic state to the provided command buffer (a null one only clears the
    /// flags that committing clears).
    void Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf);

    /// bbport: passes each dirty state change to `emit` as a small command closure holding only
    /// its own values (recording a copy of the whole state per draw was a hot spot), and clears
    /// the flags it emitted. Flags whose test is disabled stay dirty, as in Commit.
    template <typename Emit>
    void CommitWith(bool depth_bounds_supported, bool color_write_mask_supported,
                    bool feedback_loop_supported, Emit&& emit) {
        using Face = vk::StencilFaceFlagBits;
        if (dirty_state.viewports) {
            dirty_state.viewports = false;
            emit([v = viewports](vk::CommandBuffer c) { c.setViewportWithCount(v); });
        }
        if (dirty_state.scissors) {
            dirty_state.scissors = false;
            emit([v = scissors](vk::CommandBuffer c) { c.setScissorWithCount(v); });
        }
        if (dirty_state.depth_test_enabled) {
            dirty_state.depth_test_enabled = false;
            emit([v = depth_test_enabled](vk::CommandBuffer c) { c.setDepthTestEnable(v); });
        }
        if (dirty_state.depth_write_enabled) {
            // Must be set in a command buffer even if depth test is disabled.
            dirty_state.depth_write_enabled = false;
            emit([v = depth_write_enabled](vk::CommandBuffer c) { c.setDepthWriteEnable(v); });
        }
        if (depth_test_enabled && dirty_state.depth_compare_op) {
            dirty_state.depth_compare_op = false;
            emit([v = depth_compare_op](vk::CommandBuffer c) { c.setDepthCompareOp(v); });
        }
        if (dirty_state.depth_bounds_test_enabled) {
            dirty_state.depth_bounds_test_enabled = false;
            if (depth_bounds_supported) {
                emit([v = depth_bounds_test_enabled](vk::CommandBuffer c) {
                    c.setDepthBoundsTestEnable(v);
                });
            }
        }
        if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
            dirty_state.depth_bounds = false;
            if (depth_bounds_supported) {
                emit([lo = depth_bounds_min, hi = depth_bounds_max](vk::CommandBuffer c) {
                    c.setDepthBounds(lo, hi);
                });
            }
        }
        if (dirty_state.depth_bias_enabled) {
            dirty_state.depth_bias_enabled = false;
            emit([v = depth_bias_enabled](vk::CommandBuffer c) { c.setDepthBiasEnable(v); });
        }
        if (depth_bias_enabled && dirty_state.depth_bias) {
            dirty_state.depth_bias = false;
            emit([k = depth_bias_constant, clamp = depth_bias_clamp,
                  slope = depth_bias_slope](vk::CommandBuffer c) { c.setDepthBias(k, clamp, slope); });
        }
        if (dirty_state.stencil_test_enabled) {
            dirty_state.stencil_test_enabled = false;
            emit([v = stencil_test_enabled](vk::CommandBuffer c) { c.setStencilTestEnable(v); });
        }
        if (stencil_test_enabled) {
            const auto ops = [&](Face face, const StencilOps& o) {
                emit([face, o](vk::CommandBuffer c) {
                    c.setStencilOp(face, o.fail_op, o.pass_op, o.depth_fail_op, o.compare_op);
                });
            };
            if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
                stencil_front_ops == stencil_back_ops) {
                ops(Face::eFrontAndBack, stencil_front_ops);
            } else {
                if (dirty_state.stencil_front_ops) {
                    ops(Face::eFront, stencil_front_ops);
                }
                if (dirty_state.stencil_back_ops) {
                    ops(Face::eBack, stencil_back_ops);
                }
            }
            dirty_state.stencil_front_ops = dirty_state.stencil_back_ops = false;

            const auto reference = [&](Face face, u32 v) {
                emit([face, v](vk::CommandBuffer c) { c.setStencilReference(face, v); });
            };
            if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
                stencil_front_reference == stencil_back_reference) {
                reference(Face::eFrontAndBack, stencil_front_reference);
            } else {
                if (dirty_state.stencil_front_reference) {
                    reference(Face::eFront, stencil_front_reference);
                }
                if (dirty_state.stencil_back_reference) {
                    reference(Face::eBack, stencil_back_reference);
                }
            }
            dirty_state.stencil_front_reference = dirty_state.stencil_back_reference = false;

            const auto write_mask = [&](Face face, u32 v) {
                emit([face, v](vk::CommandBuffer c) { c.setStencilWriteMask(face, v); });
            };
            if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
                stencil_front_write_mask == stencil_back_write_mask) {
                write_mask(Face::eFrontAndBack, stencil_front_write_mask);
            } else {
                if (dirty_state.stencil_front_write_mask) {
                    write_mask(Face::eFront, stencil_front_write_mask);
                }
                if (dirty_state.stencil_back_write_mask) {
                    write_mask(Face::eBack, stencil_back_write_mask);
                }
            }
            dirty_state.stencil_front_write_mask = dirty_state.stencil_back_write_mask = false;

            const auto compare_mask = [&](Face face, u32 v) {
                emit([face, v](vk::CommandBuffer c) { c.setStencilCompareMask(face, v); });
            };
            if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
                stencil_front_compare_mask == stencil_back_compare_mask) {
                compare_mask(Face::eFrontAndBack, stencil_front_compare_mask);
            } else {
                if (dirty_state.stencil_front_compare_mask) {
                    compare_mask(Face::eFront, stencil_front_compare_mask);
                }
                if (dirty_state.stencil_back_compare_mask) {
                    compare_mask(Face::eBack, stencil_back_compare_mask);
                }
            }
            dirty_state.stencil_front_compare_mask = dirty_state.stencil_back_compare_mask = false;
        }
        if (dirty_state.primitive_restart_enable) {
            dirty_state.primitive_restart_enable = false;
            emit([v = primitive_restart_enable](vk::CommandBuffer c) {
                c.setPrimitiveRestartEnable(v);
            });
        }
        if (dirty_state.rasterizer_discard_enable) {
            dirty_state.rasterizer_discard_enable = false;
            emit([v = rasterizer_discard_enable](vk::CommandBuffer c) {
                c.setRasterizerDiscardEnable(v);
            });
        }
        if (dirty_state.cull_mode) {
            dirty_state.cull_mode = false;
            emit([v = cull_mode](vk::CommandBuffer c) { c.setCullMode(v); });
        }
        if (dirty_state.front_face) {
            dirty_state.front_face = false;
            emit([v = front_face](vk::CommandBuffer c) { c.setFrontFace(v); });
        }
        if (dirty_state.blend_constants) {
            dirty_state.blend_constants = false;
            emit([v = blend_constants](vk::CommandBuffer c) { c.setBlendConstants(v.data()); });
        }
        if (dirty_state.color_write_masks) {
            dirty_state.color_write_masks = false;
            if (color_write_mask_supported) {
                emit([v = color_write_masks](vk::CommandBuffer c) { c.setColorWriteMaskEXT(0, v); });
            }
        }
        if (dirty_state.line_width) {
            dirty_state.line_width = false;
            emit([v = line_width](vk::CommandBuffer c) { c.setLineWidth(v); });
        }
        if (dirty_state.feedback_loop_enabled && feedback_loop_supported) {
            dirty_state.feedback_loop_enabled = false;
            emit([v = feedback_loop_enabled](vk::CommandBuffer c) {
                c.setAttachmentFeedbackLoopEnableEXT(v ? vk::ImageAspectFlagBits::eColor
                                                       : vk::ImageAspectFlagBits::eNone);
            });
        }
    }

    /// bbport: true when Commit() would record anything. Flags that Commit() defers (their
    /// test is disabled) do not count.
    [[nodiscard]] bool AnyDirty() const noexcept {
        auto pending = dirty_state;
        if (!depth_test_enabled) {
            pending.depth_compare_op = false;
        }
        if (!depth_bounds_test_enabled) {
            pending.depth_bounds = false;
        }
        if (!depth_bias_enabled) {
            pending.depth_bias = false;
        }
        if (!stencil_test_enabled) {
            pending.stencil_front_ops = pending.stencil_back_ops = false;
            pending.stencil_front_reference = pending.stencil_back_reference = false;
            pending.stencil_front_write_mask = pending.stencil_back_write_mask = false;
            pending.stencil_front_compare_mask = pending.stencil_back_compare_mask = false;
        }
        static constexpr decltype(dirty_state) clean{};
        return std::memcmp(&pending, &clean, sizeof(pending)) != 0;
    }

    /// Invalidates all dynamic state to be flushed into the next command buffer.
    void Invalidate() {
        // bbport: named flags only; padding bits set by a memset made AnyDirty() always true.
        dirty_state.viewports = true;
        dirty_state.scissors = true;
        dirty_state.depth_test_enabled = true;
        dirty_state.depth_write_enabled = true;
        dirty_state.depth_compare_op = true;
        dirty_state.depth_bounds_test_enabled = true;
        dirty_state.depth_bounds = true;
        dirty_state.depth_bias_enabled = true;
        dirty_state.depth_bias = true;
        dirty_state.stencil_test_enabled = true;
        dirty_state.stencil_front_ops = true;
        dirty_state.stencil_front_reference = true;
        dirty_state.stencil_front_write_mask = true;
        dirty_state.stencil_front_compare_mask = true;
        dirty_state.stencil_back_ops = true;
        dirty_state.stencil_back_reference = true;
        dirty_state.stencil_back_write_mask = true;
        dirty_state.stencil_back_compare_mask = true;
        dirty_state.primitive_restart_enable = true;
        dirty_state.rasterizer_discard_enable = true;
        dirty_state.cull_mode = true;
        dirty_state.front_face = true;
        dirty_state.blend_constants = true;
        dirty_state.color_write_masks = true;
        dirty_state.line_width = true;
        dirty_state.feedback_loop_enabled = true;
    }

    void SetViewports(const Viewports& viewports_) {
        if (!std::ranges::equal(viewports, viewports_)) {
            viewports = viewports_;
            dirty_state.viewports = true;
        }
    }

    void SetScissors(const Scissors& scissors_) {
        if (!std::ranges::equal(scissors, scissors_)) {
            scissors = scissors_;
            dirty_state.scissors = true;
        }
    }

    void SetDepthTestEnabled(const bool enabled) {
        if (depth_test_enabled != enabled) {
            depth_test_enabled = enabled;
            dirty_state.depth_test_enabled = true;
        }
    }

    void SetDepthWriteEnabled(const bool enabled) {
        if (depth_write_enabled != enabled) {
            depth_write_enabled = enabled;
            dirty_state.depth_write_enabled = true;
        }
    }

    void SetDepthCompareOp(const vk::CompareOp compare_op) {
        if (depth_compare_op != compare_op) {
            depth_compare_op = compare_op;
            dirty_state.depth_compare_op = true;
        }
    }

    void SetDepthBoundsTestEnabled(const bool enabled) {
        if (depth_bounds_test_enabled != enabled) {
            depth_bounds_test_enabled = enabled;
            dirty_state.depth_bounds_test_enabled = true;
        }
    }

    void SetDepthBounds(const float min, const float max) {
        if (depth_bounds_min != min || depth_bounds_max != max) {
            depth_bounds_min = min;
            depth_bounds_max = max;
            dirty_state.depth_bounds = true;
        }
    }

    void SetDepthBiasEnabled(const bool enabled) {
        if (depth_bias_enabled != enabled) {
            depth_bias_enabled = enabled;
            dirty_state.depth_bias_enabled = true;
        }
    }

    void SetDepthBias(const float constant, const float clamp, const float slope) {
        if (depth_bias_constant != constant || depth_bias_clamp != clamp ||
            depth_bias_slope != slope) {
            depth_bias_constant = constant;
            depth_bias_clamp = clamp;
            depth_bias_slope = slope;
            dirty_state.depth_bias = true;
        }
    }

    void SetStencilTestEnabled(const bool enabled) {
        if (stencil_test_enabled != enabled) {
            stencil_test_enabled = enabled;
            dirty_state.stencil_test_enabled = true;
        }
    }

    void SetStencilOps(const StencilOps& front_ops, const StencilOps& back_ops) {
        if (stencil_front_ops != front_ops) {
            stencil_front_ops = front_ops;
            dirty_state.stencil_front_ops = true;
        }
        if (stencil_back_ops != back_ops) {
            stencil_back_ops = back_ops;
            dirty_state.stencil_back_ops = true;
        }
    }

    void SetStencilReferences(const u32 front_reference, const u32 back_reference) {
        if (stencil_front_reference != front_reference) {
            stencil_front_reference = front_reference;
            dirty_state.stencil_front_reference = true;
        }
        if (stencil_back_reference != back_reference) {
            stencil_back_reference = back_reference;
            dirty_state.stencil_back_reference = true;
        }
    }

    void SetStencilWriteMasks(const u32 front_write_mask, const u32 back_write_mask) {
        if (stencil_front_write_mask != front_write_mask) {
            stencil_front_write_mask = front_write_mask;
            dirty_state.stencil_front_write_mask = true;
        }
        if (stencil_back_write_mask != back_write_mask) {
            stencil_back_write_mask = back_write_mask;
            dirty_state.stencil_back_write_mask = true;
        }
    }

    void SetStencilCompareMasks(const u32 front_compare_mask, const u32 back_compare_mask) {
        if (stencil_front_compare_mask != front_compare_mask) {
            stencil_front_compare_mask = front_compare_mask;
            dirty_state.stencil_front_compare_mask = true;
        }
        if (stencil_back_compare_mask != back_compare_mask) {
            stencil_back_compare_mask = back_compare_mask;
            dirty_state.stencil_back_compare_mask = true;
        }
    }

    void SetPrimitiveRestartEnabled(const bool enabled) {
        if (primitive_restart_enable != enabled) {
            primitive_restart_enable = enabled;
            dirty_state.primitive_restart_enable = true;
        }
    }

    void SetCullMode(const vk::CullModeFlags cull_mode_) {
        if (cull_mode != cull_mode_) {
            cull_mode = cull_mode_;
            dirty_state.cull_mode = true;
        }
    }

    void SetFrontFace(const vk::FrontFace front_face_) {
        if (front_face != front_face_) {
            front_face = front_face_;
            dirty_state.front_face = true;
        }
    }

    void SetBlendConstants(const std::array<float, 4> blend_constants_) {
        if (blend_constants != blend_constants_) {
            blend_constants = blend_constants_;
            dirty_state.blend_constants = true;
        }
    }

    void SetRasterizerDiscardEnabled(const bool enabled) {
        if (rasterizer_discard_enable != enabled) {
            rasterizer_discard_enable = enabled;
            dirty_state.rasterizer_discard_enable = true;
        }
    }

    void SetColorWriteMasks(const ColorWriteMasks& color_write_masks_) {
        if (!std::ranges::equal(color_write_masks, color_write_masks_)) {
            color_write_masks = color_write_masks_;
            dirty_state.color_write_masks = true;
        }
    }

    void SetLineWidth(const float width) {
        if (line_width != width) {
            line_width = width;
            dirty_state.line_width = true;
        }
    }

    void SetAttachmentFeedbackLoopEnabled(const bool enabled) {
        if (feedback_loop_enabled != enabled) {
            feedback_loop_enabled = enabled;
            dirty_state.feedback_loop_enabled = true;
        }
    }
};

using SubmitFunc = Common::UniqueFunction<void, SubmitInfo&>;

/// bbport: a block of deferred Vulkan commands. Commands are closures placed in
/// fixed storage (no allocation per command) and run in order on the recording thread.
class RecordChunk {
public:
    RecordChunk* queue_next{};
    static constexpr size_t Capacity = 128 * 1024;

    /// Returns false (and leaves `func` untouched) when the chunk has no room.
    template <typename Func>
    bool Push(Func&& func) {
        using Command = TypedCommand<std::decay_t<Func>>;
        static_assert(sizeof(Command) <= Capacity, "recorded command is too large");
        const size_t offset = (used + alignof(Command) - 1) & ~(alignof(Command) - 1);
        if (offset + sizeof(Command) > Capacity) {
            return false;
        }
        auto* command = new (storage + offset) Command(std::forward<Func>(func));
        if (last) {
            last->next = command;
        } else {
            first = command;
        }
        last = command;
        used = offset + sizeof(Command);
        PrefetchAhead();
        return true;
    }

    /// Raw storage in the chunk for a command's variable-length data; null when full.
    void* Allocate(size_t bytes, size_t align) {
        const size_t offset = (used + align - 1) & ~(align - 1);
        if (offset + bytes > Capacity) {
            return nullptr;
        }
        used = offset + bytes;
        PrefetchAhead();
        return storage + offset;
    }

    /// Storage for data too large for the chunk, freed with the chunk's commands.
    void* AllocateOverflow(size_t bytes) {
        return overflow.emplace_back(std::make_unique_for_overwrite<std::byte[]>(bytes)).get();
    }

    /// g2-arm64: the command buffer is read for every command: a deferred submission
    /// (Scheduler::SubmitRecorded) switches to the next one in the middle of the stream.
    void Execute(const vk::CommandBuffer& cmdbuf) {
        for (CommandBase* command = first; command;) {
            CommandBase* const next = command->next;
            command->ExecuteAndDestroy(cmdbuf);
            command = next;
        }
        first = last = nullptr;
        used = 0;
        overflow.clear();
    }

    [[nodiscard]] bool Empty() const noexcept {
        return first == nullptr;
    }

    [[nodiscard]] size_t Size() const noexcept {
        return used;
    }

private:
    /// The recording thread last read these cache lines: the first write to each has to take
    /// it back from that core. Requesting ownership a few lines ahead overlaps those
    /// transfers instead of stalling on each (RecordPrefetch).
    void PrefetchAhead() const {
        if (!BbToggle::Disabled(BbToggle::RecordPrefetch)) {
            __builtin_prefetch(storage + used + 384, 1, 3);
            __builtin_prefetch(storage + used + 448, 1, 3);
        }
    }

    struct CommandBase {
        virtual ~CommandBase() = default;
        virtual void ExecuteAndDestroy(vk::CommandBuffer cmdbuf) = 0;
        CommandBase* next{};
    };
    template <typename Func>
    struct TypedCommand final : CommandBase {
        explicit TypedCommand(Func&& func_) : func{std::move(func_)} {}
        explicit TypedCommand(const Func& func_) : func{func_} {}
        void ExecuteAndDestroy(vk::CommandBuffer cmdbuf) override {
            func(cmdbuf);
            this->~TypedCommand();
        }
        Func func;
    };

    alignas(64) std::byte storage[Capacity];
    size_t used = 0;
    std::vector<std::unique_ptr<std::byte[]>> overflow;
    CommandBase* first{};
    CommandBase* last{};
};

class Scheduler {
public:
    /// `threaded_recording`: Vulkan commands passed to Record() are recorded by a worker thread.
    explicit Scheduler(const Instance& instance, bool threaded_recording = false);
    ~Scheduler();

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush(SubmitInfo& info);
    void TraceProducer();
    bool ProbeDelivery() {
        if (producer_start == DeliveryClock::time_point{}) return false;
        if (delivery_epoch != producer_start) {
            delivery_epoch = producer_start;
            delivery_window = {};
        }
        const auto age=std::chrono::duration_cast<std::chrono::microseconds>(
            DeliveryClock::now()-producer_start).count();
        return age>=0 && age<=12000 && delivery_window.Probe(static_cast<unsigned>(age));
    }
    void ReportDelivery(unsigned advanced, double seconds);
private:
    using DeliveryClock = std::chrono::steady_clock;
    DeliveryClock::time_point producer_start{};
    Er239::Delivery delivery_window;
    DeliveryClock::time_point delivery_epoch{};
    std::atomic<u64> producer_ns{}, recorder_ns{}, producer_count{}, recorder_count{};
public:

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush();

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish();

    /// bbport: waits for the work submitted so far but leaves the command buffer being
    /// recorded open, so a CommandBuffer() the caller holds stays valid (Finish() submits it:
    /// recording into a submitted buffer crashes AMD's driver).
    void WaitSubmitted();

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick);

    /// bbport: prints every scheduler's timeline and the last queue submissions (GPU stall).
    static void ReportStall();
    void ProbeBeforeSparse(vk::Semaphore mapping, u64 mapping_tick) const;

    /// Attempts to execute operations whose tick the GPU has caught up with.
    void PopPendingOperations();

    /// Starts a new rendering scope with provided state.
    void BeginRendering(const RenderState& new_state, vk::Image depth_target = {},
                        bool native_load_scope = false);

    /// Continue a pass after its load-op clear, provided every attachment and layout matches.
    bool ContinueClearedRendering(const RenderState& next);

    // Only for validated depth-only, single-sample 4096x4096 atlas draws.
    void SelectShadowArea(RenderState& next);

    // A version lives no longer than the current dynamic rendering scope.
    // It owns values, never descriptor pointers from the next packet.
    struct InputVersion {
        vk::Pipeline pipeline;
        vk::PipelineLayout layout;
        vk::DescriptorBufferInfo source, destination;
        std::array<u32,32> constants;
        u64 tick;
    };
    struct VersionStream {
        std::array<InputVersion, 32> entries{};
        unsigned count{};
        u64 tested{}, queued{}, reads{}, boundaries{}, repeated{}, misses{}, elided{};
        bool Hits(vk::Buffer buffer, u64 offset, u64 bytes) const {
            if (!count) return false;
            const auto& dst = entries[count-1].destination;
            return dst.buffer == buffer &&
                   EldenInstance::Overlap(offset, bytes, dst.offset, EldenInstance::Bytes);
        }
        bool Same(const vk::DescriptorBufferInfo& dst, u64 tick) const {
            if (!count) return true;
            const auto& last = entries[count-1];
            return last.tick == tick && last.destination == dst;
        }
    } versions;
    /// Ends current rendering scope.
    void EndRendering(BbStats::RenderBreak reason = BbStats::RenderBreak::Other);

    /// Sets a function to be called on every scheduler submission.
    void SetSubmitCallback(SubmitFunc&& on_submit) {
        this->on_submit = std::move(on_submit);
    }

    /// g2-arm64: whether the submit callback will put work on the queue itself (sparse binds):
    /// that work must not pass a submission still deferred to the recording thread.
    void SetQueueWorkCheck(std::function<bool()>&& check) {
        queue_work_pending = std::move(check);
    }

    /// Returns the current render state.
    const RenderState& GetRenderState() const {
        return render_state;
    }

    /// Returns the current pipeline dynamic state tracking.
    DynamicState& GetDynamicState() {
        return dynamic_state;
    }

    /// Returns the current command buffer for recording on the calling thread. With threaded
    /// recording this first waits until all commands passed to Record() are recorded, then
    /// records directly (Record() included, so callers may mix both) until the next
    /// KickRecording() or submission.
    [[gnu::noinline]] vk::CommandBuffer CommandBuffer() {
        if (versions.count) EndRendering(BbStats::RenderBreak::Barrier);
        FrontCheck check{this, "CommandBuffer"};
        pass_bounds = nullptr;
        guest_graphics_bind.Invalidate();
        guest_vertex_layout.Invalidate();
        guest_descriptor_memo.Invalidate();
        if (check.on && recording_threaded) {
            CheckDirectOwner("CommandBuffer");
        }
        if (recording_threaded && !direct_mode) {
            SyncRecording();
            direct_mode = true;
            direct_recordings.fetch_add(1, std::memory_order_relaxed);
            TraceDirectRecording(__builtin_return_address(0));
        }
        return current_cmdbuf;
    }

    /// BB_RECORDER_TRACE=1: prints the most frequent CommandBuffer() callers every 2000 calls.
    static void TraceDirectRecording(void* caller);

    /// Records `func(vk::CommandBuffer)` in order with other commands. The closure must own
    /// everything it uses (capture by value): it may run later on the recording thread.
    template <typename Func>
    void Record(Func&& func) {
        pass_bounds = nullptr;
        // Unclassified commands may change dynamic vertex or descriptor state.
        guest_vertex_layout.Invalidate();
        guest_descriptor_memo.Invalidate();
        RecordGuest(std::forward<Func>(func));
    }

    /// Only use for audited guest graphics commands that preserve push descriptors,
    /// or for the full/partial push that updated the memo immediately before recording.
    template <typename Func>
    void RecordGuest(Func&& func) {
        FrontCheck check{this, "Record"};
        if (!recording_threaded || direct_mode) {
            guest_descriptor_memo.Invalidate();
            if (check.on && recording_threaded) {
                CheckDirect("Record (direct)");
                CheckDirectOwner("Record (direct)");
            }
            func(current_cmdbuf);
            return;
        }
        if (BbToggle::Disabled(BbToggle::ThreadedRecording)) {
            guest_descriptor_memo.Invalidate();
            SyncRecording();
            direct_mode = true;
            func(current_cmdbuf);
            return;
        }
        if (!record_chunk->Push(std::forward<Func>(func))) {
            full_chunks.push_back(std::move(record_chunk));
            record_chunk = AcquireChunk();
            const bool pushed = record_chunk->Push(std::forward<Func>(func));
            ASSERT(pushed);
        }
    }

    /// True when Record() defers commands (and RecordData() copies into chunks).
    [[nodiscard]] bool IsRecordingDeferred() const noexcept {
        return recording_threaded && !direct_mode &&
               !BbToggle::Disabled(BbToggle::ThreadedRecording);
    }

    /// Makes room for `bytes` of RecordData() plus the command that uses them in the current
    /// chunk: data and command must share a chunk, which is recycled once executed.
    void ReserveRecordData(size_t bytes) {
        if (!IsRecordingDeferred()) {
            return;
        }
        if (bytes > RecordChunk::Capacity - 1024) {
            bytes = 0; // RecordData puts it in the chunk's overflow storage; keep room for the command
        }
        if (RecordChunk::Capacity - record_chunk->Size() < bytes + 1024) {
            full_chunks.push_back(std::move(record_chunk));
            record_chunk = AcquireChunk();
        }
    }

    /// Uninitialized, owned data for one deferred command. Enqueue its consuming
    /// command immediately; both storage and command then belong to one chunk.
    void* AllocateRecordData(size_t bytes, size_t alignment,
                            std::source_location where = std::source_location::current()) {
        ASSERT(IsRecordingDeferred());
        ASSERT(alignment && !(alignment & (alignment - 1)) &&
               alignment <= alignof(std::max_align_t));
        // Do not overflow arithmetic for large packets. Overflow storage is
        // owned by the current chunk, with room reserved for the command itself.
        const bool fits_inline = alignment <= RecordChunk::Capacity - 1024 &&
            bytes <= RecordChunk::Capacity - 1024 - alignment;
        ReserveRecordData(fits_inline ? bytes + alignment : RecordChunk::Capacity);
        void* storage = nullptr;
        if (fits_inline && RecordChunk::Capacity - record_chunk->Size() >= bytes + alignment + 1024) {
            storage = record_chunk->Allocate(bytes, alignment);
        }
        if (!storage) {
            // More than a chunk holds (thousands of copy regions or barriers): heap storage owned
            // by the same chunk, so it lives until the command has been recorded.
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr, "Recording: %zu bytes of command data from %s:%u, over a chunk\n",
                             bytes, where.file_name(), unsigned(where.line()));
            }
            storage = record_chunk->AllocateOverflow(bytes);
        }
        return storage;
    }

    /// Copies `data` into recording storage that lives until the command that uses it has
    /// been recorded (the same chunk). With threaded recording off, returns `data` itself.
    template <typename T>
    std::span<const T> RecordData(std::span<const T> data,
                                  std::source_location where = std::source_location::current()) {
        if (!IsRecordingDeferred() || data.empty()) {
            return data;
        }
        const size_t bytes = data.size_bytes();
        ReserveRecordData(bytes + alignof(T));
        void* storage = nullptr;
        if (RecordChunk::Capacity - record_chunk->Size() >= bytes + alignof(T) + 1024) {
            storage = record_chunk->Allocate(bytes, alignof(T));
        }
        if (!storage) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr, "Recording: %zu bytes of command data from %s:%u, over a chunk\n",
                             bytes, where.file_name(), unsigned(where.line()));
            }
            storage = record_chunk->AllocateOverflow(bytes);
        }
        auto* dst = static_cast<T*>(storage);
        std::memcpy(dst, data.data(), bytes);
        return {dst, data.size()};
    }

    /// Hands recorded commands to the recording thread. Called at points where no caller holds
    /// the raw command buffer (end of draws and dispatches); small batches are kept.
    void KickRecording(bool force = false);

    /// g2-arm64 diagnosis: BB_RECORD_CHECK=1 reports two threads in the recording front end of
    /// one scheduler at once (Record, CommandBuffer, KickRecording, SyncRecording,
    /// SubmitExecution, Begin/EndRendering), and direct recording while the recording thread
    /// still has commands: either corrupts the command stream (CP opcode errors, device lost).
    struct FrontCheck {
        Scheduler* s;
        uintptr_t prev = 0;
        bool on;
        FrontCheck(Scheduler* scheduler, const char* what) : s(scheduler), on(Wanted()) {
            if (!on) {
                return;
            }
            const uintptr_t me = bb_thread_pointer();
            prev = s->front_owner.exchange(me, std::memory_order_acq_rel);
            const char* other = s->front_what.exchange(what, std::memory_order_relaxed);
            if (prev != 0 && prev != me) {
                s->ReportFront(what, other);
            }
        }
        ~FrontCheck() {
            if (on) {
                s->front_owner.store(prev, std::memory_order_release);
            }
        }
        static bool Wanted() {
            static const bool wanted = [] {
                const char* env = std::getenv("BB_RECORD_CHECK");
                return env && env[0] == '1';
            }();
            return wanted;
        }
    };
    void ReportFront(const char* what, const char* other);
    /// Direct recording: the recording thread must have nothing queued or running.
    void CheckDirect(const char* what);
    /// Direct recording: only by the thread that took the raw command buffer.
    void CheckDirectOwner(const char* what);

    /// Waits until every recorded command is in the command buffer.
    void SyncRecording();

    /// bbport: guest memory copies on the recording thread (small ones, RecordHostCopy) or the
    /// copy threads (BbCopy::Async) must be done before the guest learns the GPU is past them
    /// (it may then rewrite the memory, e.g. UI vertices: flickering) and before the
    /// submission that reads them. Waits for all.
    void WaitHostCopies();
    void QueueSliceCopy(const BbCopy::Item& item) { scene_copies.PushSmall(item); }
    void QueueSceneCopy(const BbCopy::Item& item) { scene_copies.Push(item); }

    /// Runs `copy` on the recording thread in order with the commands (the thread spins for
    /// work anyway, so small copies cost no wakeup); WaitHostCopies() covers it.
    template <typename Func>
    void RecordHostCopy(Func&& copy) {
        Record([copy = std::forward<Func>(copy), this,
                seq = ++host_copies_issued](vk::CommandBuffer) {
            copy();
            host_copies_done.Publish(seq);
        });
    }

    /// bbport: runs `signal` once the guest memory copies issued so far are done, without
    /// waiting here: the recording thread reaches it after the copies queued before it and hands
    /// it to the copy threads' completion (BbCopy::AfterCopies).
    void SignalAfterHostCopies(std::function<void()> signal);
    template<class Signal>
    void SignalAfterHostCopies(Signal signal) {
        static const bool direct = EldenCandidate::Standalone("BB_ELDEN_INLINE_SIGNALS");
        if (!use_record_queue || !(direct || EldenCandidate::Enabled()) || !IsRecordingDeferred()) {
            SignalAfterHostCopies(std::function<void()>{std::move(signal)});
            return;
        }
        // Hold the concrete PM4 packet directly in RecordChunk. Publication
        // stays immediate even when this fence is the last command in a burst.
        scene_copies.Flush();
        BbCopy::FlushBatch();
        deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
        Record([signal = std::move(signal), done = deferred_signals_done](vk::CommandBuffer) mutable {
            BbCopy::AfterCopiesInline([signal = std::move(signal), done = std::move(done)]() mutable {
                signal();
                done->CompleteOne();
            });
        });
        KickRecording(true);
    }

    /// bbport: before a guest-visible write that is not deferred (WriteData, end-of-shader
    /// fences, flip): waits until every signal handed to SignalAfterHostCopies ran, so that
    /// the write cannot overtake an earlier fence. Otherwise the guest, seeing the later value,
    /// may free memory the earlier fence then writes into (corrupted heap, guest fault).
    void WaitDeferredSignals();

    /// Whether the current command buffer has an open rendering instance.
    [[nodiscard]] bool IsRendering() const noexcept {
        return is_rendering;
    }

    bool StoredGeometry() const {
        if (!is_rendering || render_state.num_color_attachments < 3 ||
            render_state.shadow_area.Restricted() ||
            render_state.depth_store_op != vk::AttachmentStoreOp::eStore ||
            render_state.stencil_store_op != vk::AttachmentStoreOp::eStore ||
            render_state.depth_stencil_attachment.depth_clear ||
            render_state.depth_stencil_attachment.stencil_clear) return false;
        for (unsigned i=0; i<render_state.num_color_attachments; ++i)
            if (render_state.color_attachments[i].is_clear) return false;
        return true;
    }

    /// Whether a render pass with exactly this state is open.
    [[nodiscard]] bool IsRenderingWith(const RenderState& state) const {
        return is_rendering && render_state == state;
    }

    /// The attachment memo describes the whole image, not the active atlas cell.
    [[nodiscard]] bool IsRenderingWithAttachments(const RenderState& state) const {
        if (!is_rendering) return false;
        if (!render_state.shadow_area.Restricted()) return render_state == state;
        auto base = render_state;
        base.shadow_area = {};
        return base == state;
    }

    // Only used by guest graphics draws. This decision belongs to the recording front end,
    // not the asynchronous worker. A new rendering scope starts with an invalid memo.
    auto& GuestVertexLayout() noexcept { return guest_vertex_layout; }
    auto& GuestDescriptorMemo() noexcept { return guest_descriptor_memo; }

    bool ShouldBindGuestGraphics(vk::Pipeline handle, bool enabled) noexcept {
        return guest_graphics_bind.ShouldBind(handle, enabled && is_rendering);
    }

    /// Whether BeginRendering(state) would start a new render pass.
    [[nodiscard]] bool WillBeginRendering(const RenderState& state) const {
        return !(is_rendering && render_state == state);
    }

    /// CommandBuffer() calls that waited for a recording thread (BB_FRAME_STATS).
    static inline std::atomic<u64> direct_recordings{0};

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return work_semaphore.CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) noexcept {
        if (work_semaphore.IsFree(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsFree(tick);
    }

    /// Returns the scheduler timeline semaphore.
    [[nodiscard]] Semaphore* GetWorkSemaphore() noexcept {
        return &work_semaphore;
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Will be run when submitting or calling PopPendingOperations.
    void DeferOperation(Common::UniqueFunction<void>&& func) {
        std::unique_lock lk(pending_ops_mutex);
        pending_ops.emplace(std::move(func), CurrentTick());
        num_pending_ops.fetch_add(1, std::memory_order_release);
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Runs as soon as possible in another thread.
    void DeferPriorityOperation(Common::UniqueFunction<void>&& func) {
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops.emplace(std::move(func), CurrentTick());
        }
        priority_pending_ops_cv.notify_one();
    }

    static std::mutex submit_mutex;

private:
    void AllocateWorkerCommandBuffers();

    std::unique_ptr<RecordChunk> AcquireChunk();

    void RecorderThread(std::stop_token stoken);

    void SubmitExecution(SubmitInfo& info);

    /// g2-arm64: the queue submission of the recorded command buffer (submit_mutex held).
    void QueueSubmit(vk::CommandBuffer cmdbuf, SubmitInfo& info, u64 signal_value);

    /// g2-arm64: a submission deferred to the recording thread (BB_DEFERRED_SUBMIT), run there
    /// after the commands recorded before it.
    void SubmitRecorded(vk::CommandBuffer cmdbuf, SubmitInfo& info, u64 signal_value,
                        bool scoped, const BbCopy::Fence& fence);

    [[nodiscard]] bool DeferredSubmitsPending() const noexcept {
        return deferred_submits_done.load(std::memory_order_acquire) < deferred_submits_issued;
    }

    void PriorityPendingOpsThread(std::stop_token stoken);

private:
    const Instance& instance;
    Semaphore work_semaphore;
    CommandPool command_pool;
    DynamicState dynamic_state;
    SubmitFunc on_submit{};
    std::function<bool()> queue_work_pending{}; // g2-arm64
    vk::CommandBuffer current_cmdbuf;
    std::condition_variable_any event_cv;
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
    };
    std::queue<PendingOp> pending_ops;
    std::recursive_mutex pending_ops_mutex;
    u32 pending_polls = 0; // bbport
    std::atomic<u32> num_pending_ops{0}; ///< bbport: pending_ops.size(), checked without the lock
    std::queue<PendingOp> priority_pending_ops;
    std::mutex priority_pending_ops_mutex;
    std::condition_variable_any priority_pending_ops_cv;
    std::jthread priority_pending_ops_thread;
    EldenDepth::Stores<vk::Image> depth_stores;
    EldenCoherence::ColorStores<vk::ImageView> color_stores;
    EldenWork::ShadowScopeHistory shadow_history;
    RenderState render_state;
    // Front-only pointer into the unpublished begin command's storage.
    EldenCpu::PassBounds* pass_bounds{};
    bool is_rendering = false;
    EldenWork::VertexLayoutMemo<vk::VertexInputBindingDescription2EXT,
                                vk::VertexInputAttributeDescription2EXT, 32> guest_vertex_layout;
    EldenWork::GraphicsBindMemo<vk::Pipeline> guest_graphics_bind;
    struct GuestMemo : EldenCpu::DescriptorDelta<vk::PipelineLayout, DescriptorRecording::ScalarKey> {
        DescriptorRecording::PackedPush packed;
        EldenWork::PushMemo<vk::PipelineLayout> constants;
        void Invalidate() {
            EldenCpu::DescriptorDelta<vk::PipelineLayout, DescriptorRecording::ScalarKey>::Invalidate();
            packed.Invalidate();
            constants.Invalidate();
        }
    } guest_descriptor_memo;
    // bbport: threaded recording
    EldenCopyBatch scene_copies;
    std::unique_ptr<RecordChunk> record_chunk;
    std::vector<std::unique_ptr<RecordChunk>> full_chunks;
    bool use_record_queue{};
    EldenCpu::RecordQueue<RecordChunk> record_queue;
    std::mutex recorder_mutex;
    std::condition_variable_any recorder_cv;
    std::condition_variable_any recorder_idle_cv;
    std::deque<std::unique_ptr<RecordChunk>> recorder_queue;
    std::vector<std::unique_ptr<RecordChunk>> free_chunks;
    bool recorder_busy = false;
    std::atomic<uintptr_t> front_owner{0};          ///< BB_RECORD_CHECK: thread in the front end
    std::atomic<const char*> front_what{nullptr};   ///< and where it entered
    std::atomic<uintptr_t> direct_owner{0};         ///< BB_RECORD_CHECK: thread in direct mode
    std::atomic<size_t> queued_chunks{0}; ///< recorder_queue.size() for lock-free polling
    bool recorder_sleeping = false; ///< waiting on recorder_cv (guarded by recorder_mutex)
    bool direct_mode = false; ///< the command buffer is recorded on the caller's thread
    u64 host_copies_issued = 0;
    BbCompletion::Counter host_copies_done;
    u64 deferred_submits_issued = 0; ///< g2-arm64: by the thread recording (A or B)
    std::atomic<u64> deferred_submits_done{0};
    u64 recorder_copy_serial = 0; ///< only read/written by the recording thread
    std::atomic<u64> deferred_signals_issued{0}; ///< by the thread recording (A or B)
    std::shared_ptr<BbCompletion::Counter> deferred_signals_done =
        std::make_shared<BbCompletion::Counter>();
    // bbport: whether recorder_thread runs, read on every Record(). std::jthread::joinable()
    // compares thread ids, which on Windows (libc++ over winpthreads) costs two system calls.
    bool recording_threaded{false};
    std::jthread recorder_thread;
    tracy::VkCtxScope* profiler_scope{};
};

} // namespace Vulkan
