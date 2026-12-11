// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace bbaot {

struct FunctionRange {
    std::uint32_t start, end, first, count;
};

// bbr_funcs is sorted by guest address. Search the starts in the queried page
// plus the preceding function, which can span that page.
class FunctionLookup {
public:
    void Build(std::span<const FunctionRange> ranges, std::uint64_t image_size) {
        functions = ranges;
        const auto pages = (image_size + PageBytes - 1) / PageBytes;
        first_in_page.resize(pages + 1);
        std::uint32_t first = 0;
        for (std::uint64_t page = 0; page <= pages; ++page) {
            const auto address = page * PageBytes;
            while (first < functions.size() && functions[first].start < address) {
                ++first;
            }
            first_in_page[page] = first;
        }
        limit = image_size;
    }

    [[nodiscard]] const FunctionRange* Find(std::uint64_t address) const {
        if (address >= limit || functions.empty()) {
            return nullptr;
        }
        const auto page = address / PageBytes;
        const auto first = first_in_page[page];
        auto begin = functions.begin() + (first ? first - 1 : 0);
        const auto end = functions.begin() + first_in_page[page + 1];
        const auto next = std::upper_bound(begin, end, address,
            [](std::uint64_t value, const FunctionRange& range) { return value < range.start; });
        if (next == begin || address >= (next - 1)->end) {
            return nullptr;
        }
        return &*(next - 1);
    }

private:
    static constexpr std::uint64_t PageBytes = 4096;
    std::span<const FunctionRange> functions;
    std::vector<std::uint32_t> first_in_page;
    std::uint64_t limit = 0;
};

} // namespace bbaot
