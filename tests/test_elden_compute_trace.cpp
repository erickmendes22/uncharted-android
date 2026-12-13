// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cassert>
#include <limits>
using namespace Vulkan;
using namespace Vulkan::Trail;
int main() {
    BindSnapshot split{};
    split.Add(1024, 512, 128, 128, 99, 64);
    split.Add(1024, 512, 0, 128, 99, 128);
    split.Add(1024, 512, 32, 64, 100, 128);
    assert(BindSnapshot::Shared(1120, 128, 1024, 128) == 32);
    assert(BindSnapshot::Shared(1120, 128, 1152, 128) == 96);
    assert(!BindSnapshot::Shared(0, 64, 64, 128));
    assert(BindSnapshot::Shared(~0ull - 4, 5, ~0ull, 1) == 1);
    split.ReportBacking();
    ComputeTrace::Sample upload{}, dispatch{};
    ComputeTrace::Range read{4096, 64, 32, 64, 96, 5, 0, 16, false};
    assert(!read.Invalid() && !read.Conflict(read));
    auto write = read;
    write.write = true;
    assert(read.Conflict(write) && write.Conflict(read));
    write.offset = 96;
    assert(!read.Conflict(write) && write.Invalid());
    write.offset = std::numeric_limits<Wide>::max();
    assert(!read.Conflict(write) && write.Invalid());
    write.offset = 95;
    write.capacity = 160;
    assert(read.Conflict(write));
    write.resource = 6;
    assert(!read.Conflict(write));
    write.resource = 5;
    upload.Add(write);
    dispatch.Add(read);
    assert(dispatch.Conflicts(upload));
    for (unsigned i = 0; i < 50; ++i) upload.Add(write);
    assert(upload.Size() == 16 && upload.count == 51);
    upload.count = 1;
    std::array<Id, Slots> gpu{};
    mapped = gpu.data();
    for (unsigned i = 0; i < History + 100; ++i) {
        Note({"copy",0,0,0,1,1,0,0}, &upload);
        const auto seq = journal.Seal(true, 1);
        gpu[seq % Slots] = seq;
    }
    latest.tick = 2;
    latest.Add(4096, 4096, 0, 1);
    upload.ranges[0].guest = 4097;
    Note({"copy",0,0,0,2,1,0,0}, &upload);
    const auto seq = journal.Seal(true, 1);
    gpu[seq % Slots] = seq;
    Note({"dispatch",10,0,0,2,1,1,1}, &dispatch);
    journal.Seal(true, 1);
    ++dispatch.epoch;
    dispatch.ranges[0].requested = 128;
    dispatch.ranges[0].capacity = 95;
    Note({"dispatch",11,0,0,2,1,1,1}, &dispatch);
    journal.Seal(true, 1);
    Note({"dispatch",12,0,0,3,1,1,1}, &dispatch);
    journal.Seal(true, 1);
    accepted = 2;
    Report(1);
}
