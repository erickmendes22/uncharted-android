// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>
#include <span>

#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_descriptor_recording.h"

#include <boost/container/small_vector.hpp>

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Vulkan {

/// g2-arm64: whether the pipeline must run with 64-wide subgroups (GCN's wave64). Only shaders
/// that see other lanes (lane id, shuffles/swizzles/readlane, ballots) depend on it; for the rest
/// the driver picks (Adreno: 128-wide waves for fragment shaders, else they ran half-wide).
/// Measured neutral on the G2 (U1 water room, 2026-10-19): off unless BB_SUBGROUP_AUTO=1.
inline bool NeedsWave64(std::span<const Shader::Info* const> infos) {
    static const bool all = [] {
        const char* env = std::getenv("BB_SUBGROUP_AUTO");
        return !(env && env[0] == '1');
    }();
    if (all) {
        return true;
    }
    for (const auto* info : infos) {
        if (info && (info->uses_lane_id || info->uses_group_shuffle || info->uses_group_ballot)) {
            return true;
        }
    }
    return false;
}

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

constexpr bool FitsPushDescriptorSet(u32 descriptors, u32 limit) {
    return limit > 0 && descriptors <= limit;
}

inline bool UsePushDescriptors(u32 descriptors, u32 limit) {
    static const bool disabled = std::getenv("BB_NO_PUSH_DESCRIPTORS") != nullptr;
    return !disabled && FitsPushDescriptorSet(descriptors, limit);
}

inline bool PreferEldenPushRecovery() {
    static const bool enabled = [] {
        const char* setting = std::getenv("BB_ELDEN_PUSH_RECOVERY");
        return !setting || setting[0] != '0';
    }();
    return enabled;
}

class Instance;
class Scheduler;
class DescriptorHeap;

class Pipeline {
public:
    Pipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
             bool is_compute = false);
    virtual ~Pipeline();

    vk::Pipeline Handle() const noexcept {
        return *pipeline;
    }

    vk::PipelineLayout GetLayout() const noexcept {
        return *pipeline_layout;
    }

    auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        if (is_compute) {
            return std::span{stages.cend() - 1, stages.cend()};
        } else {
            return std::span{stages.cbegin(), stages.cend() - 1};
        }
    }

    const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    bool IsCompute() const {
        return is_compute;
    }

    bool HasDenseTemplate() const { return !dense_runs.empty(); }
    void BindDense(std::span<const vk::DescriptorBufferInfo> buffers,
                   std::span<const vk::DescriptorImageInfo> images,
                   const Shader::PushData& push_data) const;

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    void BindResources(DescriptorWrites& set_writes, const Shader::PushData& push_data) const;

protected:
    [[nodiscard]] std::string GetDebugString() const;
    void CreatePushTemplate(std::span<const vk::DescriptorSetLayoutBinding> bindings);

    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniqueDescriptorUpdateTemplate push_template;
    std::vector<vk::DescriptorType> push_template_types;
    std::vector<DescriptorRecording::DenseRun> dense_runs;
    size_t dense_buffers{};
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    bool uses_push_descriptors{};
    bool is_compute;
};

} // namespace Vulkan
