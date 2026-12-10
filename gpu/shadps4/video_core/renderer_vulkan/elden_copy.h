// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include "common/types.h"

namespace Vulkan::EldenCopy {

constexpr u64 ShaderHash = 0xa3dcd95b;
constexpr std::array<u32, 20> ShaderCode{
    0xbeeb03ff, 13,         0x7e02020c, 0xe0082000, 0x80010101,
    0xbf8c0f70, 0x7dac0103, 0xbf88000b, 0xd2ba0002, 0x04010102,
    0xe0002000, 0x80000202, 0xd2ba0000, 0x04010101, 0xd1a80000,
    0x0002000a, 0xbf8c0f70, 0xe0102000, 0x80020200, 0xbf810000,
};
constexpr u32 DestinationSlot = 2;
constexpr u32 MaxGroups = 4096;
constexpr u32 ParameterSlot = 1;

// V# fields used by BUFFER_LOAD_FORMAT_X/XYZ and BUFFER_STORE_FORMAT_X.
// Memory type and inactive swizzle/element/index fields do not change a linear
// R32_UINT access. Keep the destination selection, numeric/data formats, ADD_TID
// and buffer type exact (the caller checks stride and the swizzle enable bits).
constexpr bool IsLinearU32Word(u32 word) {
    return (word & 0xc087ffffu) == 0x00024004u;
}

constexpr bool FitsParameterWindow(u32 first, u32 groups, u32 records) {
    return groups != 0 && groups <= MaxGroups && u64(first) + groups + 2 <= records;
}

// Bachata C2. Each group reads a stride-four XYZ record. X is the destination
// index and Z is the inclusive limit on the local thread index.
constexpr u32 DestinationRecords(std::span<const u32> table, u32 threads, u32 original) {
    if (table.size() < 3 || table.size() > MaxGroups + 2 || threads == 0 || threads > 1024) {
        return original;
    }
    u64 records = 0;
    for (size_t group = 0; group + 2 < table.size(); ++group) {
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
