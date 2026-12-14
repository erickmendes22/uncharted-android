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
// An unsuccessful early probe must preserve the original 192-draw opportunity.
constexpr unsigned NextClosedProbe(unsigned draws) {
    return draws < 192 ? 192 : draws + 64;
}

// A queued submit can be waiting in the Vulkan recorder. The oldest work
// is worth dispatching early only when the producer is already draining.
constexpr bool FeedClosed(unsigned draws, std::uint64_t pending, bool draining) {
    // The first 128-draw batch may only go to an empty queue.
    if (draws < 128 || draws > 672 || pending > 1) return false;
    return !pending || (draws >= (draining ? 288u : 384u) && draws <= 608);
}
} // namespace EldenDraw
