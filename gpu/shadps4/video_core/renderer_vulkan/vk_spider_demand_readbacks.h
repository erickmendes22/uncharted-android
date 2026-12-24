// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <span>
#include <unordered_map>
#include <vector>

namespace Vulkan {

// Tracks which GPU-written surfaces eligible for linear image readback share protected guest
// pages. Page protection is page-granular, so an access to one page resolves every pending image
// sharing that page.
class SpiderDemandReadbacks {
public:
    struct Changes {
        std::vector<std::uint32_t> images;
        std::vector<std::uint64_t> watch_pages;
        std::vector<std::uint64_t> unwatch_pages;
    };

    static constexpr std::uint64_t PageSize = 4096;
    static constexpr std::uint64_t MaxPagesPerImage = 1024;
    static constexpr std::size_t MaxPendingPages = 8192;
    static constexpr std::size_t FilterEntries = 1 << 18;
    static_assert(std::atomic<std::uint16_t>::is_always_lock_free);
    static_assert(MaxPendingPages * 3 < std::numeric_limits<std::uint16_t>::max());

    bool Track(std::uint32_t image, std::uint64_t address, std::uint64_t size,
               Changes& changes) {
        if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - (size - 1) ||
            image_pages.contains(image)) {
            return false;
        }
        const auto first = address & ~(PageSize - 1);
        const auto last = (address + size - 1) & ~(PageSize - 1);
        const auto page_count = (last - first) / PageSize + 1;
        if (page_count > MaxPagesPerImage ||
            page_images.size() + NewPages(first, last) > MaxPendingPages) {
            return false;
        }
        auto& pages = image_pages[image];
        for (auto page = first;; page += PageSize) {
            auto& images = page_images[page];
            if (images.empty()) {
                changes.watch_pages.push_back(page);
                AddToFilter(page);
            }
            images.push_back(image);
            pages.push_back(page);
            if (page == last) {
                break;
            }
        }
        return true;
    }

    // Lock-free signal-handler precheck. False positives are harmless: Resolve() checks the
    // exact page map on the command thread. The count limit above prevents counter overflow.
    // Counters are removed only after pages are unprotected, so the filter cannot lose a live
    // page and does not accumulate stale entries.
    [[nodiscard]] bool MayContain(std::uint64_t address, std::uint64_t size) const noexcept {
        if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - (size - 1)) {
            return false;
        }
        const auto first = address & ~(PageSize - 1);
        const auto last = (address + size - 1) & ~(PageSize - 1);
        for (auto page = first;; page += PageSize) {
            const auto [a, b, c] = FilterIndexes(page);
            if (page_filter[a].load(std::memory_order_acquire) != 0 &&
                page_filter[b].load(std::memory_order_acquire) != 0 &&
                page_filter[c].load(std::memory_order_acquire) != 0) {
                return true;
            }
            if (page == last) {
                break;
            }
        }
        return false;
    }

    // Call after PageManager has removed these read watchers and relaxed their host protections.
    void UnwatchComplete(std::span<const std::uint64_t> pages) noexcept {
        for (const auto page : pages) {
            for (const auto index : FilterIndexes(page)) {
                const auto previous = page_filter[index].fetch_sub(1, std::memory_order_acq_rel);
                assert(previous > 0);
            }
        }
    }

    Changes Resolve(std::uint64_t address, std::uint64_t size) {
        Changes changes;
        if (size == 0 || address > std::numeric_limits<std::uint64_t>::max() - (size - 1)) {
            return changes;
        }
        const auto first = address & ~(PageSize - 1);
        const auto last = (address + size - 1) & ~(PageSize - 1);
        for (auto page = first;; page += PageSize) {
            if (const auto it = page_images.find(page); it != page_images.end()) {
                changes.images.insert(changes.images.end(), it->second.begin(), it->second.end());
            }
            if (page == last) {
                break;
            }
        }
        std::ranges::sort(changes.images);
        changes.images.erase(std::unique(changes.images.begin(), changes.images.end()),
                             changes.images.end());
        for (const auto image : changes.images) {
            Remove(image, changes);
        }
        return changes;
    }

    Changes Remove(std::uint32_t image) {
        Changes changes;
        Remove(image, changes);
        return changes;
    }

    [[nodiscard]] bool Contains(std::uint32_t image) const {
        return image_pages.contains(image);
    }

    [[nodiscard]] std::size_t PendingImages() const noexcept {
        return image_pages.size();
    }

    [[nodiscard]] std::size_t PendingPages() const noexcept {
        return page_images.size();
    }

private:
    static std::array<std::size_t, 3> FilterIndexes(std::uint64_t address) noexcept {
        // SplitMix64 variants select three entries in the signal-safe counting filter.
        const std::uint64_t page = address / PageSize;
        const auto mix = [](std::uint64_t value) {
            value += 0x9E3779B97F4A7C15ull;
            value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
            value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
            return value ^ (value >> 31);
        };
        return {mix(page) & (FilterEntries - 1),
                mix(page + 0x243F6A8885A308D3ull) & (FilterEntries - 1),
                mix(page + 0x13198A2E03707344ull) & (FilterEntries - 1)};
    }

    void AddToFilter(std::uint64_t page) noexcept {
        for (const auto bit : FilterIndexes(page)) {
            page_filter[bit].fetch_add(1, std::memory_order_release);
        }
    }

    std::size_t NewPages(std::uint64_t first, std::uint64_t last) const {
        std::size_t count = 0;
        for (auto page = first;; page += PageSize) {
            count += !page_images.contains(page);
            if (page == last) {
                break;
            }
        }
        return count;
    }

    void Remove(std::uint32_t image, Changes& changes) {
        const auto image_it = image_pages.find(image);
        if (image_it == image_pages.end()) {
            return;
        }
        for (const auto page : image_it->second) {
            const auto page_it = page_images.find(page);
            if (page_it == page_images.end()) {
                continue;
            }
            auto& images = page_it->second;
            std::erase(images, image);
            if (images.empty()) {
                changes.unwatch_pages.push_back(page);
                page_images.erase(page_it);
            }
        }
        image_pages.erase(image_it);
    }

    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> page_images;
    std::unordered_map<std::uint32_t, std::vector<std::uint64_t>> image_pages;
    std::array<std::atomic<std::uint16_t>, FilterEntries> page_filter{};
};

} // namespace Vulkan
