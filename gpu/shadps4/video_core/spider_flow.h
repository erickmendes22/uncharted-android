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

constexpr unsigned ReadMode(const char* value) {
    if (!value || !value[0] || value[1]) return 0;
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

struct SceneReads {
    unsigned mode = 0, consecutive = 0;
    bool active = false;
    // If the CPU consumed each of the last three versions of the same
    // surface, prefer ordered copies for 60 publications before probing again.
    struct History {
        std::uint32_t image = 0;
        unsigned probes = 0, eager = 0;
    } history[2]{};
    bool Allow(bool result, std::uint32_t image, bool still_pending) {
        auto& h = history[result ? 0 : 1];
        if (still_pending || h.image != image) h = History{image};
        if (h.probes == 3) {
            h.probes = 0;
            h.eager = 60;
        }
        if (h.eager) {
            --h.eager;
            return false;
        }
        return true;
    }
    void Deferred(bool result) { ++history[result ? 0 : 1].probes; }
    bool Flip(unsigned frame, std::uint64_t draws, bool pending) {
        if (!mode || active) return false;
        if (frame < 600 || draws < 512) consecutive = 0;
        else if (consecutive < 24) ++consecutive;
        if (consecutive < 24 || pending) return false;
        active = true;
        return true;
    }
    bool Select(bool result, bool fence) const {
        return active && (result || (mode == 2 && fence));
    }
};

template<class Pages, class Apply>
void PageRuns(const Pages& pages, std::uint64_t size, Apply apply) {
    for (auto i = pages.begin(); i != pages.end();) {
        const auto start = *i++;
        auto end = start + size;
        while (i != pages.end() && *i == end) { ++i; end += size; }
        apply(start, end - start);
    }
}

// ASC can give a peer one turn, never forwarding an uncommitted label.
constexpr bool CanTurn(unsigned op, bool memory, bool me, bool unconditional,
                       unsigned swap, unsigned mask, std::uint64_t address) {
    return op >= 1 && op <= 6 && memory && me && unconditional && !swap && mask &&
           address && !(address & 3) && address <= (1ull << 39) - 4;
}
} // namespace SpiderFlow
