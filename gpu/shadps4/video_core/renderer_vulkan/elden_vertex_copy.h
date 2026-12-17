// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace EldenVertex {
using U = std::uint64_t;
constexpr U Bytes = 45 * 64 * 4;
// Only the X component participates. Format 4, numeric type UINT or SINT,
// identity X, no ADD_TID, no swizzling. Reject normalized and float conversions.
constexpr bool Linear(std::uint32_t word) {
    const auto fmt = word & 0xc087f007u;
    return fmt == 0x24004u || fmt == 0x25004u;
}
constexpr bool Kernel(U fingerprint, unsigned words, unsigned users, unsigned groups,
                      unsigned x, unsigned y, unsigned z, bool origin) {
    // The verified program computes abs((group.x << 6) - 0) + lane.x,
    // loads X from s[0:3], and stores X to s[4:7] iff index < s6.
    return words == 13 && fingerprint == 0x1e6ae314b47784b1ULL && users == 8 &&
           (groups & 1) && x == 64 && y == 1 && z == 1 && origin;
}
constexpr bool Aligned(U src, U dst) {
    return !((src | dst) & 3) && src <= ~U{} - Bytes && dst <= ~U{} - Bytes;
}
}
