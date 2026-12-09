// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "video_core/renderer_vulkan/vk_barrier_tracker.h"

namespace Vulkan {

// Store page-rounded read accesses as bitmaps. Conflicts and larger inserts
// stay in the exact range tracker, so the table never has to evict a live read.
class BufferReadPages {
public:
    bool Insert(const AddressRange& range) noexcept {
        const u64 block = range.range_start >> BlockShift;
        if (range.range_end >> BlockShift != block) {
            return false;
        }
        auto& entry = table[Index(range.resource, block)];
        if (entry.epoch != epoch) {
            entry = {range.resource, block, 0, epoch};
        } else if (entry.resource != range.resource || entry.block != block) {
            return false;
        }
        entry.pages |= RangeMask(range.range_start, range.range_end);
        return true;
    }

    bool Overlaps(const AddressRange& range) const noexcept {
        const u64 first = range.range_start >> BlockShift;
        const u64 last = range.range_end >> BlockShift;
        if (last < first) {
            return false;
        }
        if (last - first < 4) {
            for (u64 block = first; block <= last; ++block) {
                const auto& entry = table[Index(range.resource, block)];
                if (entry.block == block && Matches(entry, range, first, last)) {
                    return true;
                }
            }
            return false;
        }
        // Bound the cost of wide write queries independently of their size.
        for (const auto& entry : table) {
            if (Matches(entry, range, first, last)) {
                return true;
            }
        }
        return false;
    }

    void Clear() noexcept {
        if (++epoch == 0) {
            table = {};
            epoch = 1;
        }
    }

private:
    static constexpr unsigned PageShift = 12;
    static constexpr unsigned BlockShift = PageShift + 6;
    static constexpr unsigned TableSize = 256;

    struct Entry {
        u64 resource = 0;
        u64 block = 0;
        u64 pages = 0;
        u32 epoch = 0;
    };

    static unsigned Index(u64 resource, u64 block) noexcept {
        const u64 hash = (resource ^ (resource >> 9) ^ (block * 0x9E3779B97F4A7C15ull)) *
                         0xD6E8FEB86659FD93ull;
        return hash >> 56;
    }

    static u64 RangeMask(u64 start, u64 end) noexcept {
        const u64 lo = (start >> PageShift) & 63;
        const u64 hi = (end >> PageShift) & 63;
        return (~u64{0} << lo) & (~u64{0} >> (63 - hi));
    }

    bool Matches(const Entry& entry, const AddressRange& range, u64 first, u64 last) const noexcept {
        if (entry.epoch != epoch || entry.resource != range.resource ||
            entry.block < first || entry.block > last) {
            return false;
        }
        const u64 low = entry.block == first ? range.range_start : 0;
        const u64 high = entry.block == last ? range.range_end : ~u64{0};
        return (entry.pages & RangeMask(low, high)) != 0;
    }

    std::array<Entry, TableSize> table{};
    u32 epoch = 1;
};

} // namespace Vulkan
