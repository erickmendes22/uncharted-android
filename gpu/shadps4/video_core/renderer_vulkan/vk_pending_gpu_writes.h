// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Vulkan {

// Owned by the command processor. The recorder advances the positions passed
// to the overlap test. The page mask only rules out misses in the exact list.
class PendingGpuWrites {
public:
    static constexpr uint64_t Uncommitted = std::numeric_limits<uint64_t>::max();

    void Add(uint64_t address, uint64_t size, uint64_t position) {
        if (size == 0 || size > MaxAddress - address) {
            return;
        }
        const uint64_t end = address + size;
        // Adjacent writes merge in the exact list, so include the boundary bytes.
        const uint64_t first = address == 0 ? 0 : address - 1;
        if (pages.Any(first, end)) {
            for (std::size_t i = 0; i < writes.size(); ++i) {
                auto& write = writes[i];
                if (address <= write.end && write.begin <= end) {
                    write.begin = std::min(write.begin, address);
                    write.end = std::max(write.end, end);
                    if (position == Uncommitted && write.position != Uncommitted) {
                        uncommitted.push_back(i);
                    }
                    write.position = position;
                    AddCoverage(address, end);
                    return;
                }
            }
        }
        if (position == Uncommitted) {
            uncommitted.push_back(writes.size());
        }
        writes.push_back({address, end, position});
        AddCoverage(address, end);
    }

    void Commit(uint64_t position) noexcept {
        for (const auto i : uncommitted) {
            writes[i].position = position;
        }
        uncommitted.clear();
    }

    bool Overlaps(uint64_t address, uint64_t size, auto&& reached) {
        if (size == 0 || size > MaxAddress - address || writes.empty() ||
            address >= maximum || address + size <= minimum) {
            return false;
        }
        if ((++checks & 63) == 0 && uncommitted.empty()) {
            std::erase_if(writes, [&](const Write& write) { return reached(write.position); });
            minimum = MaxAddress;
            maximum = 0;
            pages = {};
            for (const auto& write : writes) {
                AddCoverage(write.begin, write.end);
            }
        }
        const uint64_t end = address + size;
        if (!pages.Any(address, end - 1)) {
            return false;
        }
        return std::ranges::any_of(writes, [&](const Write& write) {
            return address < write.end && write.begin < end &&
                   (write.position == Uncommitted || !reached(write.position));
        });
    }

private:
    static constexpr uint64_t MaxAddress = std::numeric_limits<uint64_t>::max();

    struct Write {
        uint64_t begin, end, position;
    };

    class PageMask {
        static constexpr unsigned Shift = 16;
        static constexpr unsigned NumWords = 16;
        static constexpr unsigned NumBits = 64 * NumWords;

    public:
        void Set(uint64_t first, uint64_t last) {
            if ((last >> Shift) - (first >> Shift) >= NumBits - 1) {
                words.fill(~uint64_t{0});
                return;
            }
            Visit(first, last, [this](unsigned index, uint64_t mask) {
                words[index] |= mask;
                return false;
            });
        }

        bool Any(uint64_t first, uint64_t last) const {
            return Visit(first, last, [this](unsigned index, uint64_t mask) {
                return (words[index] & mask) != 0;
            });
        }

    private:
        static bool Visit(uint64_t first, uint64_t last, auto&& func) {
            uint64_t page = first >> Shift;
            const uint64_t end = std::min(last >> Shift, page + NumBits - 1);
            while (page <= end) {
                const unsigned low = page % 64;
                const unsigned high = static_cast<unsigned>(std::min(end - page + low, uint64_t{63}));
                const uint64_t mask = (~uint64_t{0} << low) & (~uint64_t{0} >> (63 - high));
                if (func(static_cast<unsigned>((page / 64) % NumWords), mask)) {
                    return true;
                }
                page += 64 - low;
            }
            return false;
        }

        std::array<uint64_t, NumWords> words{};
    };

    void AddCoverage(uint64_t address, uint64_t end) {
        minimum = std::min(minimum, address);
        maximum = std::max(maximum, end);
        pages.Set(address, end - 1);
    }

    std::vector<Write> writes;
    std::vector<std::size_t> uncommitted;
    PageMask pages;
    uint64_t minimum = MaxAddress;
    uint64_t maximum = 0;
    unsigned checks = 0;
};

} // namespace Vulkan
