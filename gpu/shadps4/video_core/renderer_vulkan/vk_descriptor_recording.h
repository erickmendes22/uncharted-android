// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>

#include "bbport_toggles.h"
#include "common/assert.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::DescriptorRecording {

inline constexpr size_t Alignment = std::max({alignof(vk::WriteDescriptorSet),
    alignof(vk::DescriptorBufferInfo), alignof(vk::DescriptorImageInfo), alignof(vk::BufferView)});
static_assert(Alignment <= alignof(std::max_align_t)); // RecordChunk's overflow allocation
static_assert(std::is_trivially_copyable_v<vk::WriteDescriptorSet>);

enum class Error { None, NextChain, SizeOverflow };
struct Layout {
    size_t bytes = 0;
    size_t payloads = 0; // nonempty pointer arrays, not descriptor elements
    Error error = Error::None;

    bool Add(size_t count, size_t element_size, size_t alignment) {
        if (!count) return true;
        const size_t padding = (alignment - bytes % alignment) % alignment;
        const size_t max = std::numeric_limits<size_t>::max();
        if (padding > max - bytes || count > (max - bytes - padding) / element_size) {
            error = Error::SizeOverflow;
            return false;
        }
        bytes += padding + count * element_size;
        return true;
    }
};

inline Layout Measure(std::span<const vk::WriteDescriptorSet> writes) {
    Layout layout;
    if (!layout.Add(writes.size(), sizeof(writes[0]), alignof(vk::WriteDescriptorSet))) return layout;
    for (const auto& write : writes) {
        // Extension payloads have their own lifetime rules. Keep the existing
        // recording path for them; current guest pipeline writes have no pNext.
        if (write.pNext) layout.error = Error::NextChain;
        const auto add = [&](const auto* pointer) {
            using T = std::remove_cv_t<std::remove_pointer_t<decltype(pointer)>>;
            if (!pointer || !write.descriptorCount) return true;
            ++layout.payloads;
            return layout.Add(write.descriptorCount, sizeof(T), alignof(T));
        };
        if (!add(write.pBufferInfo) || !add(write.pImageInfo) || !add(write.pTexelBufferView)) return layout;
    }
    return layout;
}

struct Packed {
    std::span<const vk::WriteDescriptorSet> writes;
    Layout layout;
};

// One allocation owns both the writes and every nonempty ordinary pointee.
// The caller must enqueue the consuming command in that same RecordChunk.
// Empty arrays retain their pointer value, matching RecordData(empty).
template <class Allocate>
Packed Pack(std::span<const vk::WriteDescriptorSet> source, Allocate&& allocate) {
    // Rasterizer bindings generally reference one buffer or image. Both payloads
    // have the same layout size on ARM64, so one checked stride covers the packet.
    using Buffer = vk::DescriptorBufferInfo;
    using Image = vk::DescriptorImageInfo;
    constexpr size_t stride = sizeof(vk::WriteDescriptorSet) + sizeof(Buffer);
    if constexpr (sizeof(Buffer) == sizeof(Image) && alignof(Buffer) == alignof(Image) &&
                  sizeof(vk::WriteDescriptorSet) % alignof(Buffer) == 0) {
        if (!source.empty() && source.size() <= std::numeric_limits<size_t>::max() / stride &&
            std::all_of(source.begin(), source.end(), [](const auto& w) {
                return w.descriptorCount == 1 && !w.pNext && !w.pTexelBufferView &&
                       (bool(w.pBufferInfo) != bool(w.pImageInfo));
            })) {
            const Layout layout{source.size() * stride, source.size()};
            auto* storage = static_cast<std::byte*>(allocate(layout.bytes, Alignment));
            ASSERT(storage);
            auto* writes = reinterpret_cast<vk::WriteDescriptorSet*>(storage);
            std::memcpy(writes, source.data(), source.size_bytes());
            auto* payload = storage + source.size_bytes();
            for (auto& w : std::span{writes, source.size()}) {
                if (w.pBufferInfo) {
                    std::memcpy(payload, w.pBufferInfo, sizeof(Buffer));
                    w.pBufferInfo = reinterpret_cast<const Buffer*>(payload);
                } else {
                    std::memcpy(payload, w.pImageInfo, sizeof(Image));
                    w.pImageInfo = reinterpret_cast<const Image*>(payload);
                }
                payload += sizeof(Buffer);
            }
            return {{writes, source.size()}, layout};
        }
    }
    Packed result{{}, Measure(source)};
    if (result.layout.error != Error::None || source.empty()) return result;
    auto* storage = static_cast<std::byte*>(allocate(result.layout.bytes, Alignment));
    ASSERT(storage);
    auto* writes = reinterpret_cast<vk::WriteDescriptorSet*>(storage);
    std::memcpy(writes, source.data(), source.size_bytes());
    size_t offset = source.size_bytes();
    const auto copy = [&](const auto* pointer, size_t count) {
        using T = std::remove_cv_t<std::remove_pointer_t<decltype(pointer)>>;
        if (!pointer || !count) return pointer;
        offset += (alignof(T) - offset % alignof(T)) % alignof(T);
        auto* output = reinterpret_cast<T*>(storage + offset);
        const size_t bytes = count * sizeof(T); // checked by Measure before allocation
        std::memcpy(output, pointer, bytes);
        offset += bytes;
        return static_cast<const T*>(output);
    };
    for (size_t i = 0; i < source.size(); ++i) {
        auto& write = writes[i];
        write.pBufferInfo = copy(write.pBufferInfo, write.descriptorCount);
        write.pImageInfo = copy(write.pImageInfo, write.descriptorCount);
        write.pTexelBufferView = copy(write.pTexelBufferView, write.descriptorCount);
    }
    ASSERT(offset == result.layout.bytes);
    result.writes = {writes, source.size()};
    return result;
}

// Compare only meaningful fields; ignored Vulkan payload members and padding
// cannot cause a false hit. Only the four scalar types supported by templates.
struct ScalarKey {
    vk::DescriptorType type{};
    vk::DescriptorBufferInfo buffer{};
    vk::DescriptorImageInfo image{};
    bool operator==(const ScalarKey& o) const {
        return type == o.type && buffer.buffer == o.buffer.buffer &&
               buffer.offset == o.buffer.offset && buffer.range == o.buffer.range &&
               image.sampler == o.image.sampler && image.imageView == o.image.imageView &&
               image.imageLayout == o.image.imageLayout;
    }
};
inline std::optional<ScalarKey> ReadScalar(const vk::WriteDescriptorSet& w,
                                          vk::DescriptorType type, size_t binding) {
    if (w.pNext || w.dstBinding != binding || w.dstArrayElement ||
        w.descriptorCount != 1 || w.descriptorType != type || w.pTexelBufferView)
        return std::nullopt;
    ScalarKey key{};
    key.type = type;
    switch (type) {
    case vk::DescriptorType::eStorageBuffer:
        if (!w.pBufferInfo) return std::nullopt;
        key.buffer = *w.pBufferInfo;
        break;
    case vk::DescriptorType::eSampler:
        if (!w.pImageInfo) return std::nullopt;
        key.image.sampler = w.pImageInfo->sampler;
        break;
    case vk::DescriptorType::eSampledImage:
    case vk::DescriptorType::eStorageImage:
        if (!w.pImageInfo) return std::nullopt;
        key.image.imageView = w.pImageInfo->imageView;
        key.image.imageLayout = w.pImageInfo->imageLayout;
        break;
    default: return std::nullopt;
    }
    return key;
}

// Scalar layouts reuse the Vulkan descriptor types and binding numbers stored
// by the update template. Only the current resources travel through the queue.
inline constexpr size_t TemplateStride =
    std::max(sizeof(vk::DescriptorBufferInfo), sizeof(vk::DescriptorImageInfo));

template <class Allocate>
const void* PackTemplate(std::span<const vk::WriteDescriptorSet> writes,
                         std::span<const vk::DescriptorType> types, Allocate&& allocate) {
    if (writes.empty() || writes.size() != types.size()) {
        return nullptr;
    }
    for (size_t i = 0; i < writes.size(); ++i) {
        const auto& write = writes[i];
        if (write.pNext || write.dstBinding != i || write.dstArrayElement ||
            write.descriptorCount != 1 || write.descriptorType != types[i] ||
            (types[i] == vk::DescriptorType::eStorageBuffer ? !write.pBufferInfo
                                                          : !write.pImageInfo)) {
            return nullptr;
        }
    }
    auto* out = static_cast<std::byte*>(allocate(TemplateStride * writes.size(), Alignment));
    for (size_t i = 0; i < writes.size(); ++i) {
        if (types[i] == vk::DescriptorType::eStorageBuffer) {
            std::memcpy(out + i * TemplateStride, writes[i].pBufferInfo,
                        sizeof(vk::DescriptorBufferInfo));
        } else {
            std::memcpy(out + i * TemplateStride, writes[i].pImageInfo,
                        sizeof(vk::DescriptorImageInfo));
        }
    }
    return out;
}

// Existing path, also retained as the differential test baseline. pNext chains
// are unchanged: this optimization does not introduce new extension payloads.
template <class Recorder>
std::span<const vk::WriteDescriptorSet> CopyLegacy(
    Recorder& recorder, std::span<const vk::WriteDescriptorSet> source) {
    size_t bytes = source.size_bytes() + 64;
    for (const auto& write : source) {
        bytes += write.descriptorCount * (sizeof(vk::DescriptorBufferInfo) +
            sizeof(vk::DescriptorImageInfo) + sizeof(vk::BufferView)) + 32;
    }
    recorder.ReserveRecordData(bytes);
    const auto copied = recorder.RecordData(source);
    auto* writes = const_cast<vk::WriteDescriptorSet*>(copied.data());
    for (size_t i = 0; i < copied.size(); ++i) {
        auto& write = writes[i];
        if (write.pBufferInfo) write.pBufferInfo = recorder.RecordData(
            std::span{write.pBufferInfo, write.descriptorCount}).data();
        if (write.pImageInfo) write.pImageInfo = recorder.RecordData(
            std::span{write.pImageInfo, write.descriptorCount}).data();
        if (write.pTexelBufferView) write.pTexelBufferView = recorder.RecordData(
            std::span{write.pTexelBufferView, write.descriptorCount}).data();
    }
    return copied;
}

// Shared production/test entry point, including the actual new diagnostics.
// Called only for deferred push descriptors; direct and descriptor-set routes
// stay in Pipeline::BindResources.
template <class Recorder>
std::span<const vk::WriteDescriptorSet> Record(
    Recorder& recorder, std::span<const vk::WriteDescriptorSet> source) {
    const auto packed = Pack(source, [&](size_t bytes, size_t alignment) {
        return recorder.AllocateRecordData(bytes, alignment);
    });
    if (packed.layout.error == Error::SizeOverflow) {
        UNREACHABLE_MSG("Descriptor recording size overflow");
    }
    if (BbStats::Enabled()) {
        BbStats::descriptor_deferred_calls.fetch_add(1, std::memory_order_relaxed);
        BbStats::descriptor_deferred_writes.fetch_add(source.size(), std::memory_order_relaxed);
        if (packed.layout.error == Error::None) {
            BbStats::descriptor_deferred_bytes.fetch_add(packed.layout.bytes, std::memory_order_relaxed);
            BbStats::descriptor_deferred_payloads.fetch_add(packed.layout.payloads, std::memory_order_relaxed);
        } else {
            BbStats::descriptor_pack_fallbacks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return packed.layout.error == Error::None ? packed.writes : CopyLegacy(recorder, source);
}

} // namespace Vulkan::DescriptorRecording
