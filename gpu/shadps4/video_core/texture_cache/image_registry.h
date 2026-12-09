// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <limits>
#include <mutex>

#include "common/types.h"

namespace VideoCore {

// A texture lookup can only change when an image overlapping its guest range is
// registered or removed. Bucket collisions invalidate extra lookups, never fewer.
class ImageRegistry {
    static constexpr u32 BucketBits = 12;
    static constexpr u32 BucketCount = 1u << BucketBits;
    static constexpr u32 BucketMask = BucketCount - 1;
    static constexpr u32 GuestBlockShift = 20;
    static constexpr u32 MaxTrackedBlocks = 4;

public:
    [[nodiscard]] u64 Generation() const noexcept {
        return generation.load(std::memory_order_acquire);
    }

    static u32 SpanFor(u64 address, u64 size) noexcept {
        if (size == 0 || size - 1 > std::numeric_limits<u64>::max() - address) {
            return 0;
        }
        const u64 first = address >> GuestBlockShift;
        const u64 last = (address + size - 1) >> GuestBlockShift;
        const u64 count = last - first + 1;
        if (count > MaxTrackedBlocks) {
            return 0;
        }
        return (u32(count) << BucketBits) | (u32(first) & BucketMask);
    }

    // Called when all callers relying on Generation() must see a new registry entry.
    void Change(u64 address, u64 size, bool track_ranges) {
        std::scoped_lock lock{write_mutex};
        const u64 next = generation.load(std::memory_order_relaxed) + 1;
        if (track_ranges && size != 0) {
            const u64 first = address >> GuestBlockShift;
            const u64 last = (address + size - 1) >> GuestBlockShift;
            if (size - 1 > std::numeric_limits<u64>::max() - address ||
                last - first >= BucketCount) {
                wide_change.store(next, std::memory_order_relaxed);
            } else {
                for (u64 block = first; block <= last; ++block) {
                    buckets[block & BucketMask].store(next, std::memory_order_relaxed);
                }
            }
        }
        generation.store(next, std::memory_order_release);
    }

    // Callers first acquire Generation(), which publishes the associated stamps.
    [[nodiscard]] bool Unchanged(u32 span, u64 since) const noexcept {
        if (span == 0 || wide_change.load(std::memory_order_relaxed) > since) {
            return false;
        }
        const u32 first = span & BucketMask;
        const u32 count = span >> BucketBits;
        for (u32 i = 0; i < count; ++i) {
            if (buckets[(first + i) & BucketMask].load(std::memory_order_relaxed) > since) {
                return false;
            }
        }
        return true;
    }

private:
    std::mutex write_mutex;
    std::atomic<u64> generation{0};
    std::atomic<u64> wide_change{0};
    std::array<std::atomic<u64>, BucketCount> buckets{};
};

} // namespace VideoCore
