// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

namespace Shader::EldenGraphics {

// The caller guarantees a 1x1 fragment rate, one standard sample, and no
// custom sample locations. Both interpolators then evaluate the pixel center.
// Keep the original instructions (including demotes and coverage tests).
inline std::vector<std::uint32_t> CenterSampleInterpolation(
    std::span<const std::uint32_t> words) {
    if (words.size() < 5 || words[0] != spv::MagicNumber) {
        return {};
    }
    std::vector<std::uint32_t> centered;
    bool fragment = false;
    bool had_sample = false;
    std::size_t retained = 0;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16;
        const auto op = static_cast<spv::Op>(words[i] & 0xffff);
        if (count == 0 || count > words.size() - i) {
            return {};
        }
        bool remove = false;
        if (op == spv::Op::OpEntryPoint) {
            if (fragment || count < 4 ||
                words[i + 1] != static_cast<unsigned>(spv::ExecutionModel::Fragment)) {
                return {};
            }
            fragment = true;
        } else if (op == spv::Op::OpCapability) {
            if (count != 2) return {};
            const auto cap = static_cast<spv::Capability>(words[i + 1]);
            if ((cap >= spv::Capability::GroupNonUniform &&
                 cap <= spv::Capability::GroupNonUniformQuad) ||
                cap == spv::Capability::SubgroupBallotKHR ||
                cap == spv::Capability::SubgroupVoteKHR ||
                cap == spv::Capability::GroupNonUniformRotateKHR) {
                return {};
            }
            remove = cap == spv::Capability::SampleRateShading;
        } else if (op == spv::Op::OpDecorate || op == spv::Op::OpMemberDecorate) {
            const unsigned offset = op == spv::Op::OpDecorate ? 2 : 3;
            if (count <= offset) return {};
            const auto decoration = static_cast<spv::Decoration>(words[i + offset]);
            if (decoration == spv::Decoration::BuiltIn) {
                if (count != offset + 2) return {};
                switch (static_cast<spv::BuiltIn>(words[i + offset + 1])) {
                case spv::BuiltIn::SampleId:
                case spv::BuiltIn::SamplePosition:
                case spv::BuiltIn::SampleMask:
                case spv::BuiltIn::HelperInvocation:
                case spv::BuiltIn::BaryCoordSmoothSampleAMD:
                case spv::BuiltIn::BaryCoordNoPerspSampleAMD:
                    return {};
                default:
                    break;
                }
            }
            remove = decoration == spv::Decoration::Sample;
            had_sample |= remove;
        } else if (op == spv::Op::OpIsHelperInvocationEXT ||
                   (op == spv::Op::OpExtInst && count >= 5 &&
                    words[i + 4] == GLSLstd450InterpolateAtSample)) {
            return {};
        }
        if (remove) {
            if (centered.empty()) centered.reserve(words.size());
            centered.insert(centered.end(), words.begin() + retained, words.begin() + i);
            retained = i + count;
        }
        i += count;
    }
    if (!fragment || !had_sample) return {};
    centered.insert(centered.end(), words.begin() + retained, words.end());
    return centered;
}

} // namespace Shader::EldenGraphics
