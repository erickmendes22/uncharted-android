// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <utility>
#include <boost/container/small_vector.hpp>

#include "bbport_settings.h"
#include "common/assert.h"
#include "shader_recompiler/backend/spirv/emit_spirv_discard_frag.h"
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/elden_center_sample.h"
#include "shader_recompiler/elden_spirv_diagnostics.h"
#include "shader_recompiler/elden_fragment_rate.h"
#include "shader_recompiler/elden_graphics_recovery.h"
#include "shader_recompiler/elden_startup_capture.h"
#ifdef BB_ELDEN_SPIRV_TOOLS
#include "shader_recompiler/elden_startup_optimizer.h"
#include "elden211.h"
#endif
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

using Shader::Backend::SPIRV::AuxShaderType;

static constexpr std::array LogicalStageToStageBit = {
    vk::ShaderStageFlagBits::eFragment,
    vk::ShaderStageFlagBits::eTessellationControl,
    vk::ShaderStageFlagBits::eTessellationEvaluation,
    vk::ShaderStageFlagBits::eVertex,
    vk::ShaderStageFlagBits::eGeometry,
    vk::ShaderStageFlagBits::eCompute,
};

GraphicsPipeline::GraphicsPipeline(
    const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
    const Shader::Profile& profile, const GraphicsPipelineKey& key_,
    vk::PipelineCache pipeline_cache, std::span<const Shader::Info*, MaxShaderStages> infos,
    std::span<const Shader::RuntimeInfo, MaxShaderStages> runtime_infos,
    std::optional<const Shader::Gcn::FetchShaderData> fetch_shader_,
    std::span<const vk::ShaderModule> modules, SerializationSupport& sdata, bool preloading,
    const EldenModules& elden_modules)
    : Pipeline{instance, scheduler, desc_heap, profile, pipeline_cache}, key{key_},
      omit_elden_fragment{sdata.omit_elden_fragment},
      fetch_shader{std::move(fetch_shader_)} {
    const vk::Device device = instance.GetDevice();
    std::ranges::copy(infos, stages.begin());
    const auto descriptor_bindings = BuildDescSetLayout(preloading);
    const auto debug_str = GetDebugString();

    const vk::PushConstantRange push_constants = {
        .stageFlags = AllGraphicsStageBits,
        .offset = 0,
        .size = sizeof(Shader::PushData),
    };

    const vk::DescriptorSetLayout set_layout = *desc_layout;
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = 1U,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    };
    auto [layout_result, layout] = instance.GetDevice().createPipelineLayoutUnique(layout_info);
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create graphics pipeline layout: {}", vk::to_string(layout_result));
    pipeline_layout = std::move(layout);
    // Create the push template only after the final descriptor layout is selected.

    if (!preloading) {
        VertexInputs<AmdGpu::Buffer> guest_buffers;
        if (!instance.IsVertexInputDynamicState()) {
            const auto& vs_info = runtime_infos[u32(Shader::SwStage::Vertex)].sw.vs;
            GetVertexInputs(sdata.vertex_attributes, sdata.vertex_bindings, sdata.divisors,
                            guest_buffers, vs_info.step_rate_0, vs_info.step_rate_1);
        }
    }

    const vk::PipelineVertexInputDivisorStateCreateInfo divisor_state = {
        .vertexBindingDivisorCount = static_cast<u32>(sdata.divisors.size()),
        .pVertexBindingDivisors = sdata.divisors.data(),
    };

    const vk::PipelineVertexInputStateCreateInfo vertex_input_info = {
        .pNext = sdata.divisors.empty() ? nullptr : &divisor_state,
        .vertexBindingDescriptionCount = static_cast<u32>(sdata.vertex_bindings.size()),
        .pVertexBindingDescriptions = sdata.vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(sdata.vertex_attributes.size()),
        .pVertexAttributeDescriptions = sdata.vertex_attributes.data(),
    };

    const auto topology = LiverpoolToVK::PrimitiveType(key.prim_type);
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly = {
        .topology = topology,
    };

    const bool is_rect_list = key.prim_type == AmdGpu::PrimitiveType::RectList;
    const bool is_quad_list = key.prim_type == AmdGpu::PrimitiveType::QuadList;
    // A depth draw can keep PS input registers from a preceding draw. The
    // synthesized stages must not import locations that the VS never exports.
    // Regenerate position-only stages even when an old cache contains the pair.
    const bool position_only_aux = !infos[u32(Shader::SwStage::Fragment)] &&
                                   !profile.needs_clip_distance_emulation;
    const vk::PipelineTessellationStateCreateInfo tessellation_state = {
        .patchControlPoints = is_rect_list ? 3U : (is_quad_list ? 4U : key.patch_control_points),
    };

    vk::StructureChain raster_chain = {
        vk::PipelineRasterizationStateCreateInfo{
            .depthClampEnable = key.depth_clamp_enable &&
                                (!key.depth_clip_enable || instance.IsDepthClipEnableSupported()),
            .rasterizerDiscardEnable = false,
            .polygonMode = LiverpoolToVK::PolygonMode(key.polygon_mode),
            .lineWidth = 1.0f,
        },
        vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT{
            .provokingVertexMode = key.provoking_vtx_last == AmdGpu::ProvokingVtxLast::First
                                       ? vk::ProvokingVertexModeEXT::eFirstVertex
                                       : vk::ProvokingVertexModeEXT::eLastVertex,
        },
        vk::PipelineRasterizationDepthClipStateCreateInfoEXT{
            .depthClipEnable = key.depth_clip_enable,
        },
    };

    if (!instance.IsProvokingVertexSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT>();
    }
    if (!instance.IsDepthClipEnableSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationDepthClipStateCreateInfoEXT>();
    }

    if (!preloading) {
        const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
        // g2-arm64 experiment: BB_NO_SAMPLE_SHADING=1 never enables sample shading.
        static const bool no_sample_shading = std::getenv("BB_NO_SAMPLE_SHADING") != nullptr;
        const bool sample_shading =
            (fs_info.addr_flags.persp_sample_ena || fs_info.addr_flags.linear_sample_ena) &&
            !no_sample_shading && !sdata.uses_elden_vrs && !sdata.omit_elden_fragment;
        sdata.multisampling = {
            .rasterizationSamples = LiverpoolToVK::NumSamples(
                key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts()),
            .sampleShadingEnable = sample_shading,
        };
        if (std::getenv("BB_DUMP_AUX")) {
            const auto* ps = infos[u32(Shader::SwStage::Fragment)];
            std::printf("Pipeline ps %08x: samples %u sample shading %d (persp %u linear %u)\n",
                        ps ? u32(ps->pgm_hash) : 0u, u32(key.num_samples), int(sample_shading),
                        u32(fs_info.addr_flags.persp_sample_ena),
                        u32(fs_info.addr_flags.linear_sample_ena));
        }
    }

    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control = {
        .negativeOneToOne = key.clip_space == AmdGpu::ClipSpace::MinusWToW,
    };

    const vk::PipelineViewportStateCreateInfo viewport_info = {
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };

    boost::container::static_vector<vk::DynamicState, 32> dynamic_states = {
        vk::DynamicState::eViewportWithCount,  vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eBlendConstants,     vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::eDepthBias,
        vk::DynamicState::eStencilTestEnable,  vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilOp,          vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,          vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,          vk::DynamicState::ePrimitiveRestartEnable,
    };

    if (instance.IsDepthBoundsSupported()) {
        dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
        dynamic_states.push_back(vk::DynamicState::eDepthBounds);
    }
    if (instance.IsDynamicColorWriteMaskSupported()) {
        dynamic_states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    if (instance.IsVertexInputDynamicState()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputEXT);
    } else if (!sdata.vertex_bindings.empty()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputBindingStride);
    }

    const vk::PipelineDynamicStateCreateInfo dynamic_info = {
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages>
        shader_stages;
    auto stage = u32(Shader::SwStage::Vertex);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::Geometry);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eGeometry,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::TessellationControl);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        const auto type = is_quad_list ? AuxShaderType::QuadListTCS : AuxShaderType::RectListTCS;
        if (!preloading || position_only_aux) {
            const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
            sdata.tcs =
                Shader::Backend::SPIRV::EmitAuxilaryTessShader(type, fs_info, position_only_aux);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = CompileSPV(sdata.tcs, instance.GetDevice()),
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::TessellationEval);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        if (!preloading || position_only_aux) {
            const auto& fs_info = runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
            sdata.tes = Shader::Backend::SPIRV::EmitAuxilaryTessShader(
                AuxShaderType::PassthroughTES, fs_info, position_only_aux);
            // g2-arm64 diagnosis: BB_DUMP_AUX=<dir>: the generated quad/rect list TCS and TES
            // of each pipeline, named by its pixel shader.
            if (const char* dir = std::getenv("BB_DUMP_AUX")) {
                const auto* ps = infos[u32(Shader::SwStage::Fragment)];
                const u64 ps_hash = ps ? ps->pgm_hash : 0;
                for (const auto& [name, code] :
                     {std::pair{"tcs", &sdata.tcs}, std::pair{"tes", &sdata.tes}}) {
                    const std::string path =
                        fmt::format("{}/aux_{}_ps{:08x}.spv", dir, name, u32(ps_hash));
                    if (FILE* f = std::fopen(path.c_str(), "wb")) {
                        std::fwrite(code->data(), sizeof(u32), code->size(), f);
                        std::fclose(f);
                    }
                }
            }
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = CompileSPV(sdata.tes, instance.GetDevice()),
            .pName = "main",
        });
    }
    stage = u32(Shader::SwStage::Fragment);
    if (infos[stage]) {
        // Keep descriptor layout and binding numbers of later stages unchanged.
        if (!sdata.omit_elden_fragment) {
            shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment,
                .module = modules[stage],
                .pName = "main",
            });
        } else {
            static std::atomic<unsigned> reports{};
            if (reports.fetch_add(1, std::memory_order_relaxed) < 32)
                std::printf("Elden depth: elided PS %08x (compiled module proof)\n", u32(infos[stage]->pgm_hash));
        }
    } else if (runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs.clip_distance_emulation) {
        if (!preloading) {
            const auto& vs = runtime_infos[static_cast<u32>(Shader::SwStage::Vertex)].hw.vs;

            sdata.fragment = Shader::Backend::SPIRV::EmitDiscardFragmentShader(vs.outputs);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = CompileSPV(sdata.fragment, instance.GetDevice()),
            .pName = "main",
        });
    }

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    const auto stage_index = [](vk::ShaderStageFlagBits bit) {
        return static_cast<size_t>(std::ranges::find(LogicalStageToStageBit, bit) -
                                   LogicalStageToStageBit.begin());
    };
    const auto words_for = [&](vk::ShaderStageFlagBits bit) -> std::span<const u32> {
        const auto i = stage_index(bit);
        if (i < infos.size() && infos[i]) return elden_modules[i].words;
        if (bit == vk::ShaderStageFlagBits::eTessellationControl) return sdata.tcs;
        if (bit == vk::ShaderStageFlagBits::eTessellationEvaluation) return sdata.tes;
        if (bit == vk::ShaderStageFlagBits::eFragment) return sdata.fragment;
        return {};
    };
    const bool elden = BbSettings::Get().elden_ring;
    static const bool choose_native_wave = [] {
        const char* option = std::getenv("BB_ELDEN_NATIVE_SUBGROUP");
        return !option || option[0] != '0';
    }();
    const bool wave64 = NeedsWave64(stages);
    for (auto& stage : shader_stages) {
        if (!wave64 || !instance.IsSubgroupSize64Supported(stage.stage)) {
            continue;
        }
        const auto i = stage_index(stage.stage);
        const bool lane_independent = i < infos.size() && infos[i]
                                          ? elden_modules[i].lane_independent
                                          : Shader::EldenGraphics::MayDropWave64(words_for(stage.stage), 0);
        if (!elden || !choose_native_wave || (!lane_independent && instance.SubgroupSize() != 64)) {
            stage.pNext = &subgroup_size_ci;
        }
    }

    const auto depth_format =
        instance.GetDepthAttachmentFormat(LiverpoolToVK::DepthFormat(key.z_format, key.stencil_format));
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats;
    for (s32 i = 0; i < key.num_color_attachments; ++i) {
        const auto& col_buf = key.color_buffers[i];
        const auto format = LiverpoolToVK::SurfaceFormat(col_buf.data_format, col_buf.num_format);
        const auto color_format =
            instance.GetSupportedFormat(format, vk::FormatFeatureFlagBits2::eColorAttachment);
        if (!instance.IsFormatSupported(color_format,
                                        vk::FormatFeatureFlagBits2::eColorAttachment)) {
            LOG_WARNING(Render_Vulkan,
                        "color buffer format {} does not support COLOR_ATTACHMENT_BIT",
                        vk::to_string(color_format));
        }
        color_formats[i] = color_format;
    }

    std::array<vk::SampleCountFlagBits, AmdGpu::NUM_COLOR_BUFFERS> color_samples;
    std::ranges::transform(key.color_samples, color_samples.begin(), [&instance](u8 num_samples) {
        return num_samples ? LiverpoolToVK::NumSamples(num_samples, instance.GetColorSampleCounts())
                           : vk::SampleCountFlagBits::e1;
    });
    const vk::AttachmentSampleCountInfoAMD mixed_samples = {
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = color_samples.data(),
        .depthStencilAttachmentSamples =
            LiverpoolToVK::NumSamples(key.depth_samples, instance.GetDepthSampleCounts()),
    };

    const vk::PipelineRenderingCreateInfo pipeline_rendering_ci = {
        .pNext = instance.IsMixedDepthSamplesSupported() ? &mixed_samples : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = key.z_format != AmdGpu::DepthBuffer::ZFormat::Invalid
                                     ? depth_format
                                     : vk::Format::eUndefined,
        .stencilAttachmentFormat = key.stencil_format != AmdGpu::DepthBuffer::StencilFormat::Invalid
                                       ? depth_format
                                       : vk::Format::eUndefined,
    };

    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> attachments;
    for (u32 i = 0; i < key.num_color_attachments; i++) {
        const auto& control = key.blend_controls[i];

        const auto src_color = LiverpoolToVK::BlendFactor(control.color_src_factor);
        const auto dst_color = LiverpoolToVK::BlendFactor(control.color_dst_factor);
        const auto color_blend = LiverpoolToVK::BlendOp(control.color_func);

        const auto src_alpha = control.separate_alpha_blend
                                   ? LiverpoolToVK::BlendFactor(control.alpha_src_factor)
                                   : src_color;
        const auto dst_alpha = control.separate_alpha_blend
                                   ? LiverpoolToVK::BlendFactor(control.alpha_dst_factor)
                                   : dst_color;
        const auto alpha_blend =
            control.separate_alpha_blend ? LiverpoolToVK::BlendOp(control.alpha_func) : color_blend;

        // Vulkan ignores blend factors for min/max, but a factor that zeroes one operand
        // makes the operation collapse to a plain selection: min(s, 0) is 0 and max(s, 0)
        // is s for normalized alpha. Rewrite those to the equivalent add so the result is
        // exact instead of leaving the other operand to survive.
        auto eff_src_alpha = src_alpha;
        auto eff_dst_alpha = dst_alpha;
        auto eff_alpha_blend = alpha_blend;
        if (alpha_blend == vk::BlendOp::eMin || alpha_blend == vk::BlendOp::eMax) {
            const bool takes_max = alpha_blend == vk::BlendOp::eMax;
            if (src_alpha == vk::BlendFactor::eOne && dst_alpha == vk::BlendFactor::eZero) {
                eff_alpha_blend = vk::BlendOp::eAdd;
                eff_src_alpha = takes_max ? vk::BlendFactor::eOne : vk::BlendFactor::eZero;
                eff_dst_alpha = vk::BlendFactor::eZero;
            } else if (src_alpha == vk::BlendFactor::eZero && dst_alpha == vk::BlendFactor::eOne) {
                eff_alpha_blend = vk::BlendOp::eAdd;
                eff_src_alpha = vk::BlendFactor::eZero;
                eff_dst_alpha = takes_max ? vk::BlendFactor::eOne : vk::BlendFactor::eZero;
            }
        }

        const auto color_scaled_min_max =
            (color_blend == vk::BlendOp::eMin || color_blend == vk::BlendOp::eMax) &&
            (src_color != vk::BlendFactor::eOne || dst_color != vk::BlendFactor::eOne) &&
            !key.color_buffers[i].blend_self_scale;
        const auto alpha_scaled_min_max =
            (eff_alpha_blend == vk::BlendOp::eMin || eff_alpha_blend == vk::BlendOp::eMax) &&
            (eff_src_alpha != vk::BlendFactor::eOne || eff_dst_alpha != vk::BlendFactor::eOne);
        if (color_scaled_min_max || alpha_scaled_min_max) {
            LOG_WARNING(
                Render_Vulkan,
                "Unimplemented use of min/max blend op with blend factor not equal to one.");
        }

        attachments[i] = vk::PipelineColorBlendAttachmentState{
            .blendEnable = control.enable,
            .srcColorBlendFactor = src_color,
            .dstColorBlendFactor = dst_color,
            .colorBlendOp = color_blend,
            .srcAlphaBlendFactor = eff_src_alpha,
            .dstAlphaBlendFactor = eff_dst_alpha,
            .alphaBlendOp = eff_alpha_blend,
            .colorWriteMask =
                instance.IsDynamicColorWriteMaskSupported()
                    ? vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA
                    : key.write_masks[i],
        };

        // The shader squares its color output for this attachment (see PsColorBuffer), so the
        // factors must not scale the operands again.
        if (key.color_buffers[i].blend_self_scale) {
            LOG_WARNING(
                Render_Vulkan,
                "Emulating scaled min/max blend with squared shader output on attachment {}", i);
            attachments[i].srcColorBlendFactor = vk::BlendFactor::eOne;
            attachments[i].dstColorBlendFactor = vk::BlendFactor::eOne;
        }

        // On GCN GPU there is an additional mask which allows to control color components exported
        // from a pixel shader. A situation possible, when the game may mask out the alpha channel,
        // while it is still need to be used in blending ops. For such cases, HW will default alpha
        // to 1 and perform the blending, while shader normally outputs 0 in the last component.
        // Unfortunatelly, Vulkan doesn't provide any control on blend inputs, so below we detecting
        // such cases and override alpha value in order to emulate HW behaviour.
        const auto has_alpha_masked_out =
            (key.cb_shader_mask.GetMask(i) & AmdGpu::ColorBufferMask::ComponentA) == 0;
        const auto has_src_alpha_in_src_blend = src_color == vk::BlendFactor::eSrcAlpha ||
                                                src_color == vk::BlendFactor::eOneMinusSrcAlpha;
        const auto has_src_alpha_in_dst_blend = dst_color == vk::BlendFactor::eSrcAlpha ||
                                                dst_color == vk::BlendFactor::eOneMinusSrcAlpha;
        if (has_alpha_masked_out && has_src_alpha_in_src_blend) {
            attachments[i].srcColorBlendFactor = src_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }
        if (has_alpha_masked_out && has_src_alpha_in_dst_blend) {
            attachments[i].dstColorBlendFactor = dst_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }
    }

    const vk::PipelineColorBlendStateCreateInfo color_blending = {
        .logicOpEnable =
            instance.IsLogicOpSupported() && key.logic_op != AmdGpu::ColorControl::LogicOp::Copy,
        .logicOp = LiverpoolToVK::LogicOp(key.logic_op),
        .attachmentCount = key.num_color_attachments,
        .pAttachments = attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };

    // Required by spec unless VK_EXT_extended_dynamic_state3 is supported.
    // In practice, we use dynamic state for all of it.
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info = {};

    elden_gbuffer = BbSettings::Get().elden_ring && key.num_color_attachments >= 3 &&
                   color_formats[0] == vk::Format::eA2B10G10R10UnormPack32 &&
                   color_formats[1] == vk::Format::eR8G8B8A8Unorm &&
                   color_formats[2] == vk::Format::eR8G8B8A8Srgb &&
                   pipeline_rendering_ci.depthAttachmentFormat == vk::Format::eD32SfloatS8Uint;
    const auto* fragment = infos[u32(Shader::SwStage::Fragment)];
    using Shader::IR::Attribute;
    const bool hdr = elden && fragment && Shader::EldenExpandedRate() &&
        Shader::EldenHdrShader(fragment->pgm_hash, key.mrt_mask) &&
        key.num_color_attachments == std::bit_width(key.mrt_mask) &&
        std::ranges::all_of(std::span{color_formats}.first(key.num_color_attachments),
            [](auto f) { return f == vk::Format::eB10G11R11UfloatPack32; });
    const bool auxiliary = elden && fragment && Shader::EldenAuxiliaryRate() &&
        key.num_color_attachments == 1 && color_formats[0] == vk::Format::eR16G16Sfloat &&
        pipeline_rendering_ci.depthAttachmentFormat == vk::Format::eD32SfloatS8Uint &&
        Shader::AuxiliaryTarget(fragment->pgm_hash, key.mrt_mask,
            sdata.multisampling.rasterizationSamples == vk::SampleCountFlagBits::e1,
            !attachments[0].blendEnable);
    const bool lighting_blend = hdr && (fragment->pgm_hash == 0xc2f0f4b9 ||
                                        fragment->pgm_hash == 0x0709c795);
    bool use_vrs =
        instance.IsEldenVrsEnabled() && (elden_gbuffer || hdr || auxiliary) && fragment &&
        sdata.multisampling.rasterizationSamples == vk::SampleCountFlagBits::e1 &&
        !sdata.multisampling.sampleShadingEnable && !sdata.multisampling.alphaToCoverageEnable &&
        !color_blending.logicOpEnable && sdata.uses_elden_vrs &&
        (lighting_blend || std::ranges::none_of(
            std::span{attachments}.first(key.num_color_attachments),
            &vk::PipelineColorBlendAttachmentState::blendEnable));
    uses_elden_vrs = use_vrs;
    const vk::PipelineFragmentShadingRateStateCreateInfoKHR vrs_state = {
        .pNext = &pipeline_rendering_ci,
        .fragmentSize = {2, 2},
        .combinerOps = std::array{vk::FragmentShadingRateCombinerOpKHR::eKeep,
                                  vk::FragmentShadingRateCombinerOpKHR::eKeep},
    };

    vk::GraphicsPipelineCreateInfo pipeline_info = {
        .pNext = use_vrs ? static_cast<const void*>(&vrs_state) : &pipeline_rendering_ci,
        .stageCount = static_cast<u32>(shader_stages.size()),
        .pStages = shader_stages.data(),
        .pVertexInputState = !instance.IsVertexInputDynamicState() ? &vertex_input_info : nullptr,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = &tessellation_state,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_chain.get(),
        .pMultisampleState = &sdata.multisampling,
        .pDepthStencilState =
            !instance.IsExtendedDynamicState3Supported() ? &depth_stencil_info : nullptr,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = *pipeline_layout,
    };

    const bool qualcomm = elden && instance.GetDriverID() == vk::DriverId::eQualcommProprietary;
    const bool center_sample = Shader::NativeCenterEnabled();
    auto centered_multisampling = sdata.multisampling;
    const auto create_pipeline = [&] {
#ifdef BB_ELDEN_SPIRV_TOOLS
        static const bool optimize_hot = [] {
            const auto* value = std::getenv("BB_ELDEN_GPU211");
            return value && *value == '1';
        }();
        // Single-sample G-buffer pipelines also take the center path below.
        // Optimize the exact same source it would use, never switch a pipeline
        // to pixel rate without the original proof or a validated rewrite.
        static const bool combine = [] {
            const auto* flag = std::getenv("BB_ELDEN_CENTER215");
            return !flag || *flag != '0';
        }();
        const bool center = center_sample && elden_gbuffer && sdata.multisampling.sampleShadingEnable;
        if (optimize_hot && elden && fragment && !use_vrs && !sdata.omit_elden_fragment &&
            key.num_samples == 1 && !sdata.multisampling.alphaToCoverageEnable &&
            (!center || (combine && instance.GetLimits().standardSampleLocations &&
                         !color_blending.logicOpEnable)) &&
            Er211::Target(u32(fragment->pgm_hash),elden_gbuffer,key.num_color_attachments)) {
            er211_tried = true;
            auto words = words_for(vk::ShaderStageFlagBits::eFragment);
            std::vector<u32> centered;
            if (center && (instance.IsEldenVrsEnabled() ||
                           !Shader::EldenCutoutVrsShader(fragment->pgm_hash) ||
                           !elden_modules[u32(Shader::SwStage::Fragment)].pixel_rate_safe)) {
                centered = Shader::EldenGraphics::CenterSampleInterpolation(words);
                words = centered;
            }
            if (!words.empty()) {
                const Shader::EldenStartup::CleanupOptions features{
                    instance.IsScalarBlockLayoutEnabled(),instance.IsUniformBufferStandardLayoutEnabled(),
                    instance.IsMaintenance4Enabled()};
                const auto variant=Shader::EldenStartup::CleanModule(words,features,
                    Shader::EldenStartup::CleanupMode::Conservative,true,true);
                auto ps=std::ranges::find(shader_stages,vk::ShaderStageFlagBits::eFragment,
                                         &vk::PipelineShaderStageCreateInfo::stage);
                const auto before = Er211::Inspect(words);
                const auto after = Er211::Inspect(variant.words);
                if (ps!=shader_stages.end() && variant.output_valid && !variant.words.empty() &&
                    variant.bindings_before==variant.bindings_after && Er211::Candidate(before,after)) {
                    const vk::ShaderModuleCreateInfo ci{.codeSize=variant.words.size()*sizeof(u32),
                                                       .pCode=variant.words.data()};
                    auto [status,module]=device.createShaderModuleUnique(ci);
                    if(status==vk::Result::eSuccess) {
                        const auto original=std::exchange(ps->module,*module);
                        auto info = pipeline_info;
                        auto sampling = sdata.multisampling;
                        if (center) {
                            sampling.sampleShadingEnable = false;
                            info.pMultisampleState = &sampling;
                        }
                        auto candidate=device.createGraphicsPipelineUnique(pipeline_cache,info);
                        ps->module=original;
                        std::printf("Elden211 hot PS %08x ops=%u->%u result=%d\n",
                            u32(fragment->pgm_hash),before.ops,after.ops,int(candidate.result));
                        er211_optimized = candidate.result==vk::Result::eSuccess;
                        if(er211_optimized ||
                           candidate.result==vk::Result::eErrorDeviceLost) return candidate;
                    }
                }
            }
        }
#endif
        // Keep the serialized state original so a warm cache can use either A/B path.
        if (center_sample && elden_gbuffer && fragment && !use_vrs &&
            sdata.multisampling.sampleShadingEnable && key.num_samples == 1 &&
            instance.GetLimits().standardSampleLocations &&
            !sdata.multisampling.alphaToCoverageEnable && !color_blending.logicOpEnable) {
            const auto& words = elden_modules[u32(Shader::SwStage::Fragment)].words;
            if (!instance.IsEldenVrsEnabled() && Shader::EldenCutoutVrsShader(fragment->pgm_hash)) {
                if (elden_modules[u32(Shader::SwStage::Fragment)].pixel_rate_safe) {
                    centered_multisampling.sampleShadingEnable = false;
                    pipeline_info.pMultisampleState = &centered_multisampling;
                    auto candidate = device.createGraphicsPipelineUnique(pipeline_cache, pipeline_info);
                    if (candidate.result == vk::Result::eSuccess ||
                        candidate.result == vk::Result::eErrorDeviceLost) {
                        return candidate;
                    }
                    pipeline_info.pMultisampleState = &sdata.multisampling;
                }
            }
            const auto centered = Shader::EldenGraphics::CenterSampleInterpolation(words);
            if (!centered.empty()) {
                const vk::ShaderModuleCreateInfo ci{
                    .codeSize = centered.size() * sizeof(u32), .pCode = centered.data()};
                auto [module_result, module] = device.createShaderModuleUnique(ci);
                if (module_result == vk::Result::eSuccess) {
                    auto ps = std::ranges::find(shader_stages, vk::ShaderStageFlagBits::eFragment,
                                                &vk::PipelineShaderStageCreateInfo::stage);
                    ASSERT(ps != shader_stages.end());
                    const auto original = std::exchange(ps->module, *module);
                    centered_multisampling.sampleShadingEnable = false;
                    pipeline_info.pMultisampleState = &centered_multisampling;
                    auto candidate = device.createGraphicsPipelineUnique(pipeline_cache, pipeline_info);
                    ps->module = original;
                    if (candidate.result == vk::Result::eSuccess ||
                        candidate.result == vk::Result::eErrorDeviceLost) {
                        return candidate;
                    }
                    pipeline_info.pMultisampleState = &sdata.multisampling;
                }
            }
        }
        return device.createGraphicsPipelineUnique(pipeline_cache, pipeline_info);
    };
    auto [pipeline_result, pipe] = create_pipeline();
    if (pipeline_result==vk::Result::eErrorUnknown && qualcomm) {
        const auto pipeline_hash=static_cast<unsigned long long>(std::hash<GraphicsPipelineKey>{}(key));
        const auto report=[&](const char* name) {
            std::printf("Elden graphics %s: key=%016llx result=%s preload=%u colors=%u depth=%u stencil=%u topology=%u samples=%u sampleShading=%u push=%u vrs=%u omitPS=%u stages=%zu\n",
                name,pipeline_hash,vk::to_string(pipeline_result).c_str(),unsigned(preloading),
                key.num_color_attachments,unsigned(pipeline_rendering_ci.depthAttachmentFormat),
                unsigned(pipeline_rendering_ci.stencilAttachmentFormat),unsigned(topology),
                unsigned(sdata.multisampling.rasterizationSamples),
                unsigned(sdata.multisampling.sampleShadingEnable),unsigned(uses_push_descriptors),
                unsigned(use_vrs),unsigned(omit_elden_fragment),shader_stages.size());
            std::fflush(stdout);
        };
        report("initial failure");
        for(size_t i=0;i<infos.size();++i)if(infos[i])
            std::printf("Elden graphics guest stage: slot=%zu hash=%08x words=%zu buffers=%zu images=%zu samplers=%zu\n",
                i,u32(infos[i]->pgm_hash),elden_modules[i].words.size(),infos[i]->buffers.size(),
                infos[i]->images.size(),infos[i]->samplers.size());
        for(u32 i=0;i<key.num_color_attachments;++i)
            std::printf("Elden graphics attachment: index=%u format=%u writeMask=%u blend=%u\n",
                i,unsigned(color_formats[i]),static_cast<u32>(attachments[i].colorWriteMask),
                unsigned(attachments[i].blendEnable));
        const auto retry=[&](const char* name, vk::PipelineCreateFlags flags = {},
                             vk::PipelineCache cache = {}) {
            if(pipeline_result!=vk::Result::eErrorUnknown)return;
            pipeline_info.flags=flags;
            pipeline_info.stageCount=static_cast<u32>(shader_stages.size());
            pipeline_info.pStages=shader_stages.data();
            auto [result,candidate]=device.createGraphicsPipelineUnique(cache, pipeline_info);
            pipeline_result=result;
            if(result==vk::Result::eSuccess)pipe=std::move(candidate);
            report(name);
        };
        const auto drop_redundant_wave=[&] {
            bool changed=false;
            for(auto& st:shader_stages) {
                if(st.pNext && Shader::EldenGraphics::MayDropWave64(words_for(st.stage),instance.SubgroupSize())) {
                    st.pNext=nullptr;changed=true;
                }
            }
            return changed;
        };
#ifdef BB_ELDEN_SPIRV_TOOLS
        const auto clean_variants=[&](bool canonical_only = false) {
            using Mode=Shader::EldenStartup::CleanupMode;
            const Shader::EldenStartup::CleanupOptions features{
                instance.IsScalarBlockLayoutEnabled(),instance.IsUniformBufferStandardLayoutEnabled(),
                instance.IsMaintenance4Enabled()};
            constexpr std::array modes{Mode::CanonicalInteger,Mode::ExpandedInteger,Mode::LegacySpirv};
            constexpr const char* names[]={"canonical graphics SPIR-V","expanded graphics SPIR-V","legacy graphics SPIR-V"};
            const size_t count = canonical_only ? 1 : modes.size();
            for (size_t m = 0; m < count && pipeline_result == vk::Result::eErrorUnknown; ++m) {
                std::array<vk::UniqueShaderModule,MaxShaderStages> cleaned{};
                std::array<vk::ShaderModule,MaxShaderStages> originals{};
                bool changed=false;
                for(size_t j=0;j<shader_stages.size();++j) {
                    auto& st=shader_stages[j];originals[j]=st.module;
                    const auto words=words_for(st.stage);
                    if(words.empty())continue;
                    const auto variant=Shader::EldenStartup::CleanModule(words,features,modes[m],true);
                    std::printf("Elden graphics cleanup: mode=%u stage=%u valid=%u words=%zu->%zu bindings=%u->%u wide=%u selects=%u caps=%u %s\n",
                        m,unsigned(st.stage),unsigned(variant.output_valid),words.size(),variant.words.size(),
                        variant.bindings_before,variant.bindings_after,variant.wide_products,
                        variant.integer_selects,variant.removed_caps,variant.error.c_str());
                    if(!variant.output_valid || variant.bindings_before!=variant.bindings_after ||
                       variant.words.empty() || std::ranges::equal(words,variant.words))continue;
                    const vk::ShaderModuleCreateInfo ci{.codeSize=variant.words.size()*sizeof(u32),
                                                       .pCode=variant.words.data()};
                    auto [module_result,candidate]=device.createShaderModuleUnique(ci);
                    if(module_result!=vk::Result::eSuccess)continue;
                    cleaned[j]=std::move(candidate);st.module=*cleaned[j];changed=true;
                }
                if (changed) {
                    retry(names[m], {}, canonical_only ? pipeline_cache : vk::PipelineCache{});
                }
                // Pipeline creation consumes modules synchronously. Restore all
                // original handles before local candidate modules are destroyed.
                for(size_t j=0;j<shader_stages.size();++j)shader_stages[j].module=originals[j];
            }
        };
        if (uses_push_descriptors && PreferEldenPushRecovery()) {
            clean_variants(true);
        }
#endif
        // Start with identical state and shaders: avoid changing successful pipelines.
        retry("uncached");
        if(pipeline_result==vk::Result::eErrorUnknown && uses_push_descriptors) {
            const vk::DescriptorSetLayoutCreateInfo regular_ci{
                .bindingCount=static_cast<u32>(descriptor_bindings.size()),
                .pBindings=descriptor_bindings.data()};
            auto [set_result,regular]=device.createDescriptorSetLayoutUnique(regular_ci);
            if(set_result==vk::Result::eSuccess) {
                const vk::DescriptorSetLayout new_set=*regular;
                auto new_layout_info=layout_info;
                new_layout_info.pSetLayouts=&new_set;
                auto [layout_result2,regular_layout]=device.createPipelineLayoutUnique(new_layout_info);
                if(layout_result2==vk::Result::eSuccess) {
                    pipeline_layout=std::move(regular_layout);
                    desc_layout=std::move(regular);
                    pipeline_info.layout=*pipeline_layout;
                    uses_push_descriptors=false;
                    retry("regular sets");
                } else {
                    std::printf("Elden graphics regular pipeline layout: %s\n",vk::to_string(layout_result2).c_str());
                }
            } else {
                std::printf("Elden graphics regular descriptor layout: %s\n",vk::to_string(set_result).c_str());
            }
        }
        if (pipeline_result == vk::Result::eErrorUnknown && drop_redundant_wave()) {
            retry("redundant wave64 removed");
        }

#ifdef BB_ELDEN_SPIRV_TOOLS
        if (pipeline_result == vk::Result::eErrorUnknown) clean_variants();
#endif
        // Only the failing pipeline loses an optional optimization. Restore
        // the actual PS (never a dummy) and turn its resource binding back on.
        if(pipeline_result==vk::Result::eErrorUnknown && omit_elden_fragment && fragment) {
            shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
                .pNext=wave64 && instance.IsSubgroupSize64Supported(vk::ShaderStageFlagBits::eFragment)
                        ? &subgroup_size_ci : nullptr,
                .stage=vk::ShaderStageFlagBits::eFragment,
                .module=modules[u32(Shader::SwStage::Fragment)],.pName="main"});
            omit_elden_fragment=false;
            const auto& fs=runtime_infos[u32(Shader::SwStage::Fragment)].hw.fs;
            sdata.multisampling.sampleShadingEnable=
                (fs.addr_flags.persp_sample_ena || fs.addr_flags.linear_sample_ena) &&
                !std::getenv("BB_NO_SAMPLE_SHADING") && !sdata.uses_elden_vrs;
            drop_redundant_wave();
            retry("original depth fragment restored");
        }
        if(pipeline_result==vk::Result::eErrorUnknown && use_vrs) {
            use_vrs=false;
            pipeline_info.pNext=&pipeline_rendering_ci;
            retry("native 1x1 fragment rate");
        }
#ifdef BB_ELDEN_SPIRV_TOOLS
        if(pipeline_result==vk::Result::eErrorUnknown &&
           (omit_elden_fragment!=sdata.omit_elden_fragment || use_vrs!=uses_elden_vrs))clean_variants();
#endif
        if(pipeline_result==vk::Result::eErrorUnknown)
            retry("driver optimization disabled",vk::PipelineCreateFlagBits::eDisableOptimization);
        if(pipeline_result!=vk::Result::eSuccess && !preloading) {
            // Bounded, final-failure-only module captures. Identify the actual
            // stages, not just the last compiled shader. No per-frame logging.
            static std::atomic<bool> captured{false};
            if(!captured.exchange(true,std::memory_order_relaxed)) {
                for(const auto& st:shader_stages) {
                    const auto i=stage_index(st.stage);
                    const auto hash=i<infos.size() && infos[i]?u32(infos[i]->pgm_hash):0u;
                    const auto words=words_for(st.stage);
                    const auto encoded=Shader::EldenStartup::EncodeFailureModule(
                        words,Shader::EldenStartup::MaxGraphicsCaptureWords);
                    std::printf("Elden graphics SPV capture: key=%016llx stage=%u shader=%08x words=%zu base64_chars=%zu\n",
                        pipeline_hash,unsigned(st.stage),hash,words.size(),encoded.size());
                    constexpr size_t chunk=384;
                    const auto parts=(encoded.size()+chunk-1)/chunk;
                    for(size_t j=0;j<parts;++j)
                        std::printf("Elden graphics SPV stage=%u %zu/%zu %.*s\n",
                            unsigned(st.stage),j+1,parts,int(std::min(chunk,encoded.size()-j*chunk)),
                            encoded.data()+j*chunk);
                }
                std::fflush(stdout);
            }
        }
        if(pipeline_result==vk::Result::eSuccess) {
            if(uses_elden_vrs && !use_vrs)sdata.uses_elden_vrs=false;
            sdata.omit_elden_fragment=omit_elden_fragment;
        }
    }
    if(pipeline_result!=vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan,"Graphics pipeline {:#x} shaders {} preload {} failed: {}",
                  std::hash<GraphicsPipelineKey>{}(key),debug_str,preloading,vk::to_string(pipeline_result));
        ASSERT_MSG(preloading,"Failed to create graphics pipeline: {}",vk::to_string(pipeline_result));
        return;
    }
    uses_elden_vrs=use_vrs;
    pipeline = std::move(pipe);
    CreatePushTemplate(descriptor_bindings);
    SetObjectName(device, *pipeline_layout, "Graphics PipelineLayout {}", debug_str);
    if (elden_gbuffer && fragment) {
        const u32 hash = u32(fragment->pgm_hash);
        if (hash == 0x9c0e8998 || hash == 0x455f6cb8 || hash == 0xb572822e ||
            hash == 0x7910cdc9 || hash == 0x8fb80459) {
            static std::atomic<unsigned> shader_reports{};
            if (shader_reports.fetch_add(1, std::memory_order_relaxed) < 48) {
                std::printf("Elden shader workload ps %08x: VRS=%d discard=%d sampleIndex=%d sampleMaskIn=%d depthOut=%d stencilOut=%d sampleMaskOut=%d buffers=%zu images=%zu samplers=%zu storageImages=%d gather=%d query=%d blend=%d samples=%u sampleShading=%d alphaCoverage=%d logic=%d bufferWrites=%d guestBufferWrites=%d imageWrites=%d dma=%d\n",
                    hash,int(use_vrs),int(fragment->has_discard),int(fragment->loads.GetAny(Attribute::SampleIndex)),
                    int(fragment->loads.GetAny(Attribute::SampleMask)),int(fragment->stores.GetAny(Attribute::Depth)),
                    int(fragment->stores.GetAny(Attribute::StencilRef)),int(fragment->stores.GetAny(Attribute::SampleMask)),
                    fragment->buffers.size(),fragment->images.size(),fragment->samplers.size(),
                    int(fragment->has_storage_images),int(fragment->has_image_gather),int(fragment->has_image_query),
                    int(std::ranges::any_of(std::span{attachments}.first(key.num_color_attachments),
                        &vk::PipelineColorBlendAttachmentState::blendEnable)),
                    u32(sdata.multisampling.rasterizationSamples),
                    int(pipeline_info.pMultisampleState->sampleShadingEnable),
                    int(sdata.multisampling.alphaToCoverageEnable), int(color_blending.logicOpEnable),
                    int(std::ranges::count_if(fragment->buffers, &Shader::BufferResource::is_written)),
                    int(std::ranges::count_if(fragment->buffers, [](const auto& buffer) {
                        return buffer.is_written && buffer.buffer_type == Shader::BufferType::Guest;
                    })),
                    int(std::ranges::count_if(fragment->images, &Shader::ImageResource::is_written)),
                    int(fragment->uses_dma));
            }
        }
    }
    if (use_vrs) {
        static std::atomic<unsigned> reports{};
        if (reports.fetch_add(1, std::memory_order_relaxed) < 24) {
            std::printf("Elden VRS 2x2: %s ps %08x\n", hdr ? "HDR" : auxiliary ? "RG16" : "G-buffer", u32(fragment->pgm_hash));
        }
    }
    SetObjectName(device, *pipeline, "Graphics Pipeline {}", debug_str);
}

GraphicsPipeline::~GraphicsPipeline() = default;

template <typename Attribute, typename Binding>
void GraphicsPipeline::GetVertexInputs(
    VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const {
    using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
    if (!fetch_shader || fetch_shader->attributes.empty()) {
        return;
    }
    const auto& vs_info = GetStage(Shader::SwStage::Vertex);
    for (const auto& attrib : fetch_shader->attributes) {
        const auto step_rate = attrib.GetStepRate();
        const auto buffer = attrib.GetSharp(vs_info);
        attributes.push_back(Attribute{
            .location = attrib.semantic,
            .binding = attrib.semantic,
            .format = LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt()),
            .offset = 0,
        });
        bindings.push_back(Binding{
            .binding = attrib.semantic,
            .stride = buffer.GetStride(),
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
        });
        const u32 divisor = step_rate == InstanceIdType::OverStepRate0
                                ? step_rate_0
                                : (step_rate == InstanceIdType::OverStepRate1 ? step_rate_1 : 1);
        if constexpr (std::is_same_v<Binding, vk::VertexInputBindingDescription2EXT>) {
            bindings.back().divisor = divisor;
        } else if (step_rate != InstanceIdType::None) {
            divisors.push_back(vk::VertexInputBindingDivisorDescriptionEXT{
                .binding = attrib.semantic,
                .divisor = divisor,
            });
        }
        guest_buffers.emplace_back(buffer);
    }
}

// Declare templated GetVertexInputs for necessary types.
template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription>& attributes,
    VertexInputs<vk::VertexInputBindingDescription>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const;
template void GraphicsPipeline::GetVertexInputs(
    VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
    VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<AmdGpu::Buffer>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const;

boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32>
GraphicsPipeline::BuildDescSetLayout(bool preloading) {
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    u32 binding{};

    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto stage_bit = LogicalStageToStageBit[u32(stage->sw_stage)];
        for (const auto& buffer : stage->buffers) {
            const auto sharp =
                preloading ? AmdGpu::Buffer{}
                           : buffer.GetSharp(*stage); // See for the comment in compute PL creation
            bindings.push_back({
                .binding = binding++,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
        for (const auto& image : stage->images) {
            const u32 num_bindings = image.NumBindings(*stage);
            bindings.push_back({
                .binding = binding,
                .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage
                                                   : vk::DescriptorType::eSampledImage,
                .descriptorCount = num_bindings,
                .stageFlags = stage_bit,
            });
            binding += num_bindings;
        }
        for (const auto& sampler : stage->samplers) {
            bindings.push_back({
                .binding = binding++,
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
    }
    // g2-arm64 experiment: BB_NO_PUSH_DESCRIPTORS=1 binds descriptor sets instead.
    uses_push_descriptors = UsePushDescriptors(binding, instance.MaxPushDescriptors());
    const auto flags = uses_push_descriptors
                           ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                           : vk::DescriptorSetLayoutCreateFlagBits{};
    const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
        .flags = flags,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    auto [layout_result, layout] =
        instance.GetDevice().createDescriptorSetLayoutUnique(desc_layout_ci);
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create graphics descriptor set layout: {}", vk::to_string(layout_result));
    desc_layout = std::move(layout);
    return bindings;
}

} // namespace Vulkan
