#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cassert>
using namespace Vulkan::Trail;

int main() {
    AtlasCounts atlas{};
    assert(!atlas.last);
    atlas.Add(10, 20, 20, 21);
    atlas.Add(11, 21, 20, 21);
    atlas.Add(12, 22, 20, 21);
    assert(atlas.confirmed == 1 && atlas.pending == 1 && atlas.recorded == 1);
    assert(atlas.last == 12);
    AtlasCounts before_submit{};
    before_submit.Add(31, 101, 100, 100);
    assert(!before_submit.confirmed && !before_submit.pending && before_submit.recorded == 1);
    BindSnapshot bounds{};
    bounds.Add(0x10000, 0x10000, 0x8000, 0x8000);
    assert(!bounds.invalid && bounds.Intersects(0x1ffff, 1));
    assert(!bounds.Intersects(0x20000, 1) && !bounds.Intersects(0x17000, 4096));
    assert(!bounds.Intersects(0x18000, 0));
    bounds.Add(0x10000, 0x10000, 0x8001, 0x8000);
    bounds.Add(0x10000, 0x10000, ~Wide{}, 2);
    assert(bounds.invalid == 2);
    for (Id i = 0; i < 100; ++i) bounds.Add(0, 4096, 0, 4096);
    assert(bounds.count == 103 && !bounds.Intersects(0x30000, 4));
    latest.tick = 20;
    latest.Add(0x10000, 0x10000, 0x8000, 0x8000);
    std::array<Id, Slots> markers{};
    mapped = markers.data();
    Note({"atlas-direct", 1, 2, 0, 20, 3, 1, 0, 0x40000, 32768, 0x19000, 1024});
    const Id mark = journal.Seal(true, 1);
    markers[mark % Slots] = mark;
    Note({"atlas-indexed", 1, 2, 0, 21, 3, 1, 0, 0x40000, 32768});
    Note({"atlas-indirect", 1, 2, 0, 22, 3, 1, 0, 0x40000, 32768});
    Note({"draw", 1, 2, 0, 22, 3, 1, 0});
    accepted.store(21);
    const auto pending = journal.Pending(20, 21);
    assert(pending.first == 2 && pending.last == 2 && pending.bounded);
    assert(journal.InFlight(pending, 20, 21));
    assert(!journal.InFlight(pending, 21, 21));
    assert(!journal.InFlight(pending, 19, 20));
    assert(!journal.Pending(21, 21).first);
    Report(20);

    // A marker may be valid yet refer to a tick that has already retired.
    const auto delayed = journal.Seal(true, 1);
    Note({"draw", 0, 0, 0, 22, 3, 1, 0});
    journal.Seal(true, 1);
    Note({"submit-end", 0, 0, 0, 23, 0, 0, 0});
    Note({"draw", 0, 0, 0, 24, 3, 1, 0});
    const auto stale = journal.Window(delayed);
    assert(stale.bounded && !journal.InFlight(stale, 22, 23));
    const auto live = journal.Pending(22, 23);
    assert(live.first == 6 && live.last == 6 && live.bounded);
    assert(!journal.Pending(23, 23).first);
    for (Id i = 0; i < History; ++i)
        journal.Add({"draw", 0, 0, 0, 25, 3, 1, 0});
    assert(!journal.Pending(22, 23).first);
    assert(!journal.Pending(24, 25).bounded);
    assert(!journal.Window(delayed).bounded);
}
