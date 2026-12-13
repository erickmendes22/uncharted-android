// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_acquire.h"
#include <cassert>
struct Timeline {
    std::uint64_t completed{}, issued{}, waits{};
    bool IsFree(std::uint64_t t) const { return t <= completed; }
    void Wait(std::uint64_t t) {
        assert(t > completed && t <= issued);
        completed = t;
        ++waits;
    }
};
int main() {
    Vulkan::AcquireRetirement ring;
    Timeline q;
    for (unsigned n : {5, 2, 4, 3, 1}) {
        ring.Reset(n);
        for (unsigned i = 0; i < 20000; ++i) {
            const unsigned slot = i % n;
            if (i % 7 == 0) q.completed = q.issued;
            const auto prev = q.issued;
            const bool expected = i >= n && prev + 1 - n > q.completed;
            assert(ring.Retire(slot, q) == expected);
            assert(!ring.Retire(slot, q)); // timeout and retry
            ring.Submitted(slot, ++q.issued);
        }
        ring.Reset(0);
        assert(!ring.Retire(n-1, q));
        q.completed = q.issued;
    }
    assert(q.waits);
}
