// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <random>
#include "video_core/renderer_vulkan/vk_buffer_read_pages.h"

int main() {
    using namespace Vulkan;
    BufferReadPages pages;
    BarrierTracker control, tracker;
    DeferredBufferReads pending;
    std::mt19937_64 gen{3495};
    unsigned queries = 0, stored = 0, overflow = 0;
    for (unsigned frame = 0; frame < 400; ++frame) {
        control.Clear();
        tracker.Clear();
        pages.Clear();
        pending.Clear();
        const auto probe = [&](AddressRange r) {
            bool actual = pages.Overlaps(r);
            if (!actual) {
                pending.Materialize(tracker);
                actual = tracker.FindRange(r, Access::Read);
            }
            assert(actual == control.FindRange(r, Access::Read));
            ++queries;
        };
        probe({0, 0, ~u64{0}});
        for (unsigned i = 0; i < 800; ++i) {
            const u64 id = gen() % 16;
            const u64 lo = (gen() % 32768) << 12;
            const u64 hi = lo + (gen() % 193 + 1) * 4096 - 1;
            const AddressRange r{id, lo, hi};
            control.InsertRange(r, Access::Read);
            if (!pages.Insert(r)) {
                if (pending.Append(r)) {
                    ++stored;
                } else {
                    pending.Materialize(tracker);
                    tracker.InsertRange(r, Access::Read);
                    ++overflow;
                }
            }
            if (i == 799 || (frame % 2 && i % 8 == 0)) {
                for (auto pos : {lo, hi, hi + 1}) probe({id, pos, pos});
                probe({id + 16, lo, hi});
                probe({id, 0, ~u64{0}});
            }
        }
    }
    assert(stored && overflow);
    std::printf("%u queries match, %u deferred, %u eager or overflow\n", queries, stored, overflow);
}
