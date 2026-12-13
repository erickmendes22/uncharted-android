// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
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
        const unsigned index = Index(range.resource, block);
        auto& entry = table[index];
        if (entry.epoch != epoch) {
            auto& bucket = read_buckets[ResourceIndex(range.resource)];
            if (bucket.epoch != epoch) {
                bucket = {epoch, NoEntry, block, block};
            } else {
                bucket.first_block = std::min(bucket.first_block, block);
                bucket.last_block = std::max(bucket.last_block, block);
            }
            entry = {range.resource, block, 0, epoch, bucket.head};
            bucket.head = static_cast<u16>(index);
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
        // Wide buffers often cover several MiB. Walk only live entries for
        // this resource's bucket, with a bounds check before visiting any.
        const auto& bucket = read_buckets[ResourceIndex(range.resource)];
        if (bucket.epoch != epoch || last < bucket.first_block || first > bucket.last_block) {
            return false;
        }
        for (u16 index = bucket.head; index != NoEntry; index = table[index].next) {
            const auto& entry = table[index];
            if (Matches(entry, range, first, last)) {
                return true;
            }
        }
        return false;
    }

    void Clear() noexcept {
        if (++epoch == 0) {
            table = {};
            read_buckets = {};
            epoch = 1;
        }
    }

private:
    static constexpr unsigned PageShift = 12;
    static constexpr unsigned BlockShift = PageShift + 6;
    static constexpr unsigned TableSize = 256;
    static constexpr unsigned ResourceBuckets = 64;
    static constexpr u16 NoEntry = TableSize;

    struct Entry {
        u64 resource = 0;
        u64 block = 0;
        u64 pages = 0;
        u32 epoch = 0;
        u16 next = NoEntry;
    };

    struct Bucket {
        u32 epoch = 0;
        u16 head = NoEntry;
        u64 first_block = 0;
        u64 last_block = 0;
    };

    static unsigned ResourceIndex(u64 resource) noexcept {
        return ((resource ^ (resource >> 15)) * 0x9E3779B97F4A7C15ull) >> 58;
    }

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
    std::array<Bucket, ResourceBuckets> read_buckets{};
    u32 epoch = 1;
};

// Read ranges that do not fit the page table are only queried by writes.
// Keep a bounded exact list until that first query. A barrier that arrives
// first retires the entire list without building a tree. On overflow or a
// query, revert to the original tracker until the next barrier.
class DeferredBufferReads {
public:
    bool Append(const AddressRange& range) noexcept {
        if (materialized || count == ranges.size()) return false;
        ranges[count++] = range;
        return true;
    }

    void Materialize(BarrierTracker& tracker) {
        if (count == 0) return;
        for (unsigned i = 0; i < count; ++i) {
            tracker.InsertRange(ranges[i], Access::Read);
        }
        count = 0;
        materialized = true;
    }

    void Clear() noexcept {
        count = 0;
        materialized = false;
    }

private:
    std::array<AddressRange, 256> ranges{};
    unsigned count = 0;
    bool materialized = false;
};

} // namespace Vulkan
