// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <vector>

namespace Vulkan {
// The acquire semaphore rotates independently of the image and frame fence.
// Track the submission that consumes each binary signal on the present queue.
class AcquireRetirement {
    using Tick = std::uint64_t;
    std::vector<Tick> consumers;
public:
    void Reset(unsigned count) { consumers.assign(count, 0); }
    void Submitted(unsigned slot, Tick tick) { consumers[slot] = tick; }
    template<class Timeline>
    bool Retire(unsigned slot, Timeline& timeline) {
        if (consumers.empty()) return false;
        auto& tick = consumers[slot];
        if (!tick) return false;
        const bool pending = !timeline.IsFree(tick);
        if (pending) timeline.Wait(tick);
        tick = 0;
        return pending;
    }
};
} // namespace Vulkan
