// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "vk_common.h"
#include <array>
#include <cstdint>
#include <span>
namespace Vulkan::DescriptorRecording {
// Serial graphics templates have one known type per binding. Keep only the
// pointers to the rasterizer's fixed-capacity arrays until the synchronous
// pack. Any mismatch restores all prior ordinary writes before continuing.
struct ScalarWrites {
    using Type = vk::DescriptorType;
    std::span<const Type> types;
    std::array<const void*,64> info{};
    unsigned used{};
    void Begin(std::span<const Type> layout = {}) {
        types = layout.size() <= info.size() ? layout : std::span<const Type>{};
        used = 0;
    }
    void Restore(std::span<vk::WriteDescriptorSet> writes) {
        for (unsigned i=0; i<used; ++i) {
            auto& w = writes[i];
            w = vk::WriteDescriptorSet{};
            w.dstBinding = i;
            w.descriptorCount = 1;
            w.descriptorType = types[i];
            if (types[i] == Type::eStorageBuffer)
                w.pBufferInfo = static_cast<const vk::DescriptorBufferInfo*>(info[i]);
            else
                w.pImageInfo = static_cast<const vk::DescriptorImageInfo*>(info[i]);
        }
        Begin();
    }
    template<class Writes>
    bool Append(Writes& writes, unsigned i, unsigned slot, Type type,
                const void* ptr, unsigned count = 1) {
        if (types.empty()) return false;
        if (i != used || slot != i || count != 1 || i >= types.size() || type != types[i]) {
            Restore({writes.data(),writes.size()});
            return false;
        }
        info[used++] = ptr;
        return true;
    }
};
} // namespace Vulkan::DescriptorRecording
