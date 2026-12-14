// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/elden_cpu_sync.h"
#include "video_core/renderer_vulkan/elden_descriptor_delta.h"
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <thread>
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
    {
        using namespace Vulkan::Trail;
        std::atomic<unsigned> reports{};
        std::vector<std::thread> observers;
        for (int i = 0; i < 16; ++i) {
            observers.emplace_back([&] { if (FirstReporter()) ++reports; });
        }
        for (auto& t : observers) t.join();
        assert(reports.load() == 1);
        auto& log = journal;
        std::array<Id, Slots> gpu{};
        assert(!log.Observe(nullptr) && !log.Seal(true, 1));
        for (Id i = 1; i <= 3 * History; ++i) {
            log.Add({"draw", i, 0, 0, i, 0, 0, 0});
            const auto marker = log.Seal(false, 8);
            assert(bool(marker) == (i % 8 == 0));
            if (!marker) continue;
            const auto seen = log.Observe(gpu.data());
            assert(seen == marker - 1);
            const auto span = log.Window(seen);
            assert(span.bounded == (marker > 1));
            assert(span.first == i - 7 && span.last == i);
            gpu[marker % Slots] = marker;
        }
        gpu.fill(0);
        assert(!log.Observe(gpu.data()));
        log.Add({"submit", 0, 0, 0, 0, 0, 0, 0});
        assert(log.Seal(true, 8));
        assert(!log.Seal(true, 8));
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
        for (unsigned d = 0; d <= 1500; ++d)
            for (unsigned first : {192u, 256u, 384u, 448u, 608u, 768u})
                for (unsigned next : {0u, 384u, 576u, 736u})
                    for (bool closed : {false, true})
                        for (bool enabled : {false, true})
                            for (bool done : {false, true}) {
                                assert(ProbeSecond(d, first, next, closed, enabled, done) ==
                                    (closed && enabled && !done && d >= 384 && d <= 768 &&
                                     d >= first + 192 && d >= next));
                                for (unsigned pending = 0; pending < 3; ++pending)
                                    assert(FeedSecond(pending) == (pending == 0));
                            }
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
    {
        ShadowScopeHistory history;
        for (int i = 0; i < 4; ++i)
            assert(!history.Select(0, 0, 1024, 1024, false, {}).Restricted());
        auto cell = history.Select(0, 0, 1024, 1024, false, {});
        assert(cell.Restricted());
        assert(!history.Select(1024, 0, 1024, 1024, true, cell).Restricted());
        for (int i = 0; i < 64; ++i)
            assert(!history.Select(0, 0, 1024, 1024, false, {}).Restricted());
        assert(history.Select(0, 0, 1024, 1024, false, {}).Restricted());
    }
    for (unsigned run : {1u, 8u, 24u, 399u}) {
        ShadowScopeHistory history;
        unsigned restricted = 0, expansions = 0;
        for (unsigned frame = 0; frame < 300; ++frame) {
            ShadowArea open{};
            for (unsigned i = 0; i < 399; ++i) {
                const unsigned cell = (i / run) % 16;
                const unsigned x = (cell % 4) * 1024, y = (cell / 4) * 1024;
                const bool same = i % 9 != 0;
                auto next = history.Select(x, y, 1024, 1024, same, open);
                if (next.Restricted()) {
                    assert(next.x == x && next.y == y && next.width == 1024 && next.height == 1024);
                    if (!same) ++restricted;
                } else if (same && open.Restricted()) {
                    ++expansions;
                }
                open = next;
            }
        }
        if (run <= 8) assert(!restricted && !expansions);
        if (run == 399) assert(restricted == 300 * 45 - 4 && !expansions);
    }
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
