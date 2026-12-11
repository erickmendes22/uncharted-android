// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/buffer_cache/elden_scene_stream.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    VideoCore::SceneStreamCache c;
    constexpr std::size_t Size=32*1024;
    std::vector<std::uint8_t> bytes(Size, 7), gpu(Size, 0);
    const auto a=0x107cc00000ull;
    assert(!c.Observe(a,Size)); assert(c.Observe(a,Size));
    assert(!c.Find(a,bytes,5,0));
    c.Remember(a,bytes,gpu.data(),4096,5,0);
    assert(gpu==bytes);
    assert(c.Find(a,bytes,5,0)==4096);
    bytes.back()=8; assert(!c.Find(a,bytes,5,0)); bytes.back()=7;
    assert(!c.Find(a,bytes,6,0)); assert(!c.Find(a,bytes,5,1));
    assert(!c.Find(a+1,bytes,5,0));
    c.NewFrame(); assert(!c.Find(a,bytes,5,0)); assert(c.Observe(a,Size));
    // Recurrent six-range 32-KiB binding load; this is a work-count scenario, not measured game time.
    std::size_t baseline=0,candidate=0,hits=0,baseline_fallback=0;
    for(unsigned i=0;i<128;++i) {
        if(EldenPerf::FitsSceneStream(baseline,Size)) baseline+=Size;
        else ++baseline_fallback;
        const auto addr=a+(i%6)*Size;
        if(c.Find(addr,bytes,8,2)) {++hits; continue;}
        assert(c.CanRemember(Size));
        assert(EldenPerf::FitsSceneStream(candidate,Size));
        c.Remember(addr,bytes,gpu.data(),candidate,8,2);
        candidate+=Size;
    }
    assert(candidate<=baseline && hits>0);
    std::printf("PASS: exact stream reuse, %zu bytes baseline vs %zu new bytes, %zu hits; baseline fallback %zu\n",baseline,candidate,hits,baseline_fallback);
}
