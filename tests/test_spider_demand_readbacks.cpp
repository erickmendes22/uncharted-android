#include "video_core/renderer_vulkan/vk_spider_demand_readbacks.h"
#include "core/emulator_settings.h"

#include <cassert>

int main() {
    // Spider-Man's app-level override suppresses general readbacks without changing the
    // independent linear-image setting; games without an override keep their selected mode.
    assert(BbReadbackPolicy::ResolveMode(GpuReadbacksMode::Relaxed, -1) ==
           GpuReadbacksMode::Relaxed);
    assert(BbReadbackPolicy::ResolveMode(GpuReadbacksMode::Precise,
                                         GpuReadbacksMode::Disabled) ==
           GpuReadbacksMode::Disabled);

    Vulkan::SpiderDemandReadbacks pending;
    Vulkan::SpiderDemandReadbacks::Changes changes;

    // Tracking schedules no copy. A read on an unrelated page resolves nothing.
    assert(pending.Track(1, 0x1003, 9000, changes));
    assert(changes.watch_pages.size() == 3);
    assert(pending.MayContain(0x1003, 8));
    assert(pending.MayContain(0x3008, 8));
    assert(!pending.MayContain(0x9000, 8));
    assert(pending.PendingImages() == 1);
    const auto untouched = pending.Resolve(0x9000, 8);
    assert(untouched.images.empty());
    assert(untouched.unwatch_pages.empty());
    assert(pending.Contains(1));

    // Bounded tracking rejects unusually large images without partially installing page watches.
    Vulkan::SpiderDemandReadbacks::Changes oversized;
    assert(!pending.Track(99, 0x100000, (Vulkan::SpiderDemandReadbacks::MaxPagesPerImage + 1) *
                                         Vulkan::SpiderDemandReadbacks::PageSize,
                          oversized));
    assert(oversized.watch_pages.empty());
    assert(!pending.Contains(99));

    // Overlapping images share one page watch. A real page access resolves both and removes
    // only pages that no remaining image watches.
    changes = {};
    assert(pending.Track(2, 0x3f00, 512, changes));
    assert(changes.watch_pages.size() == 1);
    assert(pending.Track(3, 0x8000, 4096, changes));
    assert(changes.watch_pages.size() == 2);
    const auto hit = pending.Resolve(0x3008, 8);
    assert((hit.images == std::vector<std::uint32_t>{1, 2}));
    assert(hit.unwatch_pages.size() == 4);
    pending.UnwatchComplete(hit.unwatch_pages);
    assert(pending.PendingImages() == 1);
    assert(pending.Contains(3));
    assert(pending.MayContain(0x8000, 8));
    const auto repeated = pending.Resolve(0x3008, 8);
    assert(repeated.images.empty());
    assert(repeated.unwatch_pages.empty());

    const auto final = pending.Remove(3);
    assert(final.unwatch_pages.size() == 1);
    pending.UnwatchComplete(final.unwatch_pages);
    assert(!pending.MayContain(0x8000, 8));
    assert(pending.PendingImages() == 0);
}
