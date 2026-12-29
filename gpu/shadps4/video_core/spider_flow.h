// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace SpiderFlow {
// The smaller surface has a separate backing allocation. Never publish
// 64 KiB into a 32 KiB guest mapping or assume a padded row is packed.
constexpr std::uint64_t FenceBytes(unsigned width, unsigned height, unsigned pitch,
                                   std::uint64_t available) {
    if ((width != 128 && width != 256) || height != 128 || pitch != width) return 0;
    const auto bytes = std::uint64_t(width) * height * sizeof(std::uint16_t);
    return available >= bytes ? bytes : 0;
}

// ASC can give a peer one turn, never forwarding an uncommitted label.
constexpr bool CanTurn(unsigned op, bool memory, bool me, bool unconditional,
                       unsigned swap, unsigned mask, std::uint64_t address) {
    return op >= 1 && op <= 6 && memory && me && unconditional && !swap && mask &&
           address && !(address & 3) && address <= (1ull << 39) - 4;
}
} // namespace SpiderFlow
