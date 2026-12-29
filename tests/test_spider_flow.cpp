// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/spider_flow.h"
#include "video_core/renderer_vulkan/vk_scene_submit.h"
#include "video_core/amdgpu/retirement_event.h"
#include <cassert>
#include <thread>
#include <cstdio>

int main() {
    using namespace SpiderFlow;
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
