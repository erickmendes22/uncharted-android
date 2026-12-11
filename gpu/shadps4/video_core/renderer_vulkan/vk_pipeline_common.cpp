// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <iterator>
#include <span>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "bbport_settings.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_descriptor_recording.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;


void Pipeline::CreatePushTemplate(std::span<const vk::DescriptorSetLayoutBinding> bindings) {
    static const bool disabled = std::getenv("BB_NO_PUSH_DESCRIPTOR_TEMPLATE") != nullptr;
    if (disabled || !BbSettings::Get().elden_ring || !uses_push_descriptors || bindings.empty() ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdPushDescriptorSetWithTemplateKHR ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateDescriptorUpdateTemplate ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyDescriptorUpdateTemplate) {
        return;
    }
    boost::container::small_vector<vk::DescriptorUpdateTemplateEntry, 32> entries;
    const u32 first_binding = bindings.front().binding;
    for (const auto& binding : bindings) {
        const auto type = binding.descriptorType;
        if (binding.binding != first_binding + entries.size() || binding.descriptorCount != 1 ||
            binding.pImmutableSamplers ||
            (type != vk::DescriptorType::eStorageBuffer && type != vk::DescriptorType::eSampledImage &&
             type != vk::DescriptorType::eStorageImage && type != vk::DescriptorType::eSampler)) {
            return;
        }
        entries.push_back({
            .dstBinding = binding.binding,
            .descriptorCount = 1,
            .descriptorType = type,
            .offset = entries.size() * DescriptorRecording::TemplateStride,
            .stride = DescriptorRecording::TemplateStride,
        });
    }
    const vk::DescriptorUpdateTemplateCreateInfo info{
        .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
        .pDescriptorUpdateEntries = entries.data(),
        .templateType = vk::DescriptorUpdateTemplateType::ePushDescriptorsKHR,
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .pipelineLayout = *pipeline_layout,
    };
    auto [result, update] = instance.GetDevice().createDescriptorUpdateTemplateUnique(info);
    if (result == vk::Result::eSuccess) {
        push_template = std::move(update);
        push_template_first_binding = first_binding;
        push_template_types.reserve(entries.size());
        std::ranges::transform(entries, std::back_inserter(push_template_types),
                               &vk::DescriptorUpdateTemplateEntry::descriptorType);
    }
}

void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    // Keep the ordinary Vulkan commands in order, but dispatch a single closure
    // for the common deferred path. Record owns the descriptor pointees.
    if (uses_push_descriptors && !set_writes.empty() && scheduler.IsRecordingDeferred()) {
        if (push_template) {
            const auto* data = DescriptorRecording::PackTemplate(
                set_writes, push_template_types, [this](size_t bytes, size_t alignment) {
                    return scheduler.AllocateRecordData(bytes, alignment);
                }, push_template_first_binding);
            if (data) {
                if (BbStats::Enabled()) {
                    BbStats::descriptor_deferred_calls.fetch_add(1, std::memory_order_relaxed);
                    BbStats::descriptor_deferred_writes.fetch_add(set_writes.size(), std::memory_order_relaxed);
                    BbStats::descriptor_deferred_payloads.fetch_add(set_writes.size(), std::memory_order_relaxed);
                    BbStats::descriptor_deferred_bytes.fetch_add(
                        set_writes.size() * DescriptorRecording::TemplateStride, std::memory_order_relaxed);
                }
                scheduler.Record(
                    [layout, stage_flags, push_data, update = *push_template, data](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                        cmdbuf.pushDescriptorSetWithTemplateKHR(update, layout, 0, data);
                    });
                return;
            }
        }
        const auto writes = DescriptorRecording::Record(scheduler,
            std::span<const vk::WriteDescriptorSet>{set_writes});
        scheduler.Record([layout, stage_flags, push_data, bind_point, writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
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
        if (BbStats::Enabled()) {
            BbStats::descriptor_direct_calls.fetch_add(1, std::memory_order_relaxed);
        }
        scheduler.Record([&](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, set_writes);
        });
        return;
    }

    // Descriptor set updates are device calls: they stay on this thread.
    if (BbStats::Enabled()) {
        BbStats::descriptor_set_calls.fetch_add(1, std::memory_order_relaxed);
    }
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
