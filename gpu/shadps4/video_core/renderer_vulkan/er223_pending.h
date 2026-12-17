// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
namespace Elden223 {
// Owned exclusively by the PM4 producer. Adding or extending a write
// invalidates every negative. Completion and pruning only remove hazards.
struct PendingMiss {
    using U = std::uint64_t;
    struct Entry { U address{}, bytes{}, serial{}; };
    std::array<Entry,256> table{};
    U serial{1};
    void Invalidate() {
        if (++serial == 0) { table.fill({}); serial = 1; }
    }
    Entry& Slot(U address, U bytes) {
        return table[((address>>4) ^ (address>>18) ^ bytes) & 255];
    }
    bool Hit(const Entry& e, U address, U bytes) const {
        return e.serial == serial && e.address == address && e.bytes == bytes;
    }
};
}
