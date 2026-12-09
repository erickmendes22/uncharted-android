// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

namespace {
constexpr u32 MaxTemplateDescriptors = 64;
}

void Pipeline::CreatePushTemplate(std::span<const vk::DescriptorSetLayoutBinding> bindings) {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_SPIDERMAN_PUSH_TEMPLATE");
        return (!value || value[0] != '0') && !std::getenv("BB_TRACE_SHADER");
    }();
    if (!enabled || !BbSettings::Get().spider_man || !uses_push_descriptors || bindings.empty() ||
        bindings.size() > MaxTemplateDescriptors ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateDescriptorUpdateTemplate ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdPushDescriptorSetWithTemplateKHR) {
        return;
    }

    // Buffers are written to one array and sampled/storage images and samplers to the other,
    // in stage order. Array bindings use the regular writer, which handles guest mip overrides.
    u32 buffer_count = 0;
    for (const auto& binding : bindings) {
        if (binding.descriptorCount != 1) {
            return;
        }
        buffer_count += binding.descriptorType == vk::DescriptorType::eStorageBuffer;
    }
    boost::container::static_vector<vk::DescriptorUpdateTemplateEntry, MaxTemplateDescriptors>
        entries;
    size_t buffer_offset = 0;
    size_t image_offset = buffer_count * sizeof(vk::DescriptorBufferInfo);
    for (const auto& binding : bindings) {
        const auto type = binding.descriptorType;
        const bool is_buffer = type == vk::DescriptorType::eStorageBuffer;
        if (!is_buffer && type != vk::DescriptorType::eSampledImage &&
            type != vk::DescriptorType::eStorageImage && type != vk::DescriptorType::eSampler) {
            return;
        }
        auto& offset = is_buffer ? buffer_offset : image_offset;
        const size_t stride =
            is_buffer ? sizeof(vk::DescriptorBufferInfo) : sizeof(vk::DescriptorImageInfo);
        entries.push_back({
            .dstBinding = binding.binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = type,
            .offset = offset,
            .stride = stride,
        });
        offset += stride;
    }
    const vk::DescriptorUpdateTemplateCreateInfo info = {
        .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
        .pDescriptorUpdateEntries = entries.data(),
        .templateType = vk::DescriptorUpdateTemplateType::ePushDescriptorsKHR,
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .pipelineLayout = *pipeline_layout,
        .set = 0,
    };
    auto [result, descriptor] = instance.GetDevice().createDescriptorUpdateTemplateUnique(info);
    if (result == vk::Result::eSuccess) {
        push_template = std::move(descriptor);
        template_buffer_count = buffer_count;
        template_image_count = static_cast<u32>(bindings.size()) - buffer_count;
    }
}

void Pipeline::BindPushTemplate(const Shader::PushData& push_data,
                                std::span<const vk::DescriptorBufferInfo> buffers,
                                std::span<const vk::DescriptorImageInfo> images) const {
    ASSERT(buffers.size() == template_buffer_count && images.size() == template_image_count);
    static const bool first_use = [] {
        std::printf("Spider-Man GPU: graphics descriptor templates active\n");
        return true;
    }();
    (void)first_use;
    constexpr size_t DataSize =
        MaxTemplateDescriptors * std::max(sizeof(vk::DescriptorBufferInfo),
                                          sizeof(vk::DescriptorImageInfo));
    static_assert(alignof(u64) >= alignof(vk::DescriptorBufferInfo) &&
                  alignof(u64) >= alignof(vk::DescriptorImageInfo));
    static_assert(sizeof(vk::DescriptorBufferInfo) % sizeof(u64) == 0 &&
                  sizeof(vk::DescriptorImageInfo) % sizeof(u64) == 0);
    std::array<u64, DataSize / sizeof(u64)> data;
    if (!buffers.empty()) {
        std::memcpy(data.data(), buffers.data(), buffers.size_bytes());
    }
    if (!images.empty()) {
        std::memcpy(data.data() + buffers.size_bytes() / sizeof(u64), images.data(),
                    images.size_bytes());
    }
    const auto payload = scheduler.RecordData(std::span<const u64>{
        data.data(), (buffers.size_bytes() + images.size_bytes()) / sizeof(u64)});
    scheduler.Record([layout = *pipeline_layout, descriptor = *push_template, push_data,
                      payload](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, AllGraphicsStageBits, 0u, sizeof(push_data), &push_data);
        cmdbuf.pushDescriptorSetWithTemplateKHR(descriptor, layout, 0,
                                                static_cast<const void*>(payload.data()));
    });
}

void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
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
