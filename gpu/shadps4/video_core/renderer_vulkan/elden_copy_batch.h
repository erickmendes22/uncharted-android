// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bbport_copy.h"
#include <array>
#include <cstddef>
#include <utility>

namespace Vulkan {
// Owned by the scheduler front end, which migrates from DrawRec to the
// command processor at drains. A thread-local tail could miss the fence.
class EldenCopyBatch {
public:
    void Push(const BbCopy::Item& item) {
        items[count++] = item;
        bytes += item.size;
        if (count == items.size() || bytes >= 256 * 1024) Flush();
    }
    void Flush() {
        if (!count) return;
        const auto n = std::exchange(count, 0u);
        bytes = 0;
        BbCopy::Async([work = items, n] {
            for (unsigned i = 0; i < n; ++i) work[i].run(work[i]);
        });
    }
private:
    std::array<BbCopy::Item, 12> items{};
    unsigned count{};
    std::size_t bytes{};
};
}
