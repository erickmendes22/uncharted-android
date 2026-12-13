// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone test. Arguments optionally move the marker across both ring wraps.
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cassert>
#include <cstdlib>
using namespace Vulkan;
using namespace Vulkan::Trail;

int main(int argc, char** argv) {
    unsigned tick = 42, anchor = History + 200, seq = Slots + 22, width = 3, tail = 1;
    if (argc == 6) {
        tick = std::atoi(argv[1]);
        anchor = std::atoi(argv[2]);
        seq = std::atoi(argv[3]);
        width = std::atoi(argv[4]);
        tail = std::atoi(argv[5]);
    }
    assert(tick > 10 && anchor > 10 && seq > 10 && width && width < 1000 && tail <= 1);
    std::array<Id, Slots> gpu{};
    mapped = gpu.data();
    journal.count = journal.sealed = anchor - 10;
    journal.marks = seq - 9;
    auto seal = [&](bool visible) {
        const auto m = journal.Seal(true, 1);
        assert(m);
        gpu[m % Slots] = visible ? m : m - Slots;
    };
    for (unsigned i = 8; i; --i) {
        Note({"submit-end",0,0,0,tick-i,0,0,0});
        seal(i != 2);
    }
    latest.tick = tick;
    latest.Add(4096, 128, 0, 128);
    ComputeTrace::Sample transfer{}, shadow{};
    transfer.Add({4096,64,0,64,64,1,0,0,true});
    shadow.Add({4096,128,0,96,96,2,0,0,false});
    shadow.Add({8192,64,64,64,96,3,32,2,false});
    Note({"copy",0,0,0,tick,0,0,0}, &transfer);
    seal(true);
    for (unsigned i = 0; i < width; ++i)
        Note({"atlas-direct",1,2,0,tick,3,1,0,16384,4096}, &shadow);
    seal(false);
    Note({"dispatch",3,0,0,tick,1,1,1}, &transfer);
    seal(false);
    Note({"submit-end",0,0,0,tick,0,0,0});
    seal(false);
    if (tail) {
        Note({"submit-end",0,0,0,tick+1,0,0,0});
        seal(false);
    }
    Note({"dispatch",99,0,0,tick+tail+1,1,1,1}, &transfer);
    seal(false);
    accepted = tick + tail;
    const auto window = journal.Window(journal.Observe(mapped));
    assert(window.first == anchor && window.last == anchor + width - 1);
    assert(!journal.InFlight(window, tick, accepted.load()));
    Report(tick);
    Coverage inputs_test{};
    inputs_test.Scan(shadow_inputs, journal, latest, tick, 1, "unit");
    assert(inputs_test.sampled == width && inputs_test.hits == width);
    assert(inputs_test.invalid == width && inputs_test.shortened == width);
    Coverage wrong_tick{};
    wrong_tick.Scan(compute, journal, latest, tick + 1, 1, "other");
    assert(!wrong_tick.hits && wrong_tick.sampled == (tail ? 0u : 1u));
}
