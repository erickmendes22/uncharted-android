// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <spirv-tools/libspirv.hpp>
#include <spirv-tools/optimizer.hpp>

namespace Shader::EldenStartup {

struct CleanupOptions {
    bool scalar_layout{};
    bool uniform_standard_layout{};
    bool local_size_id{};
};

struct CleanupResult {
    std::vector<std::uint32_t> words;
    std::string error;
    bool input_valid{};
    bool output_valid{};
    unsigned removed_caps{};
};

// Capabilities are declarations, not executable instructions. Never remove
// one unless the Khronos Vulkan validator accepts the complete resulting module.
inline bool RemoveCapability(std::vector<std::uint32_t>& words, std::uint32_t cap) {
    if (words.size() < 5 || words[0] != 0x07230203u) return false;
    for (std::size_t i=5;i<words.size();) {
        const auto count=words[i]>>16;
        if (!count || count>words.size()-i) return false;
        if ((words[i]&0xffffu)==17 && count==2 && words[i+1]==cap) {
            words.erase(words.begin()+i,words.begin()+i+2);
            return true;
        }
        i+=count;
    }
    return false;
}

inline CleanupResult CleanModule(std::span<const std::uint32_t> input, CleanupOptions features={}) {
    CleanupResult result;
    if (input.size()<5 || input[0]!=0x07230203u) {
        result.error="invalid SPIR-V header";
        return result;
    }
    spvtools::ValidatorOptions validator_options;
    validator_options.SetScalarBlockLayout(features.scalar_layout);
    validator_options.SetUniformBufferStandardLayout(features.uniform_standard_layout);
    validator_options.SetAllowLocalSizeId(features.local_size_id);
    spvtools::SpirvTools validator(SPV_ENV_VULKAN_1_3);
    bool report=true;
    const auto diagnostic=[&](spv_message_level_t, const char*, const spv_position_t& pos, const char* msg) {
        if (report && result.error.empty()) {
            result.error=std::to_string(pos.index)+": "+std::string(msg?msg:"unknown error").substr(0,480);
            std::replace(result.error.begin(),result.error.end(),'\n',' ');
            std::replace(result.error.begin(),result.error.end(),'\r',' ');
        }
    };
    validator.SetMessageConsumer(diagnostic);
    result.input_valid=validator.Validate(input.data(),input.size(),validator_options);
    if (!result.input_valid) return result;

    spvtools::Optimizer optimizer(SPV_ENV_VULKAN_1_3);
    optimizer.SetMessageConsumer(diagnostic);
    // Do not change arithmetic precision, floating-point execution modes,
    // descriptor bindings, specialization constants or active interface.
    optimizer.RegisterPass(spvtools::CreateStripDebugInfoPass());
    optimizer.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass());
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(true));
    optimizer.RegisterPass(spvtools::CreateEliminateDeadConstantPass());
    optimizer.RegisterPass(spvtools::CreateCompactIdsPass());
    spvtools::OptimizerOptions options;
    options.set_validator_options(validator_options);
    options.set_preserve_bindings(true);
    options.set_preserve_spec_constants(true);
    if (!optimizer.Run(input.data(),input.size(),&result.words,options)) {
        result.words.clear();
        return result;
    }
    if (!validator.Validate(result.words.data(),result.words.size(),validator_options)) {
        result.words.clear();
        return result;
    }
    // The old emitter declared these even for unused arithmetic types/images.
    // Try all only after DCE, and retain any still required by the module.
    // 49 (StorageImageExtendedFormats) and float-control modes are not candidates.
    constexpr std::array<std::uint32_t,8> candidates{11,22,39,43,44,50,4448,4433};
    report=false;
    bool changed=true;
    while(changed) {
        changed=false;
        for (auto cap:candidates) {
            auto trial=result.words;
            if (RemoveCapability(trial,cap) &&
                validator.Validate(trial.data(),trial.size(),validator_options)) {
                result.words=std::move(trial);
                ++result.removed_caps;
                changed=true;
            }
        }
    }
    report=true;
    result.output_valid=validator.Validate(result.words.data(),result.words.size(),validator_options);
    if (!result.output_valid) result.words.clear();
    return result;
}
} // namespace Shader::EldenStartup
