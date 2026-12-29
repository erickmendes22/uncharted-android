// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/spider_flow.h"
#include "video_core/renderer_vulkan/vk_scene_submit.h"
#include "video_core/amdgpu/retirement_event.h"
#include <cassert>
#include <thread>
#include <cstdio>

int main() {
    using namespace SpiderFlow;
    assert(Parse(nullptr) == Mode::Full && Parse("12") == Mode::Full);
    assert(Parse("1") == Mode::SkipResult && Parse("2") == Mode::SkipBoth);
    for (unsigned mode = 0; mode < 3; ++mode) {
        Gate gate{Mode(mode)};
        for (unsigned frame = 1; frame < 600; ++frame) assert(!gate.Flip(frame, 2200, false));
        for (unsigned frame = 600; frame < 2100; ++frame)
            assert(!gate.Flip(frame, frame % 24 ? 1200 : 32, false));
        assert(!gate.Flip(2100, 176, false));
        for (unsigned i = 0; i < 23; ++i) assert(!gate.Flip(2101+i, 512, false));
        assert(!gate.Flip(2124, 512, true));
        assert(!gate.Skip(true, false) && !gate.Skip(false, true));
        assert(gate.Flip(2125, 512, false) == (mode != 0));
        assert(!gate.Skip(false, false));
        assert(gate.Skip(true, false) == (mode != 0));
        assert(gate.Skip(false, true) == (mode == 2));
        assert(!gate.Flip(2126, 800, false));
        for (unsigned draws : {1142u, 1801u}) {
            unsigned bytes = 0, turns = 0;
            Vulkan::SceneSubmit scene;
            scene.SceneReadback();
            for (unsigned i = 0; i < 120; ++i) {
                assert(!gate.Flip(2127+i, draws, false));
                for (unsigned draw=0; draw<draws; ++draw) scene.DrawRecorded();
                scene.SceneReadback();
                assert(scene.Learned() && scene.CanStageProducer());
                assert(scene.StageProducer([] {return true;}, [&] {return !gate.Skip(false,true);})
                       == (mode != 2));
                bytes += gate.Skip(true, false) ? 0 : 319488;
                bytes += gate.Skip(false, true) ? 0 : 65536;
                for (unsigned op=0; op<8; ++op)
                    for (unsigned flags=0; flags<64; ++flags) {
                        bool pass = CanTurn(op, flags&1, flags&2, flags&4, flags&8,
                                            flags&16, (flags&32) ? 4096 : 4097);
                        assert(pass == (op >= 1 && op <= 6 && flags == 55));
                        turns += pass;
                    }
            }
            assert(bytes == 120 * (mode == 0 ? 385024 : mode == 1 ? 65536 : 0));
            assert(turns == 720);
            std::printf("mode=%u draws=%u paired bytes/frame=%u\n",mode,draws,bytes/120);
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
