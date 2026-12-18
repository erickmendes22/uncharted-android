// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_pair.h"
#include <cassert>
#include <cstdio>

int main() {
    using namespace EldenDelivery;
    unsigned before=0, after=0, controls=0;
    for(unsigned f=0;f<65536;f++) {
        auto a=EldenPair::Select(f,true), b=EldenPair::Profile(f,true,true);
        assert(a.control==b.control && a.optimized==b.optimized && a.pair==b.pair);
        assert(a.sample==EldenPair::Profile(f,true,false).sample);
        const auto live=EldenPair::Profile(f,false,true);
        assert(!live.pair && live.optimized && live.control==EldenPair::Select(f,false).control);
        assert(live.sample==(live.control || f%64==0));
        if (a.control) { assert(b.sample); ++controls; }
        else { before+=a.sample; after+=b.sample; }
    }
    assert(controls==8192 && before==4096 && after==1024);
    std::puts("PASS 8192 paired controls preserved, detailed 4096 -> 1024");
    for (unsigned count = 0; count <= 900; ++count) {
        for (unsigned pending = 0; pending < 5; ++pending) {
            for (unsigned flags = 0; flags < 8; ++flags) {
                const bool advance = Advance(count, pending, flags&1, flags&2, flags&4);
                const bool valid = !flags && count < 384 &&
                    ((!pending && count >= 48) || (pending == 1 && count >= 224));
                assert(advance == valid);
            }
        }
    }
    for (unsigned mask = 0; mask < 65536; ++mask) {
        std::vector<unsigned> valid;
        for (unsigned id = 0; id < 16; ++id)
            if (mask & (1u << id)) valid.push_back(id);
        for (bool refresh : {false, true}) {
            assert(FirstCopy(valid.size(), refresh, false) == 0);
            const auto first = FirstCopy(valid.size(), refresh, true);
            std::vector<unsigned> copied(valid.begin()+first, valid.end());
            if (valid.empty()) { assert(copied.empty()); continue; }
            assert(copied.back() == valid.back());
            assert(copied.size() == (refresh ? valid.size() : 1));
            for (unsigned i = 0; i < valid.size(); ++i)
                assert((refresh ? copied.at(i) : 42u) == (refresh ? valid.at(i) : 42u));
        }
    }
    Work base{2000, 1000, 160};
    assert(base.Matches({1900, 950, 152}));
    assert(!base.Matches({1899, 1000, 160}));
    assert(!base.Matches({2000, 949, 160}));
    assert(!base.Matches({2000, 1000, 151}));
    assert(!Work{}.Matches({}));
    EldenPair::Pairs pairs;
    for (unsigned i = 0; i < 64; ++i) {
        const auto a = EldenPair::Select(16*i,true);
        const auto b = EldenPair::Select(16*i+1,true);
        assert(a.optimized != b.optimized);
        const auto add = [&](auto tag) {
            pairs.Add({tag, tag.optimized ? 15. : 16., 2., base});
        };
        add(a);
        add(b);
    }
    assert(pairs.changes.size()==64 && pairs.rejected==0);
    for (double x : pairs.changes) assert(x == 1.);
    pairs.Add({EldenPair::Select(1024,true), 16., 2., base});
    pairs.Add({EldenPair::Select(1025,true), 15., 2., {2000,1000,80}});
    assert(pairs.rejected == 1);
    std::puts("PASS closed-scope feed, workload matching and alternating controls");
}
