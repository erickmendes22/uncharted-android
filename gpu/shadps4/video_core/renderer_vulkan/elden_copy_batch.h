// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bbport_copy.h"
#include <array>
#include <cstddef>
#include <utility>
#include <memory>

namespace Vulkan {
// Owned by the scheduler front end, which migrates from DrawRec to the
// command processor at drains. A thread-local tail could miss the fence.
class EldenCopyBatch {
public:
    // Keep short stream slices together. Move the filled block to the
    // worker without cloning the array into a std::function.
    void PushSmall(const BbCopy::Item& item) {
        if (!small) small = std::make_shared<Block>();
        small->items[small->count++] = item;
        small->bytes += item.size;
        if (small->count == small->items.size() || small->bytes >= 192 * 1024)
            FlushSmall();
    }
    void Push(const BbCopy::Item& item) {
        items[count++] = item;
        bytes += item.size;
        if (count == items.size() || bytes >= 256 * 1024) Flush();
    }
    void Flush() {
        FlushSmall();
        if (!count) return;
        const auto n = std::exchange(count, 0u);
        bytes = 0;
        BbCopy::Async([work = items, n] {
            for (unsigned i = 0; i < n; ++i) work[i].run(work[i]);
        });
    }
private:
    struct Block {
        std::array<BbCopy::Item, 48> items;
        unsigned count{};
        std::size_t bytes{};
    };
    std::shared_ptr<Block> small;
    void FlushSmall() {
        if (!small) return;
        BbCopy::Async([work = std::move(small)] {
            for (unsigned i = 0; i < work->count; ++i)
                work->items[i].run(work->items[i]);
        });
    }
    std::array<BbCopy::Item, 12> items{};
    unsigned count{};
    std::size_t bytes{};
};
}
