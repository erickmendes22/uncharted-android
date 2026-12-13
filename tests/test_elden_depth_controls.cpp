// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone synthetic test for successful controls, partial visibility and ring wraps.
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cassert>
#include <cstdlib>
using namespace Vulkan::Trail;
int main(int argc, char** argv) {
    const Id anchor = argc > 1 ? std::atoi(argv[1]) : History + 200;
    const Id mark = argc > 2 ? std::atoi(argv[2]) : Slots + 100;
    const Id tick = argc > 3 ? std::atoi(argv[3]) : 100;
    assert(anchor > 32 && mark > 32 && tick > 10);
    std::array<Id, Slots> gpu{};
    mapped = gpu.data();
    journal.sealed = journal.count = anchor - 22;
    journal.marks = mark - 21;
    const auto seal = [&](bool visible) {
        const auto m = journal.Seal(true, 1);
        gpu[m % Slots] = visible ? m : m - Slots;
    };
    auto add = [&](Wide t, bool draw, bool end, Wide hash, Id next_size) {
        Note({"copy",0,0,0,t,2,8192,0});
        seal(t <= tick);
        DepthCase detail{};
        detail.mesh.Add({2048,32,0,32,32,0,0,8,false});
        detail.descriptors.Add({8192,64,8,64,128,0,1,4,false});
        Note({"draw",hash,0,0,t,4,1,0,0,0,0,0,1024u << 16 | 512u,2}, nullptr, &detail);
        seal(draw);
        Note({"copy",0,0,0,t,1,next_size,0});
        seal(draw);
        Note({"submit-end",0,0,0,t,0,0,0});
        seal(end);
    };
    add(tick-5,true,true,7,4096);
    add(tick-4,false,true,7,4096);
    add(tick-3,true,false,7,4096);
    add(tick-2,true,true,7,1024);
    add(tick-1,true,true,8,512);
    accepted = tick-1;
    PeriodicDepth(tick-1);
    PeriodicDepth(tick-1);
    add(tick,false,false,7,4096);
    add(tick+1,false,false,7,4096);
    accepted = tick;
    assert(journal.Observe(mapped) == mark);
    const auto span = journal.Window(mark);
    assert(span.first == anchor && span.last == anchor);
    Report(tick);
    controls.Report(journal, nullptr, tick, tick, span, true);
}
