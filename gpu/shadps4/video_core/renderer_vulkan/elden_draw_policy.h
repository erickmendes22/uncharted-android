// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <cstddef>

namespace EldenDraw {
// Directory is separate from the large payloads. A probe never evicts a
// resident entry. Commit only after resolving all views and checking epochs.
struct Bucket {
    std::array<std::uint64_t,4> tags{};
    unsigned hand{};
    unsigned Probe(std::uint64_t key) const {
        for (unsigned i=0; i<tags.size(); ++i)
            if (tags[i] == key) return i;
        return hand;
    }
    void Commit(unsigned way, std::uint64_t key) {
        if (tags[way] != key) {
            tags[way] = key;
            hand = (way + 1) % tags.size();
        }
    }
};

constexpr bool CanFeed(unsigned draws, std::uint64_t pending, bool stored,
                       bool geometry, bool feedback) {
    return stored && geometry && !feedback && !pending && draws >= 416 && draws <= 608;
}
} // namespace EldenDraw
