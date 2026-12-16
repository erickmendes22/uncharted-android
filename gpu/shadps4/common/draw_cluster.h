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

// On 6+2 CPUs with six equivalent performance cores, keep the command
// producer off the two cores shared by the draw consumer and game thread.
// A missing frequency or a three-tier layout must leave the OS mask intact.
constexpr std::uint64_t CommandCluster(const std::array<unsigned,64>& khz) {
    const auto draw = DrawCluster(khz);
    if (!draw) return 0;
    unsigned count=0, prime=0, fastest=0, slowest=~0u;
    std::uint64_t mask=0;
    for (unsigned i=0; i<khz.size(); ++i) {
        if (!khz[i]) continue;
        const auto bit = std::uint64_t{1} << i;
        if (bit & draw) { ++prime; continue; }
        ++count;
        if (khz[i] > fastest) fastest=khz[i];
        if (khz[i] < slowest) slowest=khz[i];
        mask |= bit;
    }
    return prime==2 && count==6 && std::uint64_t(slowest)*100 >= std::uint64_t(fastest)*95
        ? mask : 0;
}
}
