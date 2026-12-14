// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <optional>

namespace EldenPerf {
// Preserve the entire Android window, including any pillarbox bars. Round the
// width to an even pixel count so the 1280-wide content can stay centered.
constexpr std::uint32_t PresentWidth720(std::uint32_t w, std::uint32_t h) {
    if (h <= 720 || std::uint64_t(w) * 9 < std::uint64_t(h) * 16) return 0;
    return static_cast<std::uint32_t>((std::uint64_t(w) * 360 + h / 2) / h * 2);
}

// Don't force a second submission for the small tail of a frame.
constexpr bool ProbeQueue(std::uint32_t draws, std::uint32_t next, bool legacy) {
    return draws >= next && (legacy || draws <= 672);
}
constexpr std::uint64_t SpillLimit(std::uint64_t base, bool extended) {
    constexpr std::uint64_t mib = 1024 * 1024;
    return std::min(base + (extended ? 5 : 3) * mib, 8 * mib);
}
// Only extend an exhausted spill budget while a stored geometry pass is
// open. Reserve without waiting and keep the original explicit budget controls.
constexpr bool OpenGeometrySpill(std::uint64_t used, std::uint64_t size, bool open) {
    constexpr std::uint64_t cap = 8 * 1024 * 1024;
    return open && size && size <= 65536 && used <= cap && size <= cap - used;
}
constexpr std::uint64_t SetIndex(std::uint64_t key, bool expanded) {
    return expanded ? (key >> 1) : key;
}

// Keep separate space for dynamic mesh data. Geometry must not evict the
// existing material budget. Static meshes remain in their resident arena.
constexpr bool CanStreamMesh(std::uint64_t used, std::uint64_t bytes, bool rendering) {
    constexpr std::uint64_t cap = 3 * 1024 * 1024;
    return rendering && bytes > 16 * 1024 && bytes <= 256 * 1024 &&
           used <= cap && bytes <= cap - used;
}
constexpr bool FeedGeometry(std::uint32_t draws, std::uint64_t pending) {
    // Allow one previous submission only in the middle of geometry.
    return pending == 0 || (pending == 1 && draws >= 416 && draws <= 608);
}
constexpr bool FeedEmptyQueue(std::uint64_t pending, bool legacy) {
    return pending == 0 || (legacy && pending == 1);
}

// Streaming does not clear CPU-dirty state: another binding of the same range
// can copy it again. The arena fallback synchronizes that state and permits
// reuse, so rejected candidate bytes are not a fixed demand that can safely
// size a larger budget. Keep the bounded baseline; explicit overrides are
// for device comparisons, not an automatically selected performance policy.
constexpr std::uint64_t SceneStreamBudget = 1024 * 1024;
constexpr std::uint64_t MaxSceneStreamBudget = 8 * 1024 * 1024;
constexpr std::uint64_t SceneStreamBudgetFromKiB(std::uint64_t kib) {
    return std::min(kib, MaxSceneStreamBudget / 1024) * 1024;
}
constexpr bool FitsSceneStream(std::uint64_t used, std::uint64_t bytes,
                               std::uint64_t budget = SceneStreamBudget) {
    return used <= budget && bytes <= budget - used;
}

// A cache result cannot survive a change in the registered image set.
constexpr bool ReuseExact(bool unique, bool registered, std::uint64_t saved,
                          std::uint64_t current) {
    return unique && registered && saved == current;
}

template<class Image>
bool SameLayout(const Image& a, const Image& b) {
    if (a.guest_address != b.guest_address || a.guest_size != b.guest_size ||
        a.size != b.size || a.resources != b.resources || a.pixel_format != b.pixel_format ||
        a.type != b.type || a.num_bits != b.num_bits || a.num_samples != b.num_samples ||
        a.pitch != b.pitch || a.tile_mode != b.tile_mode || a.array_mode != b.array_mode ||
        a.bank_swizzle != b.bank_swizzle || a.alt_tile != b.alt_tile ||
        a.micro_tiled_mips != b.micro_tiled_mips ||
        a.props.is_tiled != b.props.is_tiled || a.props.is_pow2 != b.props.is_pow2 ||
        a.props.is_block != b.props.is_block || a.props.is_volume != b.props.is_volume ||
        a.props.is_depth != b.props.is_depth || a.props.has_stencil != b.props.has_stencil ||
        a.resources.levels > a.mips_layout.size()) return false;
    for (std::uint32_t i = 0; i < a.resources.levels; ++i) {
        const auto& x = a.mips_layout[i];
        const auto& y = b.mips_layout[i];
        if (x.offset != y.offset || x.size != y.size || x.pitch != y.pitch ||
            x.height != y.height) return false;
    }
    return true;
}

// Only after the existing disjoint-write / read-alias validation has passed.
// Sort by destination is already done by that validator.
template<class Range>
std::size_t CoalesceSorted(std::span<Range> ranges, std::uint64_t max_size = 16 * 1024) {
    std::size_t n = 0;
    for (const auto& r : ranges) {
        if (n && r.size <= max_size && ranges[n-1].size <= max_size - r.size &&
                 ranges[n-1].src + ranges[n-1].size == r.src &&
                 ranges[n-1].dst + ranges[n-1].size == r.dst)
            ranges[n-1].size += r.size;
        else
            ranges[n++] = r;
    }
    return n;
}

// A copy batch must not acquire source data from a page also being written.
constexpr bool SeparatePages(std::uint64_t src_begin, std::uint64_t src_end,
                             std::uint64_t dst_begin, std::uint64_t dst_end) {
    if (src_begin >= src_end || dst_begin >= dst_end) return false;
    return ((src_end - 1) >> 12) < (dst_begin >> 12) ||
           ((dst_end - 1) >> 12) < (src_begin >> 12);
}
struct MipWindow { std::uint64_t begin, end; };

// No gaps, no overflow, no partial tile, and no full-size replacement.
template<class Mip>
std::optional<MipWindow> DenseMipWindow(std::span<const Mip> mips, std::uint32_t first,
    std::uint32_t last, std::uint64_t total, std::uint64_t alignment) {
    if (first > last || last >= mips.size() || !alignment) return {};
    const std::uint64_t begin = mips[first].offset;
    if (begin >= total || begin % alignment) return {};
    std::uint64_t end = begin;
    for (std::uint32_t i = first; i <= last; ++i) {
        const auto& m = mips[i];
        if (m.offset != end || !m.size || m.size > total - end ||
            m.size % alignment) return {};
        end += m.size;
    }
    if (end - begin >= total) return {};
    return MipWindow{begin,end};
}
} // namespace EldenPerf
