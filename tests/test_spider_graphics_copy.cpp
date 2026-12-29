// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include "video_core/renderer_vulkan/vk_scene_submit.h"
#include "video_core/renderer_vulkan/vk_readback_overlap.h"

int main() {
    using namespace std::chrono_literals;
    using Vulkan::ReadbackOverlap;
    using Vulkan::SceneSubmit;
    const auto start = SceneSubmit::Clock::time_point{};
    for (unsigned draws : {1000u, 2600u}) {
        SceneSubmit s;
        s.SceneReadback();
        for (unsigned i = 0; i < draws; ++i) s.DrawRecorded();
        s.SceneReadback();
        s.Submitted(start);
        const unsigned minimum = draws == 1000 ? 224 : 128;
        const auto earliest = start + (draws == 1000 ? 1200us : 900us);
        auto yes = [] { return true; };
        auto no = [] { return false; };
        auto unexpected = [] { assert(false); return false; };
        for (unsigned i = 1; i < minimum; ++i) s.DrawRecorded();
        assert(!s.TryPrefixCopy(earliest, unexpected, unexpected));
        s.DrawRecorded();
        assert(!s.TryPrefixCopy(earliest - 1us, unexpected, unexpected));
        assert(!s.TryPrefixCopy(earliest, no, unexpected));
        assert(!s.TryPrefixCopy(earliest, yes, no));
        auto fallback = s;
        assert(fallback.CanTry(earliest));
        assert(s.TryPrefixCopy(earliest, yes, yes));
        assert(!s.TryPrefixCopy(earliest, unexpected, unexpected));
    }
    SceneSubmit heavy;
    heavy.SceneReadback();
    for (int i = 0; i < 2700; ++i) heavy.DrawRecorded();
    heavy.SceneReadback();
    for (int i = 0; i < 6; ++i) {
        assert(!heavy.ReserveLastPrefix());
        for (int j = 0; j < 130; ++j) heavy.DrawRecorded();
        assert(heavy.CanTry(start + 2ms));
        heavy.Split();
    }
    assert(heavy.ReserveLastPrefix());
    for (int i = 780; i < 1350; ++i) heavy.DrawRecorded();
    assert(!heavy.ReserveLastPrefix());
    auto yes = [] { return true; };
    auto no = [] { return false; };
    auto unexpected = [] { assert(false); return false; };
    SceneSubmit cold;
    assert(!cold.StageProducer(unexpected, unexpected));
    heavy.Split();
    assert(!heavy.NeedsTimeCheck());
    assert(!heavy.StageProducer(no, unexpected));
    assert(!heavy.StageProducer(yes, no));
    assert(heavy.StageProducer(yes, yes));
    assert(!heavy.StageProducer(unexpected, unexpected));
    heavy.SceneReadback();
    assert(heavy.StageProducer(yes, yes));
    for (unsigned tick = 0; tick < 6; ++tick)
        for (unsigned current = 1; current < 6; ++current)
            for (unsigned id : {3u, 4u})
                for (bool clean : {false, true})
                    assert(ReadbackOverlap::CanReuseLinearCopy(tick, current, id, 3, clean) ==
                           (tick && current > tick && id == 3 && clean));
}
