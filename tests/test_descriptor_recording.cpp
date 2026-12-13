// SPDX-License-Identifier: GPL-2.0-or-later
// Real Vulkan descriptor structs, production packing helpers and RecordChunk.
// No Vulkan device/calls or fabricated driver cost. Optional timings include
// layout, copying, pointer patching, push-data/descriptor command construction
// and chunk acquisition; validation/command consumption is outside the timer.
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_descriptor_recording.h"

#include <array>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <time.h>
#include <type_traits>
#include <vector>

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
// Platform boundaries only: no runtime toggle file or process logger in this
// standalone test. Assertions still abort and RecordChunk prefetch stays on.
extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) { std::abort(); }
}

namespace Packing = Vulkan::DescriptorRecording;
using Vulkan::RecordChunk;

template <class Handle>
Handle HandleValue(uintptr_t value) {
    using Raw = typename Handle::CType;
    if constexpr (std::is_pointer_v<Raw>) return Handle{reinterpret_cast<Raw>(value)};
    else return Handle{static_cast<Raw>(value)};
}
template <class Handle>
u64 HandleBits(Handle value) {
    using Raw = typename Handle::CType;
    if constexpr (std::is_pointer_v<Raw>) return reinterpret_cast<uintptr_t>(static_cast<Raw>(value));
    else return u64(static_cast<Raw>(value));
}

struct Payload {
    std::vector<vk::DescriptorBufferInfo> buffers;
    std::vector<vk::DescriptorImageInfo> images;
    std::vector<vk::BufferView> views;
    vk::WriteDescriptorSet write{};
};

struct Input {
    std::vector<Payload> payloads;
    std::vector<vk::WriteDescriptorSet> writes;
    void Add(vk::DescriptorType type, u32 count, u32 seed, bool all_pointers = false) {
        Payload payload;
        const bool image = type == vk::DescriptorType::eSampler ||
            type == vk::DescriptorType::eCombinedImageSampler ||
            type == vk::DescriptorType::eSampledImage || type == vk::DescriptorType::eStorageImage ||
            type == vk::DescriptorType::eInputAttachment;
        const bool view = type == vk::DescriptorType::eUniformTexelBuffer ||
                          type == vk::DescriptorType::eStorageTexelBuffer;
        // Keep a nonnull array even for descriptorCount=0, to verify its exact
        // pointer semantics. No command dereferences those zero-length arrays.
        const u32 elements = std::max(1u, count);
        for (u32 i = 0; i < elements; ++i) {
            const uintptr_t token = 0x1000 + seed * 64 + i;
            if ((!image && !view) || all_pointers) payload.buffers.push_back({
                .buffer = HandleValue<vk::Buffer>(token), .offset = token * 128,
                .range = 64 + (token % 4096)});
            if (image || all_pointers) payload.images.push_back({
                .sampler = HandleValue<vk::Sampler>(token + 1),
                .imageView = HandleValue<vk::ImageView>(token + 2),
                .imageLayout = i % 2 ? vk::ImageLayout::eGeneral : vk::ImageLayout::eShaderReadOnlyOptimal});
            if (view || all_pointers) payload.views.push_back(HandleValue<vk::BufferView>(token + 3));
        }
        payload.write = {.dstSet = HandleValue<vk::DescriptorSet>(seed + 10),
            .dstBinding = u32(payloads.size()), .dstArrayElement = seed % 3,
            .descriptorCount = count, .descriptorType = type};
        payloads.push_back(std::move(payload));
    }
    void Finish() {
        writes.clear();
        for (auto& payload : payloads) {
            auto write = payload.write;
            write.pBufferInfo = payload.buffers.empty() ? nullptr : payload.buffers.data();
            write.pImageInfo = payload.images.empty() ? nullptr : payload.images.data();
            write.pTexelBufferView = payload.views.empty() ? nullptr : payload.views.data();
            writes.push_back(write);
        }
    }
};

u64 Digest(std::span<const vk::WriteDescriptorSet> writes) {
    u64 hash = 0xcbf29ce484222325ULL;
    const auto add = [&](u64 value) { hash = (hash ^ value) * 0x100000001b3ULL; };
    for (const auto& write : writes) {
        add(u64(write.sType)); add(HandleBits(write.dstSet)); add(write.dstBinding);
        add(write.dstArrayElement); add(write.descriptorCount); add(u64(write.descriptorType));
        for (u32 i = 0; i < write.descriptorCount; ++i) {
            if (write.pBufferInfo) {
                const auto& value = write.pBufferInfo[i];
                add(HandleBits(value.buffer)); add(value.offset); add(value.range);
            }
            if (write.pImageInfo) {
                const auto& value = write.pImageInfo[i];
                add(HandleBits(value.sampler)); add(HandleBits(value.imageView)); add(u64(value.imageLayout));
            }
            if (write.pTexelBufferView) add(HandleBits(write.pTexelBufferView[i]));
        }
    }
    return hash;
}

void Equal(std::span<const vk::WriteDescriptorSet> expected,
           std::span<const vk::WriteDescriptorSet> actual) {
    assert(expected.size() == actual.size());
    for (size_t w = 0; w < expected.size(); ++w) {
        const auto& a = expected[w]; const auto& b = actual[w];
        assert(a.sType == b.sType && a.pNext == b.pNext && a.dstSet == b.dstSet &&
               a.dstBinding == b.dstBinding && a.dstArrayElement == b.dstArrayElement &&
               a.descriptorCount == b.descriptorCount && a.descriptorType == b.descriptorType);
        const auto arrays_equal = [count = a.descriptorCount](const auto* x, const auto* y) {
            assert(bool(x) == bool(y));
            if (!count) { assert(x == y); return; }
            if (x) for (u32 i = 0; i < count; ++i) assert(x[i] == y[i]);
        };
        arrays_equal(a.pBufferInfo, b.pBufferInfo);
        arrays_equal(a.pImageInfo, b.pImageInfo);
        arrays_equal(a.pTexelBufferView, b.pTexelBufferView);
    }
    assert(Digest(expected) == Digest(actual));
}

struct Counts { u64 reserves = 0, allocations = 0, overflow = 0, bytes = 0; };

// Scheduler's recording-storage front end, with device/thread boundaries
// replaced by a reusable pool of REAL RecordChunks. The allocation/reservation
// branches mirror the adjacent production methods. The descriptor packing and
// legacy baseline are shared with production, not reimplemented here.
// Counts compile out of timed trials so accounting cannot exaggerate the old
// per-array allocation cost. New production diagnostics remain in both builds.
template <bool observe = false>
struct Recorder {
    std::vector<std::unique_ptr<RecordChunk>> chunks;
    size_t current = 0;
    bool deferred = true;
    Counts counts;
    Recorder() { chunks.push_back(std::make_unique<RecordChunk>()); }
    RecordChunk& Chunk() { return *chunks[current]; }
    bool IsRecordingDeferred() const { return deferred; }
    void NextChunk() {
        ++current;
        if (current == chunks.size()) chunks.push_back(std::make_unique<RecordChunk>());
    }
    void ReserveRecordData(size_t bytes) {
        if constexpr (observe) ++counts.reserves;
        if (!IsRecordingDeferred()) return;
        if (bytes > RecordChunk::Capacity - 1024) bytes = 0;
        if (RecordChunk::Capacity - Chunk().Size() < bytes + 1024) NextChunk();
    }
    void* AllocateRecordData(size_t bytes, size_t alignment) {
        assert(IsRecordingDeferred());
        assert(alignment && !(alignment & (alignment - 1)) && alignment <= alignof(std::max_align_t));
        const bool fits = alignment <= RecordChunk::Capacity - 1024 &&
                          bytes <= RecordChunk::Capacity - 1024 - alignment;
        ReserveRecordData(fits ? bytes + alignment : RecordChunk::Capacity);
        void* storage = nullptr;
        if (fits && RecordChunk::Capacity - Chunk().Size() >= bytes + alignment + 1024)
            storage = Chunk().Allocate(bytes, alignment);
        if (!storage) {
            storage = Chunk().AllocateOverflow(bytes);
            if constexpr (observe) ++counts.overflow;
        }
        if constexpr (observe) { ++counts.allocations; counts.bytes += bytes; }
        return storage;
    }
    template <class T>
    std::span<const T> RecordData(std::span<const T> data) {
        if (!IsRecordingDeferred() || data.empty()) return data;
        const size_t bytes = data.size_bytes();
        ReserveRecordData(bytes + alignof(T));
        void* storage = nullptr;
        if (RecordChunk::Capacity - Chunk().Size() >= bytes + alignof(T) + 1024)
            storage = Chunk().Allocate(bytes, alignof(T));
        if (!storage) {
            storage = Chunk().AllocateOverflow(bytes);
            if constexpr (observe) ++counts.overflow;
        }
        if constexpr (observe) { ++counts.allocations; counts.bytes += bytes; }
        std::memcpy(storage, data.data(), bytes);
        return {static_cast<T*>(storage), data.size()};
    }
    template <class Function>
    void Record(Function&& function) {
        if (!Chunk().Push(std::forward<Function>(function))) {
            NextChunk();
            const bool pushed = Chunk().Push(std::forward<Function>(function));
            assert(pushed);
        }
    }
    void Execute() {
        for (size_t i = 0; i <= current; ++i) chunks[i]->Execute(vk::CommandBuffer{});
        current = 0;
    }
};

void Correctness() {
    constexpr std::array types{
        vk::DescriptorType::eSampler, vk::DescriptorType::eCombinedImageSampler,
        vk::DescriptorType::eSampledImage, vk::DescriptorType::eStorageImage,
        vk::DescriptorType::eUniformTexelBuffer, vk::DescriptorType::eStorageTexelBuffer,
        vk::DescriptorType::eUniformBuffer, vk::DescriptorType::eStorageBuffer,
        vk::DescriptorType::eUniformBufferDynamic, vk::DescriptorType::eStorageBufferDynamic,
        vk::DescriptorType::eInputAttachment};
    size_t cases = 0;
    for (const auto type : types) for (const u32 count : {0u, 1u, 3u, 17u}) {
        Input input; input.Add(type, count, u32(cases + 1)); input.Finish();
        Recorder old, now;
        const auto legacy = Packing::CopyLegacy(old, input.writes);
        const auto packed = Packing::Record(now, input.writes);
        Equal(input.writes, legacy); Equal(legacy, packed);
        ++cases;
    }
    Input scalar;
    scalar.Add(vk::DescriptorType::eStorageBuffer, 1, 12);
    scalar.Add(vk::DescriptorType::eSampledImage, 1, 13);
    scalar.Finish();
    for (auto& write : scalar.writes) write.dstArrayElement = 0;
    constexpr std::array scalar_types{
        vk::DescriptorType::eStorageBuffer, vk::DescriptorType::eSampledImage};
    Recorder<> templates;
    const auto allocate = [&](size_t bytes, size_t align) {
        return templates.AllocateRecordData(bytes, align);
    };
    const auto* payload = static_cast<const std::byte*>(
        Packing::PackTemplate(scalar.writes, scalar_types, allocate));
    assert(payload);
    vk::DescriptorBufferInfo result_buffer{};
    vk::DescriptorImageInfo result_image{};
    std::memcpy(&result_buffer, payload, sizeof(result_buffer));
    std::memcpy(&result_image, payload + Packing::TemplateStride, sizeof(result_image));
    assert(result_buffer == *scalar.writes[0].pBufferInfo);
    assert(result_image == *scalar.writes[1].pImageInfo);
    const auto size_before_fallback = templates.Chunk().Size();
    scalar.writes[1].descriptorCount = 2;
    assert(!Packing::PackTemplate(scalar.writes, scalar_types, allocate));
    scalar.writes[1].descriptorCount = 1;
    scalar.writes[1].dstBinding = 8;
    assert(!Packing::PackTemplate(scalar.writes, scalar_types, allocate));
    assert(templates.Chunk().Size() == size_before_fallback);

    // Mixed descriptors, count arrays, null pointers and even multiple ordinary
    // pointer fields are preserved, without relying on padding-byte equality.
    Input mixed;
    for (const auto type : types) mixed.Add(type, 5, u32(mixed.payloads.size() + 1));
    mixed.Add(vk::DescriptorType::eStorageBuffer, 4, 35, true);
    mixed.Finish();
    mixed.writes.push_back(vk::WriteDescriptorSet{.dstBinding = 123, .descriptorCount = 2});
    Recorder<> old, now;
    Equal(Packing::CopyLegacy(old, mixed.writes), Packing::Record(now, mixed.writes));

    bool allocated = false;
    const auto empty = Packing::Pack({}, [&](size_t, size_t) -> void* { allocated = true; return nullptr; });
    assert(empty.writes.empty() && empty.layout.bytes == 0 && !allocated);
    Packing::Layout overflow;
    assert(!overflow.Add(std::numeric_limits<size_t>::max(), 2, 1));
    assert(overflow.error == Packing::Error::SizeOverflow);
    Packing::Layout padding;
    padding.bytes = std::numeric_limits<size_t>::max() - 3;
    assert(!padding.Add(1, 8, 8));

    // Extension-chain fallback is unchanged. The bulk allocator must not touch
    // an unknown pNext or assume it owns its bytes.
    const vk::WriteDescriptorSetInlineUniformBlock extension{};
    mixed.writes[0].pNext = &extension;
    const auto unsupported = Packing::Pack(mixed.writes, [&](size_t, size_t) -> void* {
        allocated = true; return nullptr;
    });
    assert(unsupported.layout.error == Packing::Error::NextChain && !allocated);
    const auto fallbacks = BbStats::descriptor_pack_fallbacks.load();
    Recorder<> fallback;
    Equal(mixed.writes, Packing::Record(fallback, mixed.writes));
    assert(BbStats::descriptor_pack_fallbacks.load() - fallbacks == u64(BbStats::Enabled()));
    mixed.writes[0].pNext = nullptr;

    // All data and the consumer remain in the same real chunk. Consume AFTER
    // destroying the source, including near-full chunks and heap overflow.
    for (const u32 count : {1u, 17u, 9000u}) {
        Recorder<true> recorder;
        assert(recorder.Chunk().Allocate(RecordChunk::Capacity - 512, 8));
        u64 expected = 0, consumed = 0;
        {
            Input source; source.Add(vk::DescriptorType::eStorageImage, count, 83); source.Finish();
            expected = Digest(source.writes);
            const auto data = Packing::Record(recorder, source.writes);
            Equal(source.writes, data);
            assert(recorder.counts.allocations == 1 && recorder.counts.reserves == 1);
            assert(recorder.counts.overflow == u64(count == 9000));
            const auto begin = reinterpret_cast<uintptr_t>(data.data());
            const auto end = begin + Packing::Measure(source.writes).bytes;
            for (const auto& write : data) {
                assert(reinterpret_cast<uintptr_t>(write.pImageInfo) % alignof(vk::DescriptorImageInfo) == 0);
                assert(reinterpret_cast<uintptr_t>(write.pImageInfo) >= begin);
                assert(reinterpret_cast<uintptr_t>(write.pImageInfo + count) <= end);
            }
            recorder.Record([data, &consumed](vk::CommandBuffer) { consumed = Digest(data); });
        }
        recorder.Execute();
        assert(consumed == expected && recorder.current == 0);
        assert(recorder.Chunk().Size() == 0);
    }
    // Many independently owned consumers cross chunk boundaries and retire in
    // order; no pointee may refer to a recycled earlier chunk or guest array.
    Recorder<> chain;
    std::vector<u64> expected, consumed;
    for (u32 i = 0; i < 300; ++i) {
        Input source; source.Add(vk::DescriptorType::eUniformBuffer, 64, i + 1); source.Finish();
        expected.push_back(Digest(source.writes));
        const auto data = Packing::Record(chain, source.writes);
        chain.Record([data, &consumed](vk::CommandBuffer) { consumed.push_back(Digest(data)); });
    }
    assert(chain.current > 0);
    chain.Execute();
    assert(consumed == expected);

    Recorder<> direct;
    direct.deferred = false;
    const auto identity = direct.RecordData(std::span<const vk::WriteDescriptorSet>{mixed.writes});
    assert(identity.data() == mixed.writes.data() && direct.Chunk().Size() == 0);
    std::fprintf(stderr, "PASS: %zu type/count cases, mixed/null/zero arrays, pNext fallback, "
        "overflow arithmetic, alignment, source destruction and 300 ordered real-chunk consumers; stats=%d\n",
        cases, int(BbStats::Enabled()));
}

// Commands consume real data only to verify retention. Execute happens outside
// timing and never calls Vulkan. There is no stand-in driver delay/work.
u64 consumed_checksum = 0;
template <bool packed, bool observe>
void Enqueue(Recorder<observe>& recorder, const Input& input, const Shader::PushData& push) {
    const vk::PipelineLayout layout = HandleValue<vk::PipelineLayout>(0x1000);
    const vk::ShaderStageFlags flags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
    recorder.Record([layout, flags, push](vk::CommandBuffer) {
        consumed_checksum += HandleBits(layout) + u64(static_cast<VkShaderStageFlags>(flags)) +
            push.ud_regs[0] + push.scene_size;
    });
    const auto writes = packed ? Packing::Record(recorder, input.writes)
                               : Packing::CopyLegacy(recorder, input.writes);
    const auto bind_point = vk::PipelineBindPoint::eGraphics;
    recorder.Record([layout, bind_point, writes](vk::CommandBuffer) {
        consumed_checksum += Digest(writes) + HandleBits(layout) + u64(bind_point);
    });
}

double ClockMs(clockid_t id) {
    timespec time{};
    if (clock_gettime(id, &time)) std::abort();
    return double(time.tv_sec) * 1000 + double(time.tv_nsec) / 1e6;
}
double P99(std::vector<double> values) {
    std::ranges::sort(values);
    return values[size_t(std::ceil(0.99 * values.size())) - 1];
}
struct Config { u32 bindings = 2000, buffers = 2, images = 3, samplers = 1,
    count = 1, frames = 32, repeats = 4, sources = 32; };
struct Trial { double cpu; u64 checksum; };

template <bool packed>
Trial Run(const Config& config, const std::vector<Input>& inputs, u32 pair, u32 slot) {
    Recorder<> recorder;
    Shader::PushData push{};
    push.ud_regs[0] = 73;
    const auto fill = [&] {
        for (u32 i = 0; i < config.bindings; ++i) Enqueue<packed>(recorder, inputs[i % inputs.size()], push);
    };
    fill(); recorder.Execute(); // same untimed warmup, including chunk allocation
    consumed_checksum = 0;
    const auto calls_before = BbStats::descriptor_deferred_calls.load();
    const auto bytes_before = BbStats::descriptor_deferred_bytes.load();
    std::vector<double> cpu, wall;
    cpu.reserve(config.frames); wall.reserve(config.frames);
    for (u32 frame = 0; frame < config.frames; ++frame) {
        const double w0 = ClockMs(CLOCK_MONOTONIC), c0 = ClockMs(CLOCK_PROCESS_CPUTIME_ID);
        fill();
        cpu.push_back(ClockMs(CLOCK_PROCESS_CPUTIME_ID) - c0);
        wall.push_back(ClockMs(CLOCK_MONOTONIC) - w0);
        recorder.Execute(); // checksum, virtual command execution/freeing outside timer
    }
    const double mean = std::accumulate(cpu.begin(), cpu.end(), 0.0) / cpu.size();
    const u64 calls = BbStats::descriptor_deferred_calls.load() - calls_before;
    const u64 bytes = BbStats::descriptor_deferred_bytes.load() - bytes_before;
    assert(calls == (packed && BbStats::Enabled() ? u64(config.bindings) * config.frames : 0));
    std::printf("{\"kind\":\"trial\",\"policy\":\"%s\",\"pair\":%u,\"slot\":%u,"
        "\"cpu_ms_per_batch\":%.9f,\"cpu_p99_batch_ms\":%.9f,\"wall_p99_batch_ms\":%.9f,"
        "\"chunks\":%zu,\"new_counter_calls\":%llu,\"new_counter_bytes\":%llu,\"checksum\":%llu}\n",
        packed ? "packed" : "legacy", pair, slot, mean, P99(cpu), P99(wall), recorder.chunks.size(),
        (unsigned long long)calls, (unsigned long long)bytes, (unsigned long long)consumed_checksum);
    return {mean, consumed_checksum};
}

void Benchmark(const Config& config) {
    std::vector<Input> inputs;
    for (u32 source = 0; source < config.sources; ++source) {
        Input input;
        for (u32 i = 0; i < config.buffers; ++i) input.Add(vk::DescriptorType::eStorageBuffer, config.count, source * 64 + i);
        for (u32 i = 0; i < config.images; ++i) input.Add(vk::DescriptorType::eSampledImage, config.count, source * 64 + 16 + i);
        for (u32 i = 0; i < config.samplers; ++i) input.Add(vk::DescriptorType::eSampler, config.count, source * 64 + 32 + i);
        input.Finish(); inputs.push_back(std::move(input));
    }
    Recorder<true> old, now;
    Shader::PushData push{};
    Enqueue<false>(old, inputs[0], push); Enqueue<true>(now, inputs[0], push);
    old.Execute(); now.Execute();
    std::printf("{\"kind\":\"config\",\"bindings\":%u,\"buffers\":%u,\"images\":%u,\"samplers\":%u,"
        "\"descriptor_count\":%u,\"frames\":%u,\"abba_pairs\":%u,\"source_variants\":%u,\"stats\":%s,"
        "\"legacy_reserves_per_bind\":%llu,\"packed_reserves_per_bind\":%llu,"
        "\"legacy_allocations_per_bind\":%llu,\"packed_allocations_per_bind\":%llu,"
        "\"legacy_copied_bytes_per_bind\":%llu,\"packed_bytes_per_bind\":%llu,"
        "\"write_size\":%zu,\"image_info_size\":%zu,\"buffer_info_size\":%zu}\n",
        config.bindings, config.buffers, config.images, config.samplers, config.count, config.frames,
        config.repeats, config.sources, BbStats::Enabled() ? "true" : "false",
        (unsigned long long)old.counts.reserves, (unsigned long long)now.counts.reserves,
        (unsigned long long)old.counts.allocations, (unsigned long long)now.counts.allocations,
        (unsigned long long)old.counts.bytes, (unsigned long long)now.counts.bytes,
        sizeof(vk::WriteDescriptorSet), sizeof(vk::DescriptorImageInfo), sizeof(vk::DescriptorBufferInfo));
    std::fprintf(stderr, "SCOPE: deferred descriptor recording CPU only; real packing and RecordChunk, "
        "pool front end without Vulkan scheduler threads. Push-data and consumer closure construction timed; "
        "consumption/checksum outside timer. No vkCmd/vkUpdate cost. Profiles/type mix are CLI assumptions, "
        "not capture replay. New diagnostics included when BB_FRAME_STATS=1.\n");
    for (u32 pair = 0; pair < config.repeats; ++pair) {
        const auto a1 = Run<false>(config, inputs, pair, 0);
        const auto b1 = Run<true>(config, inputs, pair, 1);
        const auto b2 = Run<true>(config, inputs, pair, 2);
        const auto a2 = Run<false>(config, inputs, pair, 3);
        assert(a1.checksum == b1.checksum && a1.checksum == b2.checksum && a1.checksum == a2.checksum);
        std::printf("{\"kind\":\"pair\",\"pair\":%u,\"old_cpu_ms_per_batch\":%.9f,"
            "\"new_cpu_ms_per_batch\":%.9f,\"delta_pct\":%.6f}\n", pair,
            (a1.cpu + a2.cpu) / 2, (b1.cpu + b2.cpu) / 2,
            100 * ((b1.cpu + b2.cpu) / (a1.cpu + a2.cpu) - 1));
    }
}

u32 Number(const char* text, u32 max) {
    errno = 0; char* end = nullptr;
    const auto value = std::strtoul(text, &end, 10);
    if (errno || end == text || *end || value > max || text[0] == '-') throw std::string("invalid integer");
    return u32(value);
}
int main(int argc, char** argv) {
    // The frame-ready timeline is the second wait when acquiring a display
    // image. Both a transfer blit and a rotation shader consume it before
    // color output. Sparse waits must not overrun a two-entry stage array.
    {
        Vulkan::SubmitInfo submit;
        constexpr auto stages = Vulkan::SubmitInfo::WaitStages();
        static_assert(stages.size() == submit.wait_semas.size());
        static_assert(stages[1] == vk::PipelineStageFlagBits::eAllCommands);
        assert(!submit.num_wait_semas && !submit.num_signal_semas);
        for (unsigned i = 0; i < stages.size(); ++i) {
            submit.AddWait(vk::Semaphore{}, i + 1);
            assert(stages[i] == vk::PipelineStageFlagBits::eAllCommands);
            assert(submit.wait_ticks[i] == i + 1);
        }
        assert(submit.num_wait_semas == stages.size());
    }
    try {
        Config config; bool benchmark = false;
        for (int arg = 1; arg < argc; ++arg) {
            const std::string_view option = argv[arg];
            if (option == "--benchmark") { benchmark = true; continue; }
            if (option == "--help") {
                std::puts("No args: correctness only. --benchmark --bindings N --buffers N --images N "
                    "--samplers N --count N --frames N --repeats N (ABBA pairs) --sources N. "
                    "BB_FRAME_STATS=1 includes production diagnostics.");
                return 0;
            }
            if (arg + 1 == argc) throw std::string("missing argument");
            const char* value = argv[++arg];
            if (option == "--bindings") config.bindings = Number(value, 100000);
            else if (option == "--buffers") config.buffers = Number(value, 128);
            else if (option == "--images") config.images = Number(value, 128);
            else if (option == "--samplers") config.samplers = Number(value, 128);
            else if (option == "--count") config.count = Number(value, 4096);
            else if (option == "--frames") config.frames = Number(value, 2048);
            else if (option == "--repeats") config.repeats = Number(value, 16);
            else if (option == "--sources") config.sources = Number(value, 128);
            else throw std::string("unknown option");
        }
        if (!config.bindings || !(config.buffers + config.images + config.samplers) || !config.count ||
            !config.frames || !config.repeats || !config.sources) throw std::string("zero workload");
        const u64 packet_bound = u64(config.buffers + config.images + config.samplers) *
            (sizeof(vk::WriteDescriptorSet) + u64(config.count) * sizeof(vk::DescriptorImageInfo)) + 512;
        if (packet_bound * config.bindings > 256ull * 1024 * 1024 ||
            packet_bound * config.sources > 128ull * 1024 * 1024)
            throw std::string("workload exceeds standalone test memory budget");
        Correctness();
        if (benchmark) Benchmark(config);
        return 0;
    } catch (const std::string& error) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 2;
    }
}
