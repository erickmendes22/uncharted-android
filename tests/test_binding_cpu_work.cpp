// SPDX-License-Identifier: GPL-2.0-or-later
// Differential correctness for the production ring cursor and fetch selection.
// Optional timings cover these CPU fragments, not a renderer, a frame or a GPU.
#include "video_core/renderer_vulkan/ring_binding_lookup.h"
// Existing shader headers trigger these host warnings independently of this
// change. Keep warnings-as-errors for the new helpers and test itself.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wreorder"
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#pragma GCC diagnostic ignored "-Winvalid-constexpr"
#include "shader_recompiler/frontend/fetch_shader.h"
#pragma GCC diagnostic pop
#include "video_core/renderer_vulkan/fetch_shader_selection.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <time.h>
#include <utility>
#include <vector>

namespace AllocationCount {
struct Counts { u64 allocations = 0, frees = 0, bytes = 0; };
bool enabled = false;
Counts counts;
}

// Count actual allocations by std::vector<VertexAttribute>. Disabled during
// timing; no per-allocation atomics or counters are included in the comparison.
[[gnu::noinline]] void* operator new(std::size_t bytes) {
    void* memory = std::malloc(bytes ? bytes : 1);
    if (!memory) throw std::bad_alloc{};
    if (AllocationCount::enabled) {
        ++AllocationCount::counts.allocations;
        AllocationCount::counts.bytes += bytes;
    }
    return memory;
}
[[gnu::noinline]] void operator delete(void* memory) noexcept {
    if (memory && AllocationCount::enabled) ++AllocationCount::counts.frees;
    std::free(memory);
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete[](void* memory) noexcept { ::operator delete(memory); }
void operator delete(void* memory, std::size_t) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, std::size_t) noexcept { ::operator delete(memory); }

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }

namespace {
using Vulkan::RingBindings::Binding;
using Vulkan::RingBindings::Stage;
using Fetch = Shader::Gcn::FetchShaderData;
using FetchValue = std::optional<Fetch>;
static_assert(sizeof(Binding) == 24 && offsetof(Binding, address) == 16);
static_assert(sizeof(Stage) == 24 && offsetof(Stage, count) == 16);

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error{message};
}

u32 Random(u32& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// Stage lookup compares identities only; no Shader::Info is dereferenced by
// either implementation. Back these tokens with real storage, not guest memory.
alignas(std::max_align_t) std::array<std::byte, 64> identities{};
const Shader::Info* Identity(std::size_t index) {
    return reinterpret_cast<const Shader::Info*>(identities.data() + index * 8);
}

// Exact pre-change FindRingBinding control flow, including first-stage/first-
// index precedence. This oracle is independent of the production helper.
const Binding* LegacyFind(std::span<const Stage> stages, const Shader::Info* info, u32 index) {
    for (u32 i = 0; i < stages.size(); ++i) {
        if (stages[i].info == info) {
            for (u32 j = 0; j < stages[i].count; ++j) {
                if (stages[i].bindings[j].index == index) return &stages[i].bindings[j];
            }
            return nullptr;
        }
    }
    return nullptr;
}

u64 BindingValue(const Binding* binding) {
    return binding ? binding->offset + binding->address + binding->size + binding->index
                   : 0x6a09e667f3bcc909ULL;
}

void CheckRingQueries(std::span<const Stage> stages, const Shader::Info* info,
                      std::span<const u32> queries) {
    Vulkan::RingBindings::Cursor cursor{Vulkan::RingBindings::ForStage(stages, info)};
    for (const u32 query : queries) {
        const auto* expected = LegacyFind(stages, info, query);
        Require(Vulkan::RingBindings::Find(stages, info, query) == expected,
                "one-shot ring lookup differs from original");
        Require(cursor.Find(query) == expected, "ring cursor changed binding identity");
    }
}

void CheckRing() {
    std::vector<u32> queries;
    for (u32 i = 0; i < 96; ++i) { queries.push_back(i); queries.push_back(i); }
    for (u32 i = 96; i > 0; --i) queries.push_back(i - 1);
    u32 random = 0x12345u;
    for (u32 i = 0; i < 2048; ++i) queries.push_back(Random(random) % 96);
    queries.push_back(std::numeric_limits<u32>::max());
    queries.push_back(0);
    CheckRingQueries({}, Identity(0), queries);
    for (u32 count = 0; count <= 32; ++count) {
        for (u32 mode = 0; mode < 3; ++mode) {
            std::vector<Binding> bindings;
            for (u32 i = 0; i < count; ++i) {
                const u32 index = mode == 0 ? i : mode == 1 ? i * 2 : i / 2;
                bindings.push_back({index, 32 + i, u64(i) * 256, 0x100000 + u64(i) * 4096});
            }
            std::array<Binding, 1> later{{{95, 17, 99, 0x200000}}};
            std::array<Stage, 4> stages{{
                {Identity(1), later.data(), 1},
                {Identity(0), bindings.data(), count},
                {Identity(0), later.data(), 1},
                {Identity(2), later.data(), 1},
            }};
            CheckRingQueries(stages, Identity(0), queries);
            CheckRingQueries(stages, Identity(1), queries);
            CheckRingQueries(stages, Identity(2), queries);
            CheckRingQueries(stages, Identity(3), queries);
        }
    }
}

FetchValue MakeFetch(u32 attributes, u32 seed = 1) {
    Fetch fetch;
    fetch.size = attributes * 8 + 4;
    fetch.vertex_offset_sgpr = static_cast<s8>(seed % 13);
    fetch.instance_offset_sgpr = static_cast<s8>((seed + 7) % 13);
    for (u32 i = 0; i < attributes; ++i) {
        Shader::Gcn::VertexAttribute attribute{};
        attribute.semantic = static_cast<u8>(i);
        attribute.dest_vgpr = static_cast<u8>((seed + i) % 32);
        attribute.num_elements = static_cast<u8>(i % 4 + 1);
        attribute.sgpr_base = static_cast<u8>((seed + i) % 16);
        attribute.dword_offset = static_cast<u8>(i * 4);
        attribute.instance_data = static_cast<u8>(i % 4);
        attribute.inst_offset = static_cast<u8>((seed + i * 7) % 256);
        attribute.data_format = static_cast<u8>((seed + i * 3) % 16);
        attribute.num_format = static_cast<u8>((seed + i * 5) % 8);
        fetch.attributes.push_back(attribute);
    }
    return fetch;
}

bool SameFetch(const FetchValue& a, const FetchValue& b) {
    if (a.has_value() != b.has_value()) return false;
    if (!a) return true;
    if (a->size != b->size || a->vertex_offset_sgpr != b->vertex_offset_sgpr ||
        a->instance_offset_sgpr != b->instance_offset_sgpr ||
        a->attributes.size() != b->attributes.size()) return false;
    for (std::size_t i = 0; i < a->attributes.size(); ++i) {
        const auto& x = a->attributes[i];
        const auto& y = b->attributes[i];
        if (x.semantic != y.semantic || x.dest_vgpr != y.dest_vgpr ||
            x.num_elements != y.num_elements || x.sgpr_base != y.sgpr_base ||
            x.dword_offset != y.dword_offset || x.instance_data != y.instance_data ||
            x.inst_offset != y.inst_offset || x.data_format != y.data_format ||
            x.num_format != y.num_format) return false;
    }
    return true;
}

u64 FetchValueHash(const FetchValue& fetch) {
    if (!fetch) return 0x510e527fade682d1ULL;
    u64 value = fetch->size + u64(fetch->vertex_offset_sgpr + 1) * 257 +
                u64(fetch->instance_offset_sgpr + 1) * 65537;
    for (const auto& attribute : fetch->attributes) {
        value += attribute.semantic + u64(attribute.dest_vgpr) * 3 +
                 u64(attribute.num_elements) * 7 + u64(attribute.sgpr_base) * 13 +
                 u64(attribute.dword_offset) * 17 + u64(attribute.instance_data) * 23 +
                 u64(attribute.inst_offset) * 31 + u64(attribute.data_format) * 37 +
                 u64(attribute.num_format) * 41;
    }
    return value;
}

template <bool Move>
u64 SelectFreshFetch(const FetchValue& cached) {
    FetchValue selected;
    // GetProgram returns an owning copy of the cached module's value in both
    // policies. Only the following transfer to the selection is changed.
    FetchValue result = cached;
    if constexpr (Move) {
        Vulkan::TakeFetchShader(selected, std::move(result));
    } else {
        if (result) selected = result;
    }
    return FetchValueHash(selected);
}

template <bool Move>
AllocationCount::Counts CountFetch(const FetchValue& cached) {
    AllocationCount::counts = {};
    AllocationCount::enabled = true;
    const u64 value = SelectFreshFetch<Move>(cached);
    AllocationCount::enabled = false;
    Require(value == FetchValueHash(cached), "counted fetch selection changed value");
    return AllocationCount::counts;
}

void CheckFetch(bool report) {
    for (u32 count : {0u, 1u, 2u, 4u, 8u, 16u, 32u, 64u}) {
        const auto cached = MakeFetch(count);
        const auto original = cached;
        for (u32 previous : {0u, 3u, 32u}) {
            for (bool present : {false, true}) {
                auto old_selection = previous ? MakeFetch(previous, 7) : FetchValue{};
                auto new_selection = old_selection;
                auto old_result = present ? cached : FetchValue{};
                auto new_result = old_result;
                if (old_result) old_selection = old_result;
                Vulkan::TakeFetchShader(new_selection, std::move(new_result));
                Require(SameFetch(old_selection, new_selection), "fetch transfer changed data");
            }
        }
        const auto copied = CountFetch<false>(cached);
        const auto moved = CountFetch<true>(cached);
        Require(SameFetch(cached, original), "fetch selection modified cached module");
        Require(copied.allocations == (count ? 2 : 0) &&
                    moved.allocations == (count ? 1 : 0),
                "owning fetch transfer did not remove the extra allocation");
        Require(copied.frees == copied.allocations && moved.frees == moved.allocations,
                "fetch transfer changed allocation lifetime");
        if (report) {
            std::printf("{\"attributes\":%u,\"copy_allocations\":%llu,\"move_allocations\":%llu,"
                        "\"copy_bytes\":%llu,\"move_bytes\":%llu}\n", count,
                (unsigned long long)copied.allocations, (unsigned long long)moved.allocations,
                (unsigned long long)copied.bytes, (unsigned long long)moved.bytes);
        }
    }
    Require(CountFetch<false>({}).allocations == 0 && CountFetch<true>({}).allocations == 0,
            "absent fetch shader allocates");
}

u64 Parse(const char* text, u64 minimum, u64 maximum) {
    const std::string_view value{text};
    u64 result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
        result < minimum || result > maximum) throw std::runtime_error{"invalid numeric argument"};
    return result;
}

u64 CpuTime() {
    timespec value{};
    Require(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value) == 0, "process CPU clock failed");
    return u64(value.tv_sec) * 1000000000ULL + u64(value.tv_nsec);
}

struct Sample { u64 cpu_ns, wall_ns, checksum; };
template <class Work>
void Measure(const char* fragment, const char* policy, const char* order, u32 width,
             u32 draws, u32 batches, Work&& work) {
    // A batch is a repeated CPU fragment, not a frame. Keep every raw sample.
    std::vector<Sample> samples;
    samples.reserve(batches);
    work(0, std::min(draws, 256u));
    const u64 cpu_start = CpuTime();
    const auto wall_start = std::chrono::steady_clock::now();
    for (u32 batch = 0; batch < batches; ++batch) {
        const u64 cpu_before = CpuTime();
        const auto wall_before = std::chrono::steady_clock::now();
        const u64 checksum = work(batch, draws);
        const auto wall_after = std::chrono::steady_clock::now();
        const u64 cpu_after = CpuTime();
        samples.push_back({cpu_after - cpu_before,
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(wall_after - wall_before).count()),
            checksum});
    }
    const auto wall_end = std::chrono::steady_clock::now();
    const u64 cpu_end = CpuTime();
    std::printf("{\"fragment\":\"%s\",\"policy\":\"%s\",\"order\":\"%s\",\"width\":%u,"
                "\"draws_per_batch\":%u,\"batches\":%u,\"binding_bytes\":%zu,\"attribute_bytes\":%zu,"
                "\"total_cpu_ns\":%llu,\"total_wall_ns\":%llu,\"samples\":[", fragment, policy,
        order, width, draws, batches, sizeof(Binding), sizeof(Shader::Gcn::VertexAttribute),
        (unsigned long long)(cpu_end - cpu_start),
        (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(wall_end - wall_start).count());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto& sample = samples[i];
        std::printf("%s{\"cpu_ns\":%llu,\"wall_ns\":%llu,\"checksum\":%llu}", i ? "," : "",
            (unsigned long long)sample.cpu_ns, (unsigned long long)sample.wall_ns,
            (unsigned long long)sample.checksum);
    }
    std::puts("]}");
}

struct Fixture {
    std::vector<Binding> bindings;
    std::vector<u32> queries;
    std::array<Stage, 3> stages;
};

template <bool Cursor>
u64 RingWork(const Fixture& fixture) {
    u64 value = 0;
    if constexpr (Cursor) {
        Vulkan::RingBindings::Cursor cursor{
            Vulkan::RingBindings::ForStage(fixture.stages, Identity(0))};
        for (const u32 query : fixture.queries) value += BindingValue(cursor.Find(query));
    } else {
        for (const u32 query : fixture.queries)
            value += BindingValue(LegacyFind(fixture.stages, Identity(0), query));
    }
    return value;
}

template <bool Cursor>
void BenchmarkRing(u32 width, bool shuffled, u32 draws, u32 batches) {
    std::array<Fixture, 64> fixtures;
    u32 random = 0x12345u;
    for (u32 f = 0; f < fixtures.size(); ++f) {
        auto& fixture = fixtures[f];
        for (u32 i = 0; i < width; ++i) {
            fixture.bindings.push_back({i * 2, 64 + f + i, u64(f + i) * 256,
                                        0x100000 + u64(f * width + i) * 4096});
            fixture.queries.push_back(i * 2);
        }
        if (shuffled) {
            for (u32 i = width; i > 1; --i)
                std::swap(fixture.queries[i - 1], fixture.queries[Random(random) % i]);
        }
        fixture.stages = {{{Identity(1), nullptr, 0},
                           {Identity(0), fixture.bindings.data(), width},
                           {Identity(2), nullptr, 0}}};
        Require(RingWork<false>(fixture) == RingWork<true>(fixture), "benchmark ring work differs");
    }
    Measure("ring_lookup", Cursor ? "cursor" : "linear", shuffled ? "shuffled" : "ordered",
        width, draws, batches, [&](u32 batch, u32 count) {
            u64 value = 0;
            for (u32 draw = 0; draw < count; ++draw) {
                const auto& fixture = fixtures[(draw + batch) % fixtures.size()];
                asm volatile("" : : "g"(&fixture) : "memory");
                value += RingWork<Cursor>(fixture);
            }
            return value;
        });
}

template <bool Move>
void BenchmarkFetch(u32 width, u32 draws, u32 batches) {
    std::array<FetchValue, 64> cached;
    for (u32 i = 0; i < cached.size(); ++i) cached[i] = MakeFetch(width, i + 1);
    Measure("fetch_selection", Move ? "move" : "copy", "ordered", width, draws, batches,
        [&](u32 batch, u32 count) {
            u64 value = 0;
            for (u32 draw = 0; draw < count; ++draw)
                value += SelectFreshFetch<Move>(cached[(draw + batch) % cached.size()]);
            return value;
        });
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 1 || (argc == 2 && std::string_view{argv[1]} == "--counts")) {
        CheckRing();
        CheckFetch(argc == 2);
        std::puts("PASS: production ring cursor matches original lookups; owning fetch transfer preserves data and removes one allocation");
        return 0;
    }
    Require(argc >= 7 && std::string_view{argv[1]} == "--benchmark", "invalid arguments");
    const std::string_view fragment{argv[2]}, policy{argv[3]};
    const u32 width = static_cast<u32>(Parse(argv[4], 1, 64));
    const bool ring = fragment == "ring";
    Require((ring && argc == 8) || (fragment == "fetch" && argc == 7), "invalid benchmark arguments");
    const u32 draws = static_cast<u32>(Parse(argv[ring ? 6 : 5], 1, 1000000));
    const u32 batches = static_cast<u32>(Parse(argv[ring ? 7 : 6], 1, 4096));
    Require(u64(draws) * batches <= 50000000, "benchmark workload exceeds bound");
    if (ring) {
        const std::string_view order{argv[5]};
        Require(order == "ordered" || order == "shuffled", "invalid query order");
        if (policy == "linear") BenchmarkRing<false>(width, order == "shuffled", draws, batches);
        else if (policy == "cursor") BenchmarkRing<true>(width, order == "shuffled", draws, batches);
        else throw std::runtime_error{"invalid ring policy"};
    } else {
        if (policy == "copy") BenchmarkFetch<false>(width, draws, batches);
        else if (policy == "move") BenchmarkFetch<true>(width, draws, batches);
        else throw std::runtime_error{"invalid fetch policy"};
    }
    return 0;
} catch (const std::exception& error) {
    AllocationCount::enabled = false;
    std::fprintf(stderr, "binding CPU work: %s\n", error.what());
    return 2;
}
