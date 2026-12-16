// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "video_core/renderer_vulkan/vk_barrier_tracker.h"
#include <array>
#include <algorithm>
namespace Vulkan {
// Append-only until the very same memory dependency that clears the write tree.
// Keep vertex reads separate so input hazard diagnostics retain their meaning.
template<unsigned Limit=256>
class ExactReads {
    std::array<AddressRange,Limit> spans;
    BarrierTracker overflow;
    u32 used{};
public:
    void Add(const AddressRange& r) {
        if (used) {
            auto& p=spans[used-1];
            if (p.resource==r.resource && (p.range_start<=r.range_end || p.range_start-r.range_end==1) &&
                (r.range_start<=p.range_end || r.range_start-p.range_end==1)) {
                p.range_start=std::min(p.range_start,r.range_start);
                p.range_end=std::max(p.range_end,r.range_end);
                return;
            }
        }
        if (used<Limit) spans[used++]=r;
        else overflow.InsertRange(r,Access::Read);
    }
    bool Overlaps(const AddressRange& r) const {
        for (u32 i=used;i;i--) if(spans[i-1].Overlaps(r)) return true;
        return !overflow.Empty() && overflow.FindRange(r,Access::Read);
    }
    void Clear() {
        used=0;
        if(!overflow.Empty()) overflow.Clear();
    }
};
}
