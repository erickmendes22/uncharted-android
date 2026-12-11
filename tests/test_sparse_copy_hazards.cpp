// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cassert>
#include <cstdio>
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/vk_barrier_tracker.h"

int main() {
    using namespace Vulkan;
    struct Copy { u64 srcOffset, dstOffset, size; };
    std::array<Copy, 12> copies{};
    for (u64 i = 0; i < copies.size(); ++i) copies[i] = {i * 4096, i * 65536, 4096};
    const std::span<const Copy> regions(copies);
    const auto plan = EldenWork::PlanCopies(regions);
    assert(plan.destination.exact && !plan.source.exact);
    BarrierTracker baseline, candidate;
    baseline.InsertRange({1, plan.destination.begin, plan.destination.end - 1}, Access::Write);
    EldenWork::VisitCopySide<true>(regions, plan.destination, [&](u64 offset, u64 size) {
        candidate.InsertRange({1, offset, offset + size - 1}, Access::Write);
    });
    u32 removed = 0;
    for (u64 offset = 0; offset < plan.destination.end; offset += 64) {
        const AddressRange query{1, offset, offset + 63};
        const bool expected = std::any_of(copies.begin(), copies.end(), [&](const auto& c) {
            return query.Overlaps({1, c.dstOffset, c.dstOffset + c.size - 1});
        });
        assert(candidate.FindRange(query, Access::Write) == expected);
        assert(baseline.FindRange(query, Access::Write));
        removed += !expected;
    }
    assert(removed > 0);
    candidate.Clear();
    assert(candidate.Empty());
    candidate.InsertRange({2,0,4095},Access::Read);
    for(unsigned i=0;i<16;++i) {
        assert(!EldenWork::FlushBufferHistory(true,false,true,false,i));
        // Image transition does not erase read history.
        assert(candidate.FindRange({2,64,127},Access::Read));
        assert(!candidate.FindRange({2,64,127},Access::Write));
    }
    assert(EldenWork::FlushBufferHistory(true,true,true,false,0));
    candidate.Clear();
    assert(candidate.Empty());
    std::printf("PASS: production tracker preserved all real overlaps; %u false overlaps removed in sparse test\n", removed);
}
