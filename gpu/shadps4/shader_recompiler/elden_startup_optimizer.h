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
#include "shader_recompiler/elden_startup_integer.h"

namespace Shader::EldenStartup {

struct CleanupOptions {
    bool scalar_layout{};
    bool uniform_standard_layout{};
    bool local_size_id{};
};

enum class CleanupMode { Conservative, CanonicalInteger, ExpandedInteger, LegacySpirv };

struct CleanupResult {
    std::vector<std::uint32_t> words;
    std::string error;
    bool input_valid{};
    bool output_valid{};
    unsigned removed_caps{}, wide_products{}, integer_selects{}, expanded_products{}, bindings_before{}, bindings_after{};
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

inline unsigned DescriptorDeclarations(std::span<const std::uint32_t> words) {
    unsigned count=0;
    for(std::size_t i=5;i<words.size();) {
        const auto n=words[i]>>16;
        if(!n || n>words.size()-i)return 0;
        if((words[i]&65535)==71 && n==4 && words[i+2]==33)++count;
        i+=n;
    }
    return count;
}

// Some emitted modules keep unused 8/16/64-bit declarations after DCE.
// Use the SPIR-V grammar so a literal with the same word value as a
// type ID never prevents pruning, and a referenced type is always kept.
inline void PruneUnusedIntegerTypes(std::vector<std::uint32_t>& words) {
    if (words.size() < 5 || words[3] > words.size()) return;
    std::vector<bool> used(words[3]);
    spvtools::Context context(SPV_ENV_VULKAN_1_3);
    const auto mark_used = [](void* data, const spv_parsed_instruction_t* inst) {
        auto& used = *static_cast<std::vector<bool>*>(data);
        for (const auto& operand : std::span{inst->operands, inst->num_operands}) {
            switch (operand.type) {
            case SPV_OPERAND_TYPE_ID:
            case SPV_OPERAND_TYPE_TYPE_ID:
            case SPV_OPERAND_TYPE_MEMORY_SEMANTICS_ID:
            case SPV_OPERAND_TYPE_SCOPE_ID:
                if (const auto id = inst->words[operand.offset]; id < used.size()) used[id] = true;
                break;
            default:
                break;
            }
        }
        return SPV_SUCCESS;
    };
    if (spvBinaryParse(context.CContext(), &used, words.data(), words.size(),
                       nullptr, mark_used, nullptr) != SPV_SUCCESS) return;
    size_t output = 5;
    for (size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16;
        const bool unused_int = (words[i] & 65535) == 21 && count == 4 &&
                                words[i + 2] != 32 && !used[words[i + 1]];
        if (!unused_int) {
            if (output != i) std::copy_n(words.data() + i, count, words.data() + output);
            output += count;
        }
        i += count;
    }
    words.resize(output);
}

inline CleanupResult CleanModule(std::span<const std::uint32_t> input, CleanupOptions features={},
                                 CleanupMode mode=CleanupMode::Conservative, bool graphics=false, bool hot_ps=false) {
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

    const bool canonical=mode!=CleanupMode::Conservative;
    // Graphics stages are linked: keep all stage IO and descriptor bindings,
    // even when a particular stage does not locally consume a declaration.
    const bool remove_interfaces=canonical && !graphics;
    result.bindings_before=DescriptorDeclarations(input);
    IntegerRewrite rewrite;
    if(canonical) {
        rewrite=RewriteIntegerPaths(input,mode!=CleanupMode::CanonicalInteger,graphics);
        if(!rewrite.words.empty()) {
            if(!validator.Validate(rewrite.words.data(),rewrite.words.size(),validator_options))return result;
            result.wide_products=rewrite.wide_products;
            result.integer_selects=rewrite.integer_selects;
            result.expanded_products=rewrite.expanded_products;
            input=rewrite.words;
        }
    }
    spvtools::Optimizer optimizer(SPV_ENV_VULKAN_1_3);
    optimizer.SetMessageConsumer(diagnostic);
    // Do not change arithmetic precision, floating-point execution modes,
    // descriptor bindings, specialization constants or active interface.
    optimizer.RegisterPass(spvtools::CreateStripDebugInfoPass());
    optimizer.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass());
    // Interface membership in SPIR-V 1.4+ does not imply a memory access.
    // For the targeted compute, remove unused aliases even if their binding
    // numbers coincide with a live resource; leave the host layout unchanged.
    if(remove_interfaces) optimizer.RegisterPass(spvtools::CreateRemoveUnusedInterfaceVariablesPass());
    if (hot_ps && graphics && !canonical) {
        // No fast math, FP16 conversion or changes to rasterization.
        optimizer.RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass());
        optimizer.RegisterPass(spvtools::CreateRedundancyEliminationPass());
        optimizer.RegisterPass(spvtools::CreateDeadInsertElimPass());
    }
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(!remove_interfaces));
    optimizer.RegisterPass(spvtools::CreateEliminateDeadConstantPass());
    optimizer.RegisterPass(spvtools::CreateCompactIdsPass());
    spvtools::OptimizerOptions options;
    options.set_validator_options(validator_options);
    options.set_preserve_bindings(!remove_interfaces);
    options.set_preserve_spec_constants(true);
    if (!optimizer.Run(input.data(),input.size(),&result.words,options)) {
        result.words.clear();
        return result;
    }
    if (graphics && canonical) PruneUnusedIntegerTypes(result.words);
    if (!validator.Validate(result.words.data(),result.words.size(),validator_options)) {
        result.words.clear();
        return result;
    }
    // The old emitter declared these even for unused arithmetic types/images.
    // Try all only after DCE, and retain any still required by the module.
    // 49 (StorageImageExtendedFormats) and float-control modes are not candidates.
    constexpr std::array<std::uint32_t,10> candidates{11,22,39,43,44,50,4448,4433,55,56};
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
    if(mode==CleanupMode::LegacySpirv) {
        auto legacy=TrySpirv13(result.words,graphics);
        if(legacy.empty() || !validator.Validate(legacy.data(),legacy.size(),validator_options)) {
            result.words.clear();
            return result;
        }
        result.words=std::move(legacy);
    }
    result.bindings_after=DescriptorDeclarations(result.words);
    result.output_valid=validator.Validate(result.words.data(),result.words.size(),validator_options);
    if (!result.output_valid) result.words.clear();
    return result;
}
} // namespace Shader::EldenStartup
