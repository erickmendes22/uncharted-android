// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/elden_perf.h"

namespace Vulkan::EldenCopy {

constexpr u64 ShaderHash = 0xa3dcd95b;
constexpr std::array<u32, 20> ShaderCode{
    0xbeeb03ff, 13,         0x7e02020c, 0xe0082000, 0x80010101,
    0xbf8c0f70, 0x7dac0103, 0xbf88000b, 0xd2ba0002, 0x04010102,
    0xe0002000, 0x80000202, 0xd2ba0000, 0x04010101, 0xd1a80000,
    0x0002000a, 0xbf8c0f70, 0xe0102000, 0x80020200, 0xbf810000,
};
constexpr u32 MaxGroups = 4096;

struct CopyRange {
    u64 src{}, dst{}, size{};
};
constexpr CopyRange RecordRange(u32 dst, u32 src, u32 last, u32 threads,
                                u32 src_records, u32 dst_records) {
    if (src >= src_records || dst >= dst_records || !threads) return {};
    const u64 count = std::min({u64(last) + 1, u64(threads),
                               u64(src_records) - src, u64(dst_records) - dst});
    return {u64(src)*4, u64(dst)*4, count*4};
}
constexpr bool Overlaps(u64 a, u64 as, u64 b, u64 bs) {
    return a < b + bs && b < a + as;
}
constexpr bool Contiguous(const CopyRange& a, const CopyRange& b) {
    return a.src + a.size == b.src && a.dst + a.size == b.dst;
}
// Replacement copies require disjoint writes and no reads that alias a write.
inline bool ValidateDisjointWrites(std::span<const CopyRange> ranges,
                                   std::vector<CopyRange>* coalesced = nullptr) {
    if (ranges.size() <= 1) {
        return ranges.empty() ||
               !Overlaps(ranges[0].src, ranges[0].size, ranges[0].dst, ranges[0].size);
    }

    std::vector<CopyRange> reads(ranges.begin(), ranges.end());
    std::ranges::sort(reads, {}, &CopyRange::src);
    std::vector<CopyRange> writes(ranges.begin(), ranges.end());
    std::ranges::sort(writes, {}, &CopyRange::dst);
    size_t read = 0;
    u64 last_write_end = 0;
    u64 last_read_end = 0;
    for (const auto& write : writes) {
        const u64 write_end = write.dst + write.size;
        while (read < reads.size() && reads[read].src < write_end) {
            last_read_end = std::max(last_read_end, reads[read].src + reads[read].size);
            ++read;
        }
        if (last_write_end > write.dst || last_read_end > write.dst) {
            return false;
        }
        last_write_end = write_end;
    }
    if (coalesced) {
        writes.resize(EldenPerf::CoalesceSorted(std::span{writes}));
        *coalesced = std::move(writes);
    }
    return true;
}

constexpr u32 InvalidSlot = ~0u;
constexpr u32 ParameterSgpr = 4; // BUFFER_LOAD_FORMAT_XYZ: s[4:7]
constexpr u32 DestinationSgpr = 8; // BUFFER_STORE_FORMAT_X: s[8:11]

struct BoundDescriptor {
    std::array<u32, 4> words{};
    bool valid{};
    bool written{};
};

// The recompiler may number the two read descriptors in instruction-use order,
// not SGPR order. Match the descriptor actually used by the known shader.
constexpr u32 FindSlot(std::span<const BoundDescriptor> bindings,
                       const std::array<u32, 4>& expected, bool written) {
    u32 result = InvalidSlot;
    for (u32 i = 0; i < bindings.size(); ++i) {
        if (!bindings[i].valid || bindings[i].written != written ||
            bindings[i].words != expected) continue;
        if (result != InvalidSlot) return InvalidSlot;
        result = i;
    }
    return result;
}

// V# fields used by BUFFER_LOAD_FORMAT_X/XYZ and BUFFER_STORE_FORMAT_X.
// Memory type and inactive swizzle/element/index fields do not change a linear
// R32_UINT access. Keep the destination selection, numeric/data formats, ADD_TID
// and buffer type exact (the caller checks stride and the swizzle enable bits).
constexpr bool IsLinearU32Word(u32 word) {
    return (word & 0xc087ffffu) == 0x00024004u;
}

constexpr bool FitsParameterWindow(u32 first, u32 groups, u32 records, u32 stride_words = 1) {
    if (!groups || groups > MaxGroups || (stride_words != 1 && stride_words != 3)) return false;
    return u64(first) + groups + (stride_words == 1 ? 2 : 0) <= records;
}

// BUFFER_LOAD_FORMAT_XYZ accepts a linear UINT XYZ record. Only the first
// three destination selectors matter; the unused W selector may vary.
constexpr bool IsLinearU32XYZWord(u32 word) {
    return (word & 0xc087f1ffu) == (0x0006c000u | 4u | (5u << 3) | (6u << 6));
}

// The three components are destination index, source index and inclusive
// local-thread limit. A stride-12 V# reads non-overlapping XYZ records.
constexpr u32 DestinationRecords(std::span<const u32> table, u32 threads, u32 original,
                                 u32 stride_words = 1) {
    if ((stride_words != 1 && stride_words != 3) || table.size() < 3 ||
        table.size() > MaxGroups * stride_words + (stride_words == 1 ? 2 : 0) ||
        (stride_words == 3 && table.size() % 3 != 0) || threads == 0 || threads > 1024) {
        return original;
    }
    u64 records = 0;
    for (size_t group = 0; group + 2 < table.size(); group += stride_words) {
        const u32 first = table[group];
        const u64 count = std::min(u64(table[group + 2]) + 1, u64(threads));
        const u64 end = first + count;
        if (end > std::numeric_limits<u32>::max()) {
            return original;
        }
        if (first < original) {
            records = std::max(records, std::min(end, u64(original)));
        }
    }
    return records != 0 ? static_cast<u32>(records) : original;
}

} // namespace Vulkan::EldenCopy
