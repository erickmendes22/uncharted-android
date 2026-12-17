// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace Vulkan::EldenWork {
// Retain the full buffer hazard history when flushing image transitions alone.
// No write visibility or read-before-write dependency may be dropped.
constexpr bool FlushBufferHistory(bool enabled, bool buffer_dependency,
                                  bool has_images, bool has_writes,
                                  unsigned retained) {
    return !enabled || buffer_dependency || !has_images || has_writes || retained >= 16;
}


// Zero width/height encodes the whole attachment. Nonzero rectangles are
// aligned atlas cells, not a change in viewport, scissor or image resolution.
struct ShadowArea {
    std::uint16_t x{}, y{}, width{}, height{};
    constexpr bool operator==(const ShadowArea&) const = default;
    constexpr bool Restricted() const { return width != 0 && height != 0; }
};

constexpr ShadowArea ChooseShadowArea(std::int32_t x, std::int32_t y,
                                      std::uint32_t width, std::uint32_t height,
                                      bool same_open_pass, ShadowArea open_area) {
    constexpr std::uint32_t Atlas = 4096;
    // Only constrain a nonempty scissor wholly in the original render area.
    if (x < 0 || y < 0 || width == 0 || height == 0 ||
        std::uint64_t(x) + width > Atlas || std::uint64_t(y) + height > Atlas) {
        return {};
    }
    const auto fits = [&](ShadowArea a) {
        return std::uint32_t(x) >= a.x && std::uint32_t(y) >= a.y &&
               std::uint32_t(x) + width <= std::uint32_t(a.x) + a.width &&
               std::uint32_t(y) + height <= std::uint32_t(a.y) + a.height;
    };
    if (same_open_pass) {
        // Never split an existing full-size pass merely to narrow its area.
        // If a draw leaves an open cell, widen once to the full atlas.
        return open_area.Restricted() && fits(open_area) ? open_area : ShadowArea{};
    }
    for (const std::uint32_t cell : {1024u, 2048u}) {
        const ShadowArea candidate{std::uint16_t(std::uint32_t(x) / cell * cell),
                                   std::uint16_t(std::uint32_t(y) / cell * cell),
                                   std::uint16_t(cell), std::uint16_t(cell)};
        if (fits(candidate)) return candidate;
    }
    return {};
}

// Narrow only after four complete scopes stayed within their first cell.
// Predicting poorly can add a STORE/LOAD pair when the scissor moves.
class ShadowScopeHistory {
public:
    ShadowArea Select(std::int32_t x, std::int32_t y, std::uint32_t w, std::uint32_t h,
                      bool same, ShadowArea open) {
        if (!same) {
            if (cooldown) --cooldown;
            stable = candidate.Restricted() ? std::min(4u, stable + 1) : 0;
            candidate = ChooseShadowArea(x, y, w, h, false, {});
            return !cooldown && stable == 4 ? candidate : ShadowArea{};
        }
        // Track the hypothetical area even while recording a full scope.
        candidate = ChooseShadowArea(x, y, w, h, true, candidate);
        if (!open.Restricted()) return {};
        const auto area = ChooseShadowArea(x, y, w, h, true, open);
        if (!area.Restricted()) cooldown = 65; // Leave the next 64 scopes full.
        return area;
    }
private:
    ShadowArea candidate{};
    unsigned stable{}, cooldown{};
};

struct CopySide {
    std::uint64_t begin{}, end{};
    bool exact{};
};
struct CopyPlan {
    CopySide source, destination;
};

// Keep the existing bounding fast path for dense/large batches. For a small
// sparse batch, track only the intervals actually read or written, rather
// than turning the holes into hazards. The two sides are independent.
template <class Copy>
CopyPlan PlanCopies(std::span<const Copy> copies) {
    if (copies.size() <= 4) return {{0, 0, true}, {0, 0, true}};
    CopyPlan plan{{std::numeric_limits<std::uint64_t>::max(), 0, false},
                  {std::numeric_limits<std::uint64_t>::max(), 0, false}};
    std::uint64_t total = 0;
    for (const auto& c : copies) {
        const auto n = std::uint64_t(c.size);
        plan.source.begin = std::min(plan.source.begin, std::uint64_t(c.srcOffset));
        plan.source.end = std::max(plan.source.end, std::uint64_t(c.srcOffset) + n);
        plan.destination.begin = std::min(plan.destination.begin, std::uint64_t(c.dstOffset));
        plan.destination.end = std::max(plan.destination.end, std::uint64_t(c.dstOffset) + n);
        total += std::min(n, std::numeric_limits<std::uint64_t>::max() - total);
    }
    // Bound CPU bookkeeping: at most 32 interval operations on a sparse side.
    // Require at least 75% holes before paying for the extra exact lookups.
    if (copies.size() <= 32) {
        plan.source.exact = total < (plan.source.end - plan.source.begin) / 4;
        plan.destination.exact = total < (plan.destination.end - plan.destination.begin) / 4;
    }
    return plan;
}

template <bool Destination, class Copy, class F>
void VisitCopySide(std::span<const Copy> copies, const CopySide& side, F&& visit) {
    if (copies.empty()) return;
    if (!side.exact) {
        visit(side.begin, side.end - side.begin);
        return;
    }
    for (const auto& c : copies) {
        visit(std::uint64_t(Destination ? c.dstOffset : c.srcOffset), std::uint64_t(c.size));
    }
}

// Submission-local immutable payloads. A hit requires exact flat data and
// program identity; addresses/hashes alone never justify reuse. The arena
// backing the saved pointers must outlive this cache and all readers.
template <class Stage, std::size_t Slots = 128>
class StagePayloadCache {
public:
    const Stage* Find(const Stage& key) const {
        const auto i = Index(key);
        if (!(present[i/64] & (std::uint64_t{1} << (i%64)))) return nullptr;
        const auto& entry = entries[i];
        if (!entry.program || entry.program != key.program || entry.hash != key.hash ||
            entry.hw_stage != key.hw_stage || entry.pgm_base != key.pgm_base ||
            entry.flat_size != key.flat_size ||
            (key.flat_size && std::memcmp(entry.flat, key.flat,
                                          std::size_t(key.flat_size) * sizeof(std::uint32_t)))) {
            return nullptr;
        }
        return &entry;
    }
    void Store(const Stage& stage) {
        const auto i = Index(stage);
        entries[i] = stage;
        present[i/64] |= std::uint64_t{1} << (i%64);
    }
    void Clear() { present.fill(0); }

private:
    static std::size_t Index(const Stage& key) {
        auto h = std::uint64_t(reinterpret_cast<std::uintptr_t>(key.program)) ^ key.hash;
        h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdULL;
        return std::size_t((h ^ (h >> 33)) % Slots);
    }
    std::array<std::uint64_t, (Slots+63)/64> present{};
    std::array<Stage, Slots> entries{};
};

} // namespace Vulkan::EldenWork
