// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cassert>
#include <cstdio>
#include "shader_recompiler/backend/spirv/distance_outputs.h"

using namespace Shader::Backend::SPIRV;

constexpr auto mixed = PackDistanceOutputs(0x91, 0x6e, 8, 8, 8);
static_assert(mixed.clip == 0x91 && mixed.cull == 0x6e);
static_assert(PackedDistanceIndex(mixed.clip, 7) == 2);
static_assert(PackedDistanceIndex(mixed.cull, 6) == 4);

constexpr auto cull_limited = PackDistanceOutputs(0x0f, 0xf0, 8, 1, 8);
static_assert(cull_limited.clip == 0x0f && cull_limited.cull == 0x10);

constexpr auto combined_limited = PackDistanceOutputs(0x7f, 0xf0, 8, 8, 8);
static_assert(combined_limited.clip == 0x7f && combined_limited.cull == 0x10);

constexpr auto cull_unavailable = PackDistanceOutputs(0x84, 0x22, 8, 0, 8);
static_assert(cull_unavailable.clip == 0x84 && cull_unavailable.cull == 0);

int main(int argc, char** argv) {
    assert(argc == 2);
    Sirit::Module module{0x00010500};
    module.AddCapability(spv::Capability::Shader);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const auto f32 = module.TypeFloat(32);
    const auto u32_type = module.TypeUInt(32);
    const auto zero = module.Constant(f32, 0.0f);
    const auto one = module.Constant(f32, 1.0f);
    const auto clip = DefineDistanceOutput(module, f32, u32_type, zero, mixed.clip,
                                           spv::BuiltIn::ClipDistance);
    const auto cull = DefineDistanceOutput(module, f32, u32_type, zero, mixed.cull,
                                           spv::BuiltIn::CullDistance);
    const auto vec4 = module.TypeVector(f32, 4);
    const auto position = module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Output, vec4), spv::StorageClass::Output);
    module.Decorate(position, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
    const auto function = module.TypeFunction(module.TypeVoid());
    const auto entry =
        module.OpFunction(module.TypeVoid(), spv::FunctionControlMask::MaskNone, function);
    module.AddLabel();
    module.OpStore(position, module.ConstantComposite(vec4, zero, zero, zero, one));
    const auto ptr = module.TypePointer(spv::StorageClass::Output, f32);
    for (const auto& [id, mask] : {std::pair{clip, mixed.clip}, std::pair{cull, mixed.cull}}) {
        for (u32 guest = 0; guest < 8; ++guest) {
            if (mask & (1u << guest)) {
                const auto index = module.Constant(u32_type, PackedDistanceIndex(mask, guest));
                module.OpStore(module.OpAccessChain(ptr, id, index),
                               module.Constant(f32, static_cast<float>(guest)));
            }
        }
    }
    module.OpReturn();
    module.OpFunctionEnd();
    const std::array interfaces{position, clip, cull};
    module.AddEntryPoint(spv::ExecutionModel::Vertex, entry, "main", interfaces);

    const auto words = module.Assemble();
    auto file = std::fopen(argv[1], "wb");
    assert(file);
    assert(std::fwrite(words.data(), sizeof(u32), words.size(), file) == words.size());
    assert(std::fclose(file) == 0);
}
