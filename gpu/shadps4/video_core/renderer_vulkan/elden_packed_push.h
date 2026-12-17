// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "vk_common.h"
#include "elden_scalar_writes.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace Vulkan::DescriptorRecording {
// For full template pushes, validate and gather once. Only equality matters.
// Each live layout fixes the descriptor types and offsets. Canonicalize ignored
// fields so padding and unused handles cannot affect the comparison.
struct PackedPush {
    static constexpr size_t Stride = std::max(sizeof(vk::DescriptorBufferInfo),
                                              sizeof(vk::DescriptorImageInfo));
    using Payload = std::array<std::byte, 64 * Stride>;
    Payload sets[2]{};
    vk::PipelineLayout layout{};
    size_t count{};
    unsigned active{};
    void Invalidate() { count = 0; }
    const std::byte* Data() const { return sets[active].data(); }
    std::uint64_t UpdateScalar(vk::PipelineLayout next, const ScalarWrites& src) {
        using Type = vk::DescriptorType;
        using Image = vk::DescriptorImageInfo;
        auto* out = sets[active ^ 1].data();
        for (unsigned i = 0; i < src.used; ++i) {
            auto* slot = out + i * Stride;
            if (src.types[i] == Type::eStorageBuffer) {
                std::memcpy(slot, src.info[i], Stride);
            } else {
                const auto& im = *static_cast<const Image*>(src.info[i]);
                std::memset(slot, 0, Stride);
                if (src.types[i] == Type::eSampler) {
                    std::memcpy(slot + offsetof(Image, sampler), &im.sampler, sizeof(im.sampler));
                } else {
                    std::memcpy(slot + offsetof(Image, imageView), &im.imageView, sizeof(im.imageView));
                    std::memcpy(slot + offsetof(Image, imageLayout), &im.imageLayout, sizeof(im.imageLayout));
                }
            }
        }
        const bool same = count == src.used && layout == next &&
            std::memcmp(Data(), out, count * Stride) == 0;
        active ^= 1;
        count = src.used;
        layout = next;
        return same ? 0ULL : (~0ULL >> (64 - count));
    }
    std::optional<std::uint64_t> Update(vk::PipelineLayout next,
            std::span<const vk::WriteDescriptorSet> writes,
            std::span<const vk::DescriptorType> types) {
        if (writes.empty() || writes.size() > 64 || writes.size() != types.size()) {
            Invalidate();
            return {};
        }
        auto* out = sets[active ^ 1].data();
        for (size_t i = 0; i < writes.size(); ++i) {
            const auto& w = writes[i];
            if (w.pNext || w.dstBinding != i || w.dstArrayElement || w.descriptorCount != 1 ||
                w.descriptorType != types[i] || w.pTexelBufferView) {
                Invalidate();
                return {};
            }
            auto* slot = out + i * Stride;
            if (types[i] == vk::DescriptorType::eStorageBuffer && w.pBufferInfo) {
                static_assert(sizeof(vk::DescriptorBufferInfo) == Stride);
                std::memcpy(slot, w.pBufferInfo, Stride);
            } else if (w.pImageInfo && (types[i] == vk::DescriptorType::eSampler ||
                       types[i] == vk::DescriptorType::eSampledImage ||
                       types[i] == vk::DescriptorType::eStorageImage)) {
                using Image = vk::DescriptorImageInfo;
                const auto& image = *w.pImageInfo;
                std::memset(slot, 0, Stride);
                if (types[i] == vk::DescriptorType::eSampler) {
                    std::memcpy(slot + offsetof(Image, sampler), &image.sampler, sizeof(image.sampler));
                } else {
                    std::memcpy(slot + offsetof(Image, imageView), &image.imageView, sizeof(image.imageView));
                    std::memcpy(slot + offsetof(Image, imageLayout), &image.imageLayout, sizeof(image.imageLayout));
                }
            } else {
                Invalidate();
                return {};
            }
        }
        const bool same = count == writes.size() && layout == next &&
            std::memcmp(Data(), out, count * Stride) == 0;
        active ^= 1;
        count = writes.size();
        layout = next;
        // Any difference requests the full template. Never use this as a partial mask.
        return same ? 0ULL : (~0ULL >> (64 - count));
    }
};
} // namespace Vulkan::DescriptorRecording
