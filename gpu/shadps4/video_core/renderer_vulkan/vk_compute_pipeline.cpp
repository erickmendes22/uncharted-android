// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>

#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

ComputePipeline::ComputePipeline(const Instance& instance, Scheduler& scheduler,
                                 DescriptorHeap& desc_heap, const Shader::Profile& profile,
                                 vk::PipelineCache pipeline_cache, ComputePipelineKey compute_key_,
                                 const Shader::Info& info_, vk::ShaderModule module,
                                 SerializationSupport& sdata, bool preloading /*=false*/)
    : Pipeline{instance, scheduler, desc_heap, profile, pipeline_cache, true},
      compute_key{compute_key_} {
    auto& info = stages[int(Shader::SwStage::Compute)];
    info = &info_;
    const auto debug_str = GetDebugString();

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    vk::PipelineShaderStageCreateInfo shader_ci = {
        .pNext = instance.IsSubgroupSize64Supported() && NeedsWave64(stages) ? &subgroup_size_ci
                                                                             : nullptr,
        .stage = vk::ShaderStageFlagBits::eCompute,
        .module = module,
        .pName = "main",
    };

    u32 binding{};
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    for (size_t i = 0; i < info->buffers.size(); ++i) {
        // All buffer bindings use storage descriptors. No live guest sharp is needed here.
        bindings.push_back({
            .binding = binding++,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
    }
    for (const auto& image : info->images) {
        const u32 num_bindings = image.NumBindings(*info);
        bindings.push_back({
            .binding = binding,
            .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage
                                               : vk::DescriptorType::eSampledImage,
            .descriptorCount = num_bindings,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
        binding += num_bindings;
    }
    for (const auto& sampler : info->samplers) {
        bindings.push_back({
            .binding = binding++,
            .descriptorType = vk::DescriptorType::eSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
    }

    const vk::PushConstantRange push_constants = {
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(Shader::PushData),
    };

    const auto device = instance.GetDevice();
    const auto create = [&](bool push, vk::PipelineCache cache) {
        const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
            .flags = push ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                          : vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        auto [descriptor_result, descriptor_set] = device.createDescriptorSetLayoutUnique(desc_layout_ci);
        if (descriptor_result != vk::Result::eSuccess) {
            return descriptor_result;
        }
        const vk::DescriptorSetLayout set_layout = *descriptor_set;
        const vk::PipelineLayoutCreateInfo layout_ci = {
            .setLayoutCount = 1U,
            .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1U,
            .pPushConstantRanges = &push_constants,
        };
        auto [layout_result, layout] = device.createPipelineLayoutUnique(layout_ci);
        if (layout_result != vk::Result::eSuccess) {
            return layout_result;
        }
        const vk::ComputePipelineCreateInfo compute_ci = {.stage = shader_ci, .layout = *layout};
        auto [result, compiled] = device.createComputePipelineUnique(cache, compute_ci);
        if (result == vk::Result::eSuccess) {
            desc_layout = std::move(descriptor_set);
            pipeline_layout = std::move(layout);
            pipeline = std::move(compiled);
            uses_push_descriptors = push;
        }
        return result;
    };
    const bool push = binding < instance.MaxPushDescriptors();
    auto result = create(push, pipeline_cache);
    if (result == vk::Result::eErrorUnknown &&
        instance.GetDriverID() == vk::DriverId::eQualcommProprietary) {
        // The shader and bindings stay identical. Retry with the regular descriptor pool and
        // bypass the live driver's cache. Only drop the explicit wave size when it is redundant.
        const bool lane_sensitive = info->uses_lane_id || info->uses_group_ballot ||
                                    info->uses_group_shuffle || info->uses_group_quad;
        if (!lane_sensitive || instance.SubgroupSize() == 64) {
            shader_ci.pNext = nullptr;
        }
        result = create(false, {});
        LOG_WARNING(Render_Vulkan,
                    "Qualcomm compute retry: shader {:#x}, pipeline {:#x}, regular sets, result {}",
                    info->pgm_hash, compute_key.value, vk::to_string(result));
    }
    if (result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan,
                  "Compute shader {:#x} pipeline {:#x}, driver {}, {} bindings, wave64 {}, preload {}: {}",
                  info->pgm_hash, compute_key.value, vk::to_string(instance.GetDriverID()), binding,
                  shader_ci.pNext != nullptr, preloading, vk::to_string(result));
        ASSERT_MSG(preloading, "Failed to create compute pipeline for shader {:#x}: {}",
                   info->pgm_hash, vk::to_string(result));
        return;
    }
    SetObjectName(device, *pipeline_layout, "Compute PipelineLayout {}", debug_str);
    SetObjectName(device, *pipeline, "Compute Pipeline {}", debug_str);
}

ComputePipeline::~ComputePipeline() = default;

} // namespace Vulkan
