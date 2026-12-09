// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "bbport_settings.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;


void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data,
                             std::span<const vk::DescriptorBufferInfo> buffer_infos,
                             std::span<const vk::DescriptorImageInfo> image_infos) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    if (uses_push_descriptors && !set_writes.empty() && BbSettings::Get().spider_man &&
        scheduler.IsRecordingDeferred()) {
        // Rasterizer stores all buffer, image and sampler descriptors in these two arrays.
        // Copy the arrays into the command chunk once and retarget every write to its slice.
        const auto src_writes = std::span<const vk::WriteDescriptorSet>{set_writes};
        scheduler.ReserveRecordData(src_writes.size_bytes() + buffer_infos.size_bytes() +
                                    image_infos.size_bytes() + 64);
        const auto writes = scheduler.RecordData(src_writes);
        const auto buffers = scheduler.RecordData(buffer_infos);
        const auto images = scheduler.RecordData(image_infos);
        for (auto& write : std::span{const_cast<vk::WriteDescriptorSet*>(writes.data()),
                                     writes.size()}) {
            ASSERT(!write.pTexelBufferView);
            if (write.pBufferInfo) {
                const auto index = write.pBufferInfo - buffer_infos.data();
                ASSERT(index >= 0 && size_t(index) + write.descriptorCount <= buffers.size());
                write.pBufferInfo = buffers.data() + index;
            }
            if (write.pImageInfo) {
                const auto index = write.pImageInfo - image_infos.data();
                ASSERT(index >= 0 && size_t(index) + write.descriptorCount <= images.size());
                write.pImageInfo = images.data() + index;
            }
        }
        scheduler.Record([bind_point, layout, stage_flags, push_data, writes](vk::CommandBuffer cmd) {
            cmd.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            cmd.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
        const size_t copied_slices = size_t(!buffers.empty()) + size_t(!images.empty());
        if (writes.size() > copied_slices) {
            BbStats::descriptor_copy_calls_saved.fetch_add(writes.size() - copied_slices,
                                                           std::memory_order_relaxed);
        }
        return;
    }
    scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
    });

    // Bind descriptor set.
    if (set_writes.empty()) {
        return;
    }

    if (uses_push_descriptors) {
        if (!scheduler.IsRecordingDeferred()) {
            scheduler.Record([&](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, set_writes);
            });
            return;
        }
        // Writes and the infos they point to are laid out in the recording chunk, with the
        // pointers already aimed at those copies: the command only carries a span.
        size_t bytes = set_writes.size() * sizeof(vk::WriteDescriptorSet) + 64;
        for (const auto& write : set_writes) {
            bytes += write.descriptorCount *
                         (sizeof(vk::DescriptorBufferInfo) + sizeof(vk::DescriptorImageInfo) +
                          sizeof(vk::BufferView)) +
                     32;
        }
        scheduler.ReserveRecordData(bytes);
        const auto writes = scheduler.RecordData(std::span<const vk::WriteDescriptorSet>{set_writes});
        auto* patched = const_cast<vk::WriteDescriptorSet*>(writes.data());
        for (size_t i = 0; i < writes.size(); ++i) {
            auto& write = patched[i];
            if (write.pBufferInfo) {
                write.pBufferInfo = scheduler.RecordData(std::span{write.pBufferInfo, write.descriptorCount}).data();
            }
            if (write.pImageInfo) {
                write.pImageInfo = scheduler.RecordData(std::span{write.pImageInfo, write.descriptorCount}).data();
            }
            if (write.pTexelBufferView) {
                write.pTexelBufferView =
                    scheduler.RecordData(std::span{write.pTexelBufferView, write.descriptorCount}).data();
            }
        }
        scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
        return;
    }

    // Descriptor set updates are device calls: they stay on this thread.
    const auto desc_set = desc_heap.Commit(*desc_layout);
    for (auto& set_write : set_writes) {
        set_write.dstSet = desc_set;
    }
    instance.GetDevice().updateDescriptorSets(set_writes, {});
    scheduler.Record([bind_point, layout, desc_set](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
    });
}

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            if (stage_desc.empty()) {
                stage_desc = shader_name;
            } else {
                stage_desc = fmt::format("{},{}", stage_desc, shader_name);
            }
        }
    }
    return stage_desc;
}

} // namespace Vulkan
