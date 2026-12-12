// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>

namespace Common {
// Only the draw consumer is restricted. Leave single-prime and symmetric
// machines to the OS. Zero denotes an unavailable or inaccessible CPU.
constexpr std::uint64_t DrawCluster(const std::array<unsigned,64>& khz) {
    unsigned peak = 0, available = 0;
    for (auto f : khz) {
        if (f > peak) peak = f;
        available += f != 0;
    }
    if (available < 4) return 0;
    unsigned count = 0;
    std::uint64_t mask = 0;
    for (unsigned i = 0; i < khz.size(); ++i) {
        if (std::uint64_t{khz[i]} * 100 >= std::uint64_t{peak} * 95) {
            mask |= std::uint64_t{1} << i;
            ++count;
        }
    }
    return count >= 2 && count < available ? mask : 0;
}
}
