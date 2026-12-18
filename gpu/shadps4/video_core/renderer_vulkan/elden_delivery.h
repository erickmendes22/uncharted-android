// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstddef>

namespace EldenDelivery {
// Draws and dispatches count guest commands before coalescing. Profile marks
// cannot be used as workload because coalescing removes pass boundaries.
struct Work {
    unsigned draws{}, geometry{}, dispatches{};
    static constexpr bool Close(unsigned a, unsigned b) {
        return a > b ? a-b <= a/20 : b-a <= b/20;
    }
    constexpr bool Matches(Work b) const {
        return draws && b.draws && Close(draws,b.draws) &&
               Close(geometry,b.geometry) && Close(dispatches,b.dispatches);
    }
};

// Closed scope only, before the normal first-feed threshold. Advancing
// never adds a second submission. Leave a draining producer alone.
constexpr bool Advance(unsigned geometry, std::uint64_t pending, bool open,
                       bool draining, bool already_sent) {
    if (already_sent || open || draining || geometry < 48 || geometry >= 384) return false;
    return pending == 0 || (pending == 1 && geometry >= 224);
}

// A synchronous refresh publishes each texel. A deferred batch publishes
// the previous sample to every address and consumes only the final new texel.
constexpr std::size_t FirstCopy(std::size_t valid, bool refresh, bool optimize) {
    return optimize && !refresh && valid ? valid - 1 : 0;
}
}
