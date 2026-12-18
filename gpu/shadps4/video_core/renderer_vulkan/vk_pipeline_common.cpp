// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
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
    for (const auto& binding : bindings) {
        const auto type = binding.descriptorType;
        if (binding.binding != entries.size() || binding.descriptorCount != 1 ||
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
        .pipelineBindPoint = IsCompute() ? vk::PipelineBindPoint::eCompute
                                         : vk::PipelineBindPoint::eGraphics,
        .pipelineLayout = *pipeline_layout,
    };
    auto [result, update] = instance.GetDevice().createDescriptorUpdateTemplateUnique(info);
    if (result == vk::Result::eSuccess) {
        push_template = std::move(update);
        push_template_types.reserve(entries.size());
        std::ranges::transform(entries, std::back_inserter(push_template_types),
                               &vk::DescriptorUpdateTemplateEntry::descriptorType);
    }
}

void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data,
                             DescriptorRecording::ScalarWrites* scalar) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    const auto restore = [&] {
        if (scalar && scalar->used) scalar->Restore({set_writes.data(), set_writes.size()});
    };
    if (!uses_push_descriptors || !push_template || !scheduler.IsRecordingDeferred())
        restore();
    // Keep the ordinary Vulkan commands in order, but dispatch a single closure
    // for the common deferred path. Record owns the descriptor pointees.
    if (uses_push_descriptors && !set_writes.empty() && scheduler.IsRecordingDeferred()) {
        if (push_template) {
            // Keep identical layouts only; unknown commands, submissions,
            // and raw command-buffer access invalidate this front-end memo.
            static const bool delta_enabled = [] {
                const auto* env = std::getenv("BB_ELDEN_DELTA_DESCRIPTORS");
                return !env || *env != '0';
            }();
            static const bool partial_enabled = [] {
                const auto* env = std::getenv("BB_ELDEN_PARTIAL_DESCRIPTORS");
                return env && *env == '1'; // opt-in: compare driver cost to full templates
            }();
            static const bool packed_enabled = [] {
                const auto* env = std::getenv("BB_ELDEN_PACKED_PUSH");
                return !env || *env != '0';
            }();
            static const bool keep_pass = [] {
                const auto* value = std::getenv("BB_ELDEN_PASS_STATE");
                return !value || *value != '0';
            }();
            const bool packed = packed_enabled && !partial_enabled;
            std::optional<std::uint64_t> delta;
            const bool dense = scalar && scalar->used && packed && delta_enabled &&
                !IsCompute() && BbSettings::Get().elden_ring && (scheduler.IsRendering() || keep_pass) &&
                scalar->used == set_writes.size() && scalar->used == push_template_types.size() &&
                scalar->types.data() == push_template_types.data();
            if (!dense) restore();
            if (dense) {
                delta = scheduler.GuestDescriptorMemo().packed.UpdateScalar(layout, *scalar);
            } else if (delta_enabled && !IsCompute() && BbSettings::Get().elden_ring &&
                (scheduler.IsRendering() || keep_pass) && set_writes.size() == push_template_types.size()) {
                if (packed) {
                    delta = scheduler.GuestDescriptorMemo().packed.Update(layout,
                        std::span<const vk::WriteDescriptorSet>{set_writes.data(), set_writes.size()},
                        push_template_types);
                } else {
                    delta = scheduler.GuestDescriptorMemo().Update(layout, set_writes.size(),
                        [&](size_t i) {
                            return DescriptorRecording::ReadScalar(set_writes[i], push_template_types[i], i);
                        });
                }
            } else {
                scheduler.GuestDescriptorMemo().Invalidate();
            }
            auto& constants = scheduler.GuestDescriptorMemo().constants;
            if (!delta) constants.Invalidate();
            const bool push = !delta || constants.ShouldPush(layout, &push_data, sizeof(push_data));
            const auto changed = delta ? size_t(std::popcount(*delta)) : set_writes.size();
            const bool incremental = delta && (changed == 0 ||
                (partial_enabled && changed <= set_writes.size() / 4));
            if (BbStats::Enabled() && delta_enabled && !IsCompute() && BbSettings::Get().elden_ring) {
                struct DeltaStats {
                    u64 calls{}, candidates{}, skipped{}, partial{}, omitted{}, reused{};
                    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
                };
                static thread_local DeltaStats stats;
                ++stats.calls;
                stats.reused += !push;
                stats.candidates += delta.has_value();
                if (incremental) {
                    stats.skipped += changed == 0;
                    stats.partial += changed != 0;
                    stats.omitted += set_writes.size() - changed;
                }
                if ((stats.calls & 1023) == 0) {
                    const auto now = std::chrono::steady_clock::now();
                    const double seconds = std::chrono::duration<double>(now - stats.start).count();
                    if (seconds >= 5.0) {
                        std::printf("Elden descriptor delta over %.1f s: %llu calls, %llu candidates, "
                                    "%llu identical, %llu partial, %llu writes omitted, %llu constant pushes omitted\n", seconds,
                                    (unsigned long long)stats.calls, (unsigned long long)stats.candidates,
                                    (unsigned long long)stats.skipped, (unsigned long long)stats.partial,
                                    (unsigned long long)stats.omitted, (unsigned long long)stats.reused);
                        stats = {};
                    }
                }
            }
            if (incremental) {
                if (!changed) {
                    if (push) {
                        scheduler.RecordGuest([layout, stage_flags, push_data](vk::CommandBuffer cmd) {
                            cmd.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                        });
                    }
                    return;
                }
                boost::container::static_vector<vk::WriteDescriptorSet, 64> dirty;
                for (size_t i = 0; i < set_writes.size(); ++i) {
                    if (((*delta >> i) & 1) == 0) continue;
                    auto write = set_writes[i];
                    // Only the type's active payload is valid for deep copying.
                    if (write.descriptorType == vk::DescriptorType::eStorageBuffer)
                        write.pImageInfo = nullptr;
                    else
                        write.pBufferInfo = nullptr;
                    dirty.push_back(write);
                }
                const auto writes = dirty.empty() ? std::span<const vk::WriteDescriptorSet>{} :
                    DescriptorRecording::Record(scheduler,
                        std::span<const vk::WriteDescriptorSet>{dirty.data(), dirty.size()});
                scheduler.RecordGuest([layout, stage_flags, push_data, bind_point, writes, push](vk::CommandBuffer cmdbuf) {
                    if (push) cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                    if (!writes.empty()) cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
                });
                return;
            }
            const void* data = nullptr;
            if (packed && delta) {
                static_assert(DescriptorRecording::PackedPush::Stride == DescriptorRecording::TemplateStride);
                const auto bytes = set_writes.size() * DescriptorRecording::TemplateStride;
                auto* owned = scheduler.AllocateRecordData(bytes, DescriptorRecording::Alignment);
                std::memcpy(owned, scheduler.GuestDescriptorMemo().packed.Data(), bytes);
                data = owned;
            } else {
                data = DescriptorRecording::PackTemplate(
                    set_writes, push_template_types, [this](size_t bytes, size_t alignment) {
                        return scheduler.AllocateRecordData(bytes, alignment);
                    });
            }
            if (data) {
                if (BbStats::Enabled()) {
                    auto& stats = BbStats::LocalBinds();
                    ++stats.calls;
                    stats.writes += set_writes.size();
                    stats.bytes += set_writes.size() * DescriptorRecording::TemplateStride;
                }
                // The constants memo already matches this layout. Keep the
                // descriptor payload owned by the chunk, but do not capture
                // 128 unused bytes or branch on push on the recording thread.
                if (delta && !push) {
                    scheduler.RecordGuest([layout, update = *push_template, data](vk::CommandBuffer cmdbuf) {
                        cmdbuf.pushDescriptorSetWithTemplateKHR(update, layout, 0, data);
                    });
                    return;
                }
                auto record = [layout, stage_flags, push_data, update = *push_template, data](vk::CommandBuffer cmdbuf) {
                    cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
                    cmdbuf.pushDescriptorSetWithTemplateKHR(update, layout, 0, data);
                };
                if (delta) scheduler.RecordGuest(std::move(record));
                else scheduler.Record(std::move(record));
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
