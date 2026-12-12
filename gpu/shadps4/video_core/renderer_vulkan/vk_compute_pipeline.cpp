// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <boost/container/small_vector.hpp>
#include "shader_recompiler/elden_compute_format.h"
#include "shader_recompiler/elden_startup_capture.h"
#ifdef BB_ELDEN_SPIRV_TOOLS
#include "shader_recompiler/elden_startup_optimizer.h"
#endif

#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

ComputePipeline::ComputePipeline(const Instance& instance, Scheduler& scheduler,
                                 DescriptorHeap& desc_heap, const Shader::Profile& profile,
                                 vk::PipelineCache pipeline_cache, ComputePipelineKey compute_key_,
                                 const Shader::Info& info_, vk::ShaderModule module,
                                 SerializationSupport& sdata, bool preloading,
                                 std::span<const u32> startup_words)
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
    const auto create = [&](bool push, vk::PipelineCache cache, vk::PipelineCreateFlags flags = {}) {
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
        const vk::ComputePipelineCreateInfo compute_ci = {.flags = flags, .stage = shader_ci, .layout = *layout};
        auto [result, compiled] = device.createComputePipelineUnique(cache, compute_ci);
        if (result == vk::Result::eSuccess) {
            desc_layout = std::move(descriptor_set);
            pipeline_layout = std::move(layout);
            pipeline = std::move(compiled);
            uses_push_descriptors = push;
        }
        return result;
    };
    const bool push = UsePushDescriptors(binding, instance.MaxPushDescriptors());
    const bool qualcomm = instance.GetDriverID() == vk::DriverId::eQualcommProprietary;
    const bool canonical_push_first = qualcomm && push && !startup_words.empty() &&
                                      PreferEldenPushRecovery();
    const auto* initial_subgroup = shader_ci.pNext;
    auto result = create(push, pipeline_cache);
    const auto relax_redundant_subgroup = [&] {
        const bool lane_sensitive = info->uses_lane_id || info->uses_group_ballot ||
                                    info->uses_group_shuffle || info->uses_group_quad;
        if (!lane_sensitive || instance.SubgroupSize() == 64) {
            shader_ci.pNext = nullptr;
        }
    };
    const auto regular_fallback = [&] {
        // Keep the original shader for this retry and bypass the native cache.
        relax_redundant_subgroup();
        result = create(false, {});
        LOG_WARNING(Render_Vulkan,
                    "Qualcomm compute retry: shader {:#x}, pipeline {:#x}, regular sets, result {}",
                    info->pgm_hash, compute_key.value, vk::to_string(result));
    };
    if (result == vk::Result::eErrorUnknown && qualcomm && !canonical_push_first) {
        regular_fallback();
    }
    if (result == vk::Result::eErrorUnknown && qualcomm && !startup_words.empty()) {
        // Recover any original Elden compute, not only the first failing hash.
        // Original compilation remains the fast path.
        std::printf("Elden compute recovery: shader=%08x pipeline=%llx words=%zu preload=%u buffers=%zu images=%zu\n",
                    u32(info->pgm_hash), (unsigned long long)compute_key.value, startup_words.size(),
                    unsigned(preloading), info->buffers.size(), info->images.size());
        if (!preloading) {
            for (const auto& desc : info->images) {
                const auto sharp=desc.GetSharp(*info);
                std::printf("Elden compute resource: shader=%08x data=%u number=%u written=%u atomic=%u table=%u\n",
                            u32(info->pgm_hash), unsigned(sharp.GetDataFmt()), unsigned(sharp.GetNumberFmt()),
                            unsigned(desc.is_written), unsigned(desc.is_atomic), unsigned(desc.table_count));
            }
        }
        // Retry an actually different, validated module rather than just a
        // different layout around the same failing compiler input.
        vk::UniqueShaderModule cleaned_module;
#ifdef BB_ELDEN_SPIRV_TOOLS
        using Mode=Shader::EldenStartup::CleanupMode;
        const Shader::EldenStartup::CleanupOptions cleanup_features{
            instance.IsScalarBlockLayoutEnabled(), instance.IsUniformBufferStandardLayoutEnabled(),
            instance.IsMaintenance4Enabled()};
        const std::array modes{Mode::CanonicalInteger,Mode::ExpandedInteger,Mode::LegacySpirv};
        const char* names[]={"integer canonical","integer expanded","SPIR-V 1.3"};
        for (unsigned i=0;i<modes.size() && result==vk::Result::eErrorUnknown;++i) {
            const auto variant=Shader::EldenStartup::CleanModule(startup_words,cleanup_features,modes[i]);
            std::printf("Elden startup %s: valid=%u words=%zu bindings=%u->%u wide=%u selects=%u expanded=%u caps removed=%u %s\n",
                        names[i],unsigned(variant.output_valid),variant.words.size(),variant.bindings_before,
                        variant.bindings_after,variant.wide_products,variant.integer_selects,
                        variant.expanded_products,variant.removed_caps,variant.error.c_str());
            if(!variant.output_valid || variant.bindings_before != variant.bindings_after ||
               variant.words.empty() ||
               std::ranges::equal(startup_words,variant.words))continue;
            const vk::ShaderModuleCreateInfo ci{.codeSize=variant.words.size()*sizeof(u32),
                                               .pCode=variant.words.data()};
            auto [module_result,candidate]=device.createShaderModuleUnique(ci);
            if(module_result!=vk::Result::eSuccess) {
                std::printf("Elden startup %s module rejected: %s\n",names[i],vk::to_string(module_result).c_str());
                continue;
            }
            shader_ci.module=*candidate;
            if (canonical_push_first) {
                shader_ci.pNext = initial_subgroup;
                result = create(true, pipeline_cache);
                std::printf("Elden startup %s push pipeline: %s\n", names[i],
                            vk::to_string(result).c_str());
            }
            if (result == vk::Result::eErrorUnknown) {
                relax_redundant_subgroup();
                result = create(false, {});
                std::printf("Elden startup %s pipeline: %s\n", names[i], vk::to_string(result).c_str());
            }
            if(result==vk::Result::eErrorUnknown) {
                result=create(false,{},vk::PipelineCreateFlagBits::eDisableOptimization);
                std::printf("Elden startup %s no-opt pipeline: %s\n",names[i],vk::to_string(result).c_str());
            }
            shader_ci.module=module;
        }
        // Preserve the older conservative retry for other permutations only if
        // the new exact integer paths do not compile.
        if(result==vk::Result::eErrorUnknown) {
        const auto cleanup = Shader::EldenStartup::CleanModule(startup_words,cleanup_features);
        std::printf("Elden startup cleanup: valid input=%u output=%u words=%zu->%zu capabilities removed=%u %s\n",
                    unsigned(cleanup.input_valid), unsigned(cleanup.output_valid),
                    startup_words.size(), cleanup.words.size(), cleanup.removed_caps,
                    cleanup.error.c_str());
        if (cleanup.output_valid && !cleanup.words.empty() &&
            !std::ranges::equal(startup_words, cleanup.words)) {
            const vk::ShaderModuleCreateInfo ci{.codeSize=cleanup.words.size()*sizeof(u32),
                                               .pCode=cleanup.words.data()};
            auto [module_result, candidate] = device.createShaderModuleUnique(ci);
            if (module_result == vk::Result::eSuccess) {
                cleaned_module=std::move(candidate);
                shader_ci.module=*cleaned_module;
                result=create(false,{});
                std::printf("Elden startup retry: cleaned module, regular sets, result %s\n",
                            vk::to_string(result).c_str());
                if (result == vk::Result::eErrorUnknown) {
                    result=create(false,{},vk::PipelineCreateFlagBits::eDisableOptimization);
                    std::printf("Elden startup retry: cleaned module, driver optimization disabled, result %s\n",
                                vk::to_string(result).c_str());
                }
            } else {
                std::printf("Elden startup cleaned shader module rejected: %s\n",
                            vk::to_string(module_result).c_str());
            }
        }
        }
#endif
        if (result == vk::Result::eErrorUnknown && canonical_push_first) {
            shader_ci.module = module;
            regular_fallback();
        }
        if (result == vk::Result::eErrorUnknown) {
            shader_ci.module=module;
            result=create(false,{},vk::PipelineCreateFlagBits::eDisableOptimization);
            std::printf("Elden startup retry: original module, driver optimization disabled, result %s\n",
                        vk::to_string(result).c_str());
        }
        if (result != vk::Result::eSuccess && !preloading) {
            // One bounded capture only on final failure; no per-dispatch log growth.
            static std::atomic<bool> captured{false};
            if (!captured.exchange(true,std::memory_order_relaxed)) {
                const auto encoded=Shader::EldenStartup::EncodeFailureModule(startup_words);
                std::printf("Elden startup SPV capture: words=%zu base64_chars=%zu buffers=%zu images=%zu shader=%08x pipeline=%llx\n",
                            startup_words.size(),encoded.size(),info->buffers.size(),info->images.size(),
                            u32(info->pgm_hash),(unsigned long long)compute_key.value);
                if(encoded.empty())
                    std::printf("Elden compute capture omitted: module exceeds bounded capture or invalid header\n");
                if (!encoded.empty()) {
                    constexpr size_t chunk=384;
                    const auto parts=(encoded.size()+chunk-1)/chunk;
                    for (size_t i=0;i<parts;++i) {
                        const auto n=std::min(chunk,encoded.size()-i*chunk);
                        std::printf("Elden startup SPV %zu/%zu %.*s\n",i+1,parts,int(n),encoded.data()+i*chunk);
                    }
                }
                std::fflush(stdout);
            }
        }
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
    CreatePushTemplate(bindings);
    SetObjectName(device, *pipeline_layout, "Compute PipelineLayout {}", debug_str);
    SetObjectName(device, *pipeline, "Compute Pipeline {}", debug_str);
}

ComputePipeline::~ComputePipeline() = default;

} // namespace Vulkan
