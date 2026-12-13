// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/elden_cpu_sync.h"
#include "video_core/renderer_vulkan/elden_descriptor_delta.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace Vulkan::EldenWork;

struct Copy { std::uint64_t srcOffset, dstOffset, size; };
struct Payload {
    const int* program{};
    std::uint64_t hash{};
    unsigned hw_stage{};
    std::uint64_t pgm_base{};
    const std::uint32_t* flat{};
    std::uint32_t flat_size{};
    const int* resources{};
};

int main() {
    static_assert(EldenCpu::RingRead(false, 864, 864));
    static_assert(!EldenCpu::RingRead(true, 864, 864));
    static_assert(!EldenCpu::RingRead(false, 128, 864));
    static_assert(!EldenCpu::RingRead(false, 0, 0));
    for (unsigned mask = 0; mask != 8; ++mask) {
        unsigned calls = 0;
        const bool eligible = EldenCpu::SceneRead(mask & 1,
            [&] { ++calls; return mask & 2; },
            [&] { ++calls; return mask & 4; });
        assert(eligible == (mask == 1));
        assert(calls == (!(mask & 1) ? 0u : (mask & 2) ? 1u : 2u));
    }
    using Vulkan::EldenWork::FlushBufferHistory;
    {
        struct Key {
            std::uint64_t a{}, b{}, c{};
            unsigned type{};
            bool operator==(const Key&) const = default;
        };
        std::mt19937_64 random(169);
        EldenCpu::DescriptorDelta<unsigned, Key> memo;
        std::array<Key, 64> desired{}, actual{};
        unsigned last_layout = 0;
        for (unsigned step = 0; step < 500000; ++step) {
            unsigned n = 1 + random() % 64, layout = random() % 5;
            const bool reset = random() % 11 == 0 || layout != last_layout;
            if (reset) { memo.Invalidate(); actual.fill({}); }
            for (unsigned i = 0; i < n; ++i)
                if (random() % 3 == 0)
                    desired[i] = {random(), random(), random(), unsigned(random() % 4)};
            const bool reject = random() % 29 == 0;
            const unsigned reject_idx = random() % n;
            const auto mask = memo.Update(layout, n, [&](unsigned i) -> std::optional<Key> {
                if (reject && i == reject_idx) return {};
                return desired[i];
            });
            if (!mask) {
                assert(reject);
                std::copy_n(desired.begin(), n, actual.begin());
            } else {
                if (reset) assert(std::popcount(*mask) == int(n));
                for (unsigned i = 0; i < n; ++i)
                    if ((*mask >> i) & 1) actual[i] = desired[i];
            }
            assert(std::equal(desired.begin(), desired.begin() + n, actual.begin()));
            last_layout = layout;
        }
    }
    {
        using namespace EldenCpu;
        std::mt19937_64 random(169);
        SamplerMemo<std::uint64_t, 4> memo;
        for (std::uint64_t i = 0; i < 1000000; ++i) {
            const SamplerKey key{random() % 32, random() % 16,
                static_cast<std::uint32_t>(random() % 4), bool(random() % 2)};
            const auto epoch = i / 333;
            const auto resolve = [&] { return (key.raw0 ^ std::rotl(key.raw1, 13) ^
                key.bias ^ key.depth) + epoch; };
            assert(memo.Get(key, epoch, resolve) == resolve());
        }
        for (unsigned depth : {0u, 255u, 256u, 490u, 640u}) {
            for (bool draining : {false, true}) {
                for (bool closed : {false, true}) {
                    unsigned feeds = 0;
                    for (unsigned g = 0; g <= 1500; ++g) {
                        assert(!DepthLead(depth, g, closed, draining, true));
                        assert(DepthLead(depth, g, closed, draining, false) ==
                            (closed && draining && depth >= 256 && g >= 64 && g < 192));
                        if (DepthLead(depth, g, closed, draining, feeds != 0)) ++feeds;
                    }
                    assert(feeds == unsigned(depth >= 256 && draining && closed));
                }
            }
        }
        static_assert(RecorderCaughtUp(0, 0, 0, 0));
        static_assert(RecorderCaughtUp(5000, 5000, 1000, 1000));
        static_assert(!RecorderCaughtUp(4999, 5000, 1000, 1000));
        static_assert(!RecorderCaughtUp(5000, 5000, 999, 1000));
        static_assert(!RecorderCaughtUp(4999, 5000, 999, 1000));
        constexpr auto cap = 3u << 20;
        static_assert(!CanStreamDepth(0, 16384) && CanStreamDepth(0, 16385));
        static_assert(CanStreamDepth(cap - 262144, 262144));
        static_assert(!CanStreamDepth(cap - 262143, 262144));
        static_assert(!CanStreamDepth(UINT64_MAX, 32768));
        static_assert(!CanStreamDepth(0, 262145));
        struct Draw { std::uint64_t reg_checksum{}; unsigned state{}; };
        std::vector<std::uint64_t> stamps(1536);
        for (auto& stamp : stamps) stamp = random();
        auto draws = BuildStampedDraws<Draw>(stamps, false);
        assert(draws);
        for (std::size_t i = 0; i < stamps.size(); ++i)
            assert(draws[i].reg_checksum == stamps[i] && draws[i].state == 0);
        assert(!BuildStampedDraws<Draw>(stamps, true));
        assert(!BuildStampedDraws<Draw>({}, false));
        assert(FinishedOrdinal > stamps.size());
    }
    static_assert(!FlushBufferHistory(true,false,true,false,0));
    static_assert(!FlushBufferHistory(true,false,true,false,15));
    static_assert(FlushBufferHistory(true,false,true,false,16));
    static_assert(FlushBufferHistory(true,true,true,false,0));
    static_assert(FlushBufferHistory(true,false,true,true,0));
    static_assert(FlushBufferHistory(true,false,false,false,0));
    static_assert(FlushBufferHistory(false,false,true,false,0));
    assert(ChooseShadowArea(1024, 2048, 1024, 1024, false, {}) ==
           (ShadowArea{1024, 2048, 1024, 1024}));
    const auto area = ChooseShadowArea(0, 0, 2048, 2048, false, {});
    assert(area == (ShadowArea{0, 0, 2048, 2048}));
    assert(ChooseShadowArea(0, 0, 1024, 1024, true, area) == area);
    assert(!ChooseShadowArea(2048, 0, 1024, 1024, true, area).Restricted());
    assert(!ChooseShadowArea(0, 0, 1024, 1024, true, {}).Restricted());
    assert(!ChooseShadowArea(-1, 0, 1, 1, false, {}).Restricted());
    assert(!ChooseShadowArea(4090, 4090, 100, 100, false, {}).Restricted());
    assert(!ChooseShadowArea(0, 0, 0, 1, false, {}).Restricted());
    assert(!ChooseShadowArea(1, 1, UINT32_MAX, 1, false, {}).Restricted());
    std::mt19937 rng(4523);
    unsigned restricted = 0;
    for (int i = 0; i < 100000; ++i) {
        const unsigned x = rng() % 4096, y = rng() % 4096;
        const unsigned w = 1 + rng() % (4096 - x), h = 1 + rng() % (4096 - y);
        const auto a = ChooseShadowArea(x, y, w, h, false, {});
        if (!a.Restricted()) continue;
        ++restricted;
        assert(a.x <= x && a.y <= y && a.x + unsigned(a.width) >= x + w &&
               a.y + unsigned(a.height) >= y + h);
        assert(a.x + unsigned(a.width) <= 4096 && a.y + unsigned(a.height) <= 4096);
        assert(ChooseShadowArea(x, y, w, h, true, a) == a);
    }
    std::vector<Copy> copies;
    for (unsigned i = 0; i < 12; ++i) copies.push_back({i * 4096ull, i * 65536ull, 4096});
    const auto span = std::span<const Copy>{copies};
    const auto plan = PlanCopies(span);
    assert(!plan.source.exact && plan.destination.exact);
    unsigned visits = 0; std::uint64_t bytes = 0;
    VisitCopySide<true>(span, plan.destination, [&](auto off, auto size) {
        assert(off == visits * 65536ull && size == 4096);
        ++visits; bytes += size;
    });
    assert(visits == 12 && bytes == 49152);
    const auto old_bytes = plan.destination.end - plan.destination.begin;
    assert(old_bytes == 724992);
    for (int i = 0; i < 10000; ++i) {
        copies.clear();
        const unsigned count = 1 + rng() % 50;
        for (unsigned j = 0; j < count; ++j)
            copies.push_back({rng() % 65536, rng() % 65536, 1 + rng() % 4096});
        const auto sp = std::span<const Copy>{copies};
        const auto p = PlanCopies(sp);
        for (bool dest : {false, true}) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
            const auto add = [&](auto off, auto size) { ranges.emplace_back(off, off + size); };
            if (dest) VisitCopySide<true>(sp, p.destination, add);
            else VisitCopySide<false>(sp, p.source, add);
            for (const auto& c : copies) {
                const auto off = dest ? c.dstOffset : c.srcOffset;
                assert(std::ranges::any_of(ranges, [&](auto r) {
                    return r.first <= off && r.second >= off + c.size;
                }));
            }
        }
    }
    int program = 1, other = 2, resource = 3;
    std::uint32_t saved[]{1, 2, 3, 4}, live[]{1, 2, 3, 4};
    StagePayloadCache<Payload, 1> cache;
    Payload key{&program, 42, 0, 100, live, 4, nullptr};
    assert(!cache.Find(key));
    cache.Store({&program, 42, 0, 100, saved, 4, &resource});
    assert(cache.Find(key)->resources == &resource);
    live[3] = 5; assert(!cache.Find(key)); live[3] = 4;
    key.pgm_base = 101; assert(!cache.Find(key)); key.pgm_base = 100;
    key.hw_stage = 1; assert(!cache.Find(key)); key.hw_stage = 0;
    key.hash = 43; assert(!cache.Find(key)); key.hash = 42;
    key.flat_size = 3; assert(!cache.Find(key)); key.flat_size = 4;
    key.program = &other; assert(!cache.Find(key)); key.program = &program;
    cache.Store({&other, 42, 0, 100, saved, 4, &resource}); assert(!cache.Find(key));
    cache.Store({&program, 42, 0, 100, saved, 4, &resource}); cache.Clear();
    assert(!cache.Find(key));
    std::printf("PASS: 100000 atlas rectangles (%u restricted), 10000 copy batches, exact payload identity; sparse destination %llu -> 49152 bytes tracked\n",
                restricted, static_cast<unsigned long long>(old_bytes));
}
