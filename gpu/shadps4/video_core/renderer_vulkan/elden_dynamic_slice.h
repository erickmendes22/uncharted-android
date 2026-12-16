// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace Er211 {
constexpr bool DynamicSlice(std::uint64_t bytes, std::uint64_t used, bool active,
                            bool read_only, bool plain, bool cpu_dirty) {
    constexpr auto cap = 6ull<<20;
    return active && read_only && plain && cpu_dirty && bytes>16384 && bytes<=1048576 &&
           used<=cap && bytes<=cap-used;
}
}
