// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/spider_flow.h"
#include "video_core/renderer_vulkan/vk_scene_submit.h"
#include "video_core/amdgpu/retirement_event.h"
#include "video_core/renderer_vulkan/vk_spider_demand_readbacks.h"
#include "bbport_android_cpu.h"
#include <cassert>
#include <thread>
#include <cstdio>

int main() {
    using namespace SpiderFlow;
    BbAndroidCpu::MainContention contention;
    auto window = [&](unsigned count, int cpu) {
        for (unsigned i=0; i<60; ++i)
            contention.Frame(i<count ? 7770000 : 80000, 8050000);
        return contention.Sample(cpu, 6);
    };
    assert(!window(60, 4) && !window(1, 6) && !window(60, 6));
    assert(!window(60, -1) && !window(60, 6) && window(60, 6));
    assert(window(0, 3));
    for (unsigned bits = 0; bits < 256; ++bits) {
        cpu_set_t original{}, next{};
        for (unsigned cpu=0; cpu<8; ++cpu) if (bits & (1u<<cpu)) CPU_SET(cpu,&original);
        for (auto render : {-1, 6, CPU_SETSIZE}) {
            bool changed = BbAndroidCpu::MainOutsideRender(original, render, 7, next);
            bool eligible = render == 6 && (bits & 192) && __builtin_popcount(bits & 63) >= 2;
            assert(changed == eligible);
            for (unsigned cpu=0; cpu<8; ++cpu)
                assert(bool(CPU_ISSET(cpu,&next)) == (bool(bits & (1u<<cpu)) && (!eligible || cpu<6)));
        }
    }
    static_assert(!SceneReads::CanWatch(true,false));
    static_assert(!SceneReads::CanWatch(false,true));
    static_assert(SceneReads::CanWatch(false,false));
    static_assert(ReadMode(nullptr) == 0 && ReadMode("12") == 0 && ReadMode("-1") == 0);
    static_assert(ReadMode("1") == 1 && ReadMode("2") == 2);
    for (unsigned mode : {0u,1u,2u}) {
        SceneReads gate{mode};
        for (unsigned f = 1; f < 600; ++f) assert(!gate.Flip(f, 2500, false));
        for (unsigned f = 600; f < 1790; ++f) assert(!gate.Flip(f, 32, false));
        for (unsigned f = 1790; f < 1813; ++f) assert(!gate.Flip(f, 2500, false));
        assert(!gate.Flip(1813, 2500, true));
        assert(!gate.Select(true, false) && !gate.Select(false, true));
        assert(gate.Flip(1814, 2500, false) == (mode != 0));
        assert(gate.Select(true,false) == (mode != 0));
        assert(gate.Select(false,true) == (mode == 2));
        assert(!gate.Select(false,false));
        for (unsigned f=0; f<240; ++f) {
            for (unsigned i=0; i<2; ++i) {
                assert(!gate.CanWatch(!i,i));
                assert(gate.Select(!i,i) == (mode>i));
            }
        }
    }
    // Independently test the generic tracker on non-polling surfaces.
    for (unsigned mode : {0u,1u,2u}) {
        Vulkan::SpiderDemandReadbacks watches;
        std::uint64_t armed = 0, released = 0;
        unsigned eager = 0, accessed = 0;
        for (unsigned frame = 1; frame <= 240; ++frame) {
            for (unsigned id : {1u, 2u}) {
                if (id > mode) { ++eager; continue; }
                const std::uint64_t addr = id == 1 ? 0x1185b0d000ull : 0x1185b6b400ull;
                if (!watches.Contains(id)) {
                    Vulkan::SpiderDemandReadbacks::Changes delta;
                    assert(watches.Track(id, addr, id == 1 ? 319488 : 65536, delta));
                    PageRuns(delta.watch_pages, 4096, [&](auto, auto size) { armed += size; });
                }
                if (frame % 4) continue;
                assert(watches.MayContain(addr, 8));
                auto hit = watches.Resolve(addr, 8);
                assert(hit.images.size() == 1 && hit.images.front() == id);
                PageRuns(hit.unwatch_pages, 4096, [&](auto, auto size) { released += size; });
                watches.UnwatchComplete(hit.unwatch_pages);
                assert(!watches.MayContain(addr, 8));
                ++accessed;
            }
        }
        assert(eager == (2-mode)*240 && accessed == mode*60);
        assert(armed == released && watches.PendingImages() == 0);
    }
    static_assert(FenceBytes(128,128,128,32768) == 32768);
    static_assert(FenceBytes(256,128,256,65536) == 65536);
    static_assert(!FenceBytes(128,128,256,65536));
    static_assert(!FenceBytes(128,128,128,32767));
    static_assert(!FenceBytes(256,128,256,65535));
    static_assert(!FenceBytes(256,64,256,65536));
    for (unsigned width : {128u, 256u}) {
        for (unsigned draws : {1142u, 1801u}) {
            unsigned bytes = 0, turns = 0;
            Vulkan::SceneSubmit scene;
            scene.SceneReadback();
            for (unsigned i = 0; i < 120; ++i) {
                for (unsigned draw=0; draw<draws; ++draw) scene.DrawRecorded();
                scene.SceneReadback();
                assert(scene.Learned() && scene.CanStageProducer());
                assert(scene.StageProducer([] {return true;}, [] {return true;}));
                bytes += 319488 + FenceBytes(width, 128, width, 65536);
                for (unsigned op=0; op<8; ++op)
                    for (unsigned flags=0; flags<64; ++flags) {
                        bool pass = CanTurn(op, flags&1, flags&2, flags&4, flags&8,
                                            flags&16, (flags&32) ? 4096 : 4097);
                        assert(pass == (op >= 1 && op <= 6 && flags == 55));
                        turns += pass;
                    }
            }
            assert(bytes == 120 * (width == 128 ? 352256 : 385024));
            assert(turns == 720);
            std::printf("width=%u draws=%u paired bytes/frame=%u\n",width,draws,bytes/120);
        }
    }
    BbRetire::Event event;
    for (unsigned i=0; i<256; ++i) {
        std::atomic<bool> ready{}, closing{}, pending{true};
        std::jthread t([&] {
            event.Publish();
            if (i%3 == 0) ready = true;
            else if (i%3 == 1) closing = true;
            else pending = false;
            event.Publish();
        });
        assert(event.Resume([&]{return pending.load();},[&]{return closing.load();},
                            [&]{return ready.load();}) == (i%3 == 0));
    }
}
