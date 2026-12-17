// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "elden_candidate.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "common/types.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/pm4_stream.h"

namespace Vulkan::DrawPrep {

inline bool IsDirectDraw(const AmdGpu::PM4Header* header) {
    using AmdGpu::PM4ItOpcode;
    if (header->type != 3) {
        return false;
    }
    const auto opcode = header->type3.opcode;
    return opcode == PM4ItOpcode::DrawIndex2 || opcode == PM4ItOpcode::DrawIndexOffset2 ||
           opcode == PM4ItOpcode::DrawIndexAuto;
}

template <typename Func>
bool ForEachPacketWhile(std::span<const u32> commands, Func&& func) {
    while (!commands.empty()) {
        const auto packet = AmdGpu::ReadPm4Packet(commands);
        if (packet.empty()) return true;
        const auto* header = reinterpret_cast<const AmdGpu::PM4Header*>(packet.data());
        if (header->type != 2 && !func(packet, header)) return false;
        if (AmdGpu::IsPm4IndirectChain(packet)) {
            // The GPU thread handles the target at execution time, just like a nested IB.
            return true;
        }
        commands = commands.subspan(packet.size());
    }
    return true;
}

template <typename Func>
void ForEachPacket(std::span<const u32> commands, Func&& func) {
    ForEachPacketWhile(commands, [&](auto packet, const auto* header) {
        func(packet, header);
        return true;
    });
}

/// One consumer advances this monotonically within one submission, after deciding whether
/// to use the prepared draw. Progress must not shorten its opportunity to acquire Ready.
/// Separate submissions never share a progress counter.
class Progress {
public:
    void ConsumeThrough(u32 next_ordinal) noexcept {
        consumed.store(next_ordinal, std::memory_order_release);
    }

    [[nodiscard]] bool IsNeeded(u32 ordinal) const noexcept {
        return ordinal >= consumed.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool AllConsumed(u32 count) const noexcept {
        return consumed.load(std::memory_order_acquire) >= count;
    }

private:
    std::atomic<u32> consumed{0};
};

enum class Result { Obsolete, Unavailable, Ready };

/// Select returns the stage count, or nullopt when the ordinary selection cannot prepare
/// this draw. These gates skip only speculative callbacks, never register replay. A draw
/// whose callbacks have all finished is still published: a final progress check would save
/// no work and could prevent the consumer from accepting a just-completed payload.
template <typename Select, typename Stage, typename Vertex>
Result PrepareIfNeeded(const Progress& progress, u32 ordinal, Select&& select, Stage&& stage,
                       Vertex&& vertex) {
    if (!progress.IsNeeded(ordinal)) {
        return Result::Obsolete;
    }
    const std::optional<u32> count = select();
    if (!count) {
        return Result::Unavailable;
    }
    for (u32 i = 0; i < *count; ++i) {
        if (!progress.IsNeeded(ordinal)) {
            return Result::Obsolete;
        }
        stage(i);
    }
    if (!progress.IsNeeded(ordinal)) {
        return Result::Obsolete;
    }
    vertex();
    return Result::Ready;
}

/// Flattened data of one submission. Chunks never move; completed appends are immutable and
/// readable after the containing draw's Ready release, while its worker keeps appending.
/// Readers use the exact element counts supplied to AppendArray, never padding or spare
/// capacity. The worker transfers chunk ownership to its still-live submission at the end.
struct FlatArena {
    static constexpr size_t ChunkWords = 16 * 1024;
#if defined(BB_ELDEN_PM4_SHORT)
    size_t capacity = EldenCandidate::Enabled() ? 4096 : ChunkWords;
#else
    static constexpr size_t capacity = ChunkWords;
#endif
    std::vector<std::unique_ptr<u32[]>> chunks;
    size_t used = ChunkWords;

    const u32* Append(const std::vector<u32>& data) {
        return AppendArray(data.data(), data.size());
    }

    /// Trivially copyable elements, 8-byte aligned (sharps hold u64 bit fields). Only the
    /// copied bytes are initialized; no consumer may read the alignment/word padding.
    template <typename T>
    const T* AppendArray(const T* data, size_t count) {
        auto* dst = Reserve<T>(count);
        if (count) std::memcpy(dst, data, count * sizeof(T));
        return reinterpret_cast<const T*>(dst);
    }

    template <typename T, typename Generate>
    const T* GenerateArray(size_t count, Generate generate) {
        auto* dst = reinterpret_cast<std::byte*>(Reserve<T>(count));
        for (size_t i = 0; i < count; ++i) {
            const T value = generate(i);
            std::memcpy(dst + i * sizeof(T), &value, sizeof(T));
        }
        return reinterpret_cast<const T*>(dst);
    }

    std::byte* AllocateVertexBytes(size_t count) {
        return reinterpret_cast<std::byte*>(Reserve<std::byte>(count));
    }

private:
    template <typename T>
    u32* Reserve(size_t count) {
        static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
        const size_t words = (count * sizeof(T) + sizeof(u32) - 1) / sizeof(u32);
        used = (used + 1) & ~size_t(1);
        if (chunks.empty() || used > capacity || words > capacity - used) {
            chunks.push_back(std::make_unique_for_overwrite<u32[]>(std::max(capacity, words)));
            used = 0;
        }
        u32* dst = chunks.back().get() + used;
        used += words;
        return dst;
    }
};

} // namespace Vulkan::DrawPrep
