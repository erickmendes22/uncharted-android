// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/draw_cluster.h"
#include "video_core/renderer_vulkan/elden_draw_policy.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

int main() {
    using namespace EldenDraw;
    static_assert(Common::DrawCluster({}) == 0);
    static_assert(Common::DrawCluster({200,200,200,200}) == 0);
    static_assert(Common::DrawCluster({200,200,200,350}) == 0);
    static_assert(Common::DrawCluster({200,200,200,200,300,310}) == 48);
    static_assert(Common::DrawCluster({200,0,200,0,300,0,300}) == 80);
    static_assert(!CanFeed(415,0,true,true,false));
    static_assert(CanFeed(416,0,true,true,false));
    static_assert(CanFeed(608,0,true,true,false));
    static_assert(!CanFeed(609,0,true,true,false));
    static_assert(!CanFeed(512,1,true,true,false));
    static_assert(!CanFeed(512,0,false,true,false));
    static_assert(!CanFeed(512,0,true,false,false));
    static_assert(!CanFeed(512,0,true,true,true));

    static_assert(NextClosedProbe(128) == 192 && NextClosedProbe(191) == 192);
    static_assert(NextClosedProbe(192) == 256);
    Bucket bucket;
    for (unsigned i=0; i<4; ++i) bucket.Commit(bucket.Probe(i+1),i+1);
    const auto snapshot = bucket.tags;
    for (unsigned i=5; i<4096; ++i) (void)bucket.Probe(i);
    assert(snapshot==bucket.tags);
    for (unsigned i=0; i<4; ++i) assert(bucket.Probe(i+1)==i);
    bucket.Commit(bucket.Probe(8),8);
    assert(bucket.tags[0]==8 && bucket.hand==1);
    bucket.Commit(bucket.Probe(8),8);
    assert(bucket.hand==1);
    for (unsigned draws = 0; draws <= 1600; ++draws) {
        assert(!FeedClosed(draws, 2, true));
        assert(FeedClosed(draws, 0, false) == (draws >= 128 && draws <= 672));
        assert(FeedClosed(draws, 1, true) == (draws >= 288 && draws <= 608));
        assert(FeedClosed(draws, 1, false) == (draws >= 384 && draws <= 608));
    }
    // Hash collisions never substitute for comparing the complete descriptor.
    std::mt19937_64 gen{81};
    std::vector<Bucket> directory(8192);
    std::vector<std::uint64_t> payload(32768);
    for (unsigned n=0;n<1000000;++n) {
        auto descriptor = gen()%16384;
        auto key = (descriptor%4096)*2+1;
        auto group = (key>>1)/4;
        auto& b = directory[group];
        auto way=b.Probe(key);
        auto& value=payload[group*4+way];
        if (b.tags[way]==key && value==descriptor) continue;
        if (gen()&1) {
            b.Commit(way,key);
            value=descriptor;
            assert(b.tags[b.Probe(key)]==key && payload[group*4+b.Probe(key)]==descriptor);
        }
    }
    std::puts("PASS: draw cluster, submission gates, deferred admission and collisions");
}
