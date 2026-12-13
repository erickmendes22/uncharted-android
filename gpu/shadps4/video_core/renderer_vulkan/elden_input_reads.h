// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "video_core/renderer_vulkan/vk_barrier_tracker.h"

namespace Vulkan {
// Index and vertex fetches are not shader descriptors. Keep exact byte ranges
// separate from the 4 KiB shader-read cache so adjacent uploads stay independent.
class EldenInputReads {
public:
    void Add(u64 resource, u64 offset, u64 bytes) {
        if (bytes) reads.InsertRange({resource, offset, offset + bytes - 1}, Access::Read);
    }
    bool Overlaps(const AddressRange& write) const {
        return !reads.Empty() && reads.FindRange(write, Access::Read);
    }
    void Clear() {
        if (!reads.Empty()) reads.Clear();
    }
private:
    BarrierTracker reads;
};
} // namespace Vulkan
