// SPDX-License-Identifier: GPL-2.0-or-later
// Production packet walk, register replay, cancellation gates, arena and publication types.
// Callbacks expose phase selection; this does not construct Vulkan pipelines or time them.

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>

#include "video_core/amdgpu/pm4_registers.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/elden_work_reduction.h"

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }

namespace {
using namespace AmdGpu;
using namespace Vulkan;
using namespace Vulkan::DrawPrep;
u64 checks = 0;

void SameRegs(const Regs& left, const Regs& right) {
    assert(left.reg_array == right.reg_array);
    ++checks;
}

u32 Header(PM4ItOpcode opcode, u32 payload_words) {
    assert(payload_words > 0);
    return 0xc0000000u | ((payload_words - 1) << 16) | (static_cast<u32>(opcode) << 8);
}

void Packet(std::vector<u32>& out, PM4ItOpcode opcode, std::initializer_list<u32> words) {
    out.push_back(Header(opcode, static_cast<u32>(words.size())));
    out.insert(out.end(), words);
}

std::vector<u32> Commands(u32 draws, u32 seed, bool reset) {
    std::vector<u32> out;
    if (reset) {
        Packet(out, PM4ItOpcode::ClearState, {0});
    }
    for (u32 i = 0; i < draws; ++i) {
        // Padding, type-0 register writes, user data and all three direct draw kinds.
        out.insert(out.end(), {0x80000000, 0x00000008, seed + i});
        Packet(out, PM4ItOpcode::SetContextReg, {0x100, seed ^ i, i + 11});
        Packet(out, PM4ItOpcode::SetShReg, {0x0c, seed + i * 13, seed ^ (i * 29)});
        Packet(out, PM4ItOpcode::NumInstances, {1 + (i % 4)});
        switch (i % 3) {
        case 0:
            Packet(out, PM4ItOpcode::DrawIndex2, {i + 100, 0x2000 + i * 8, 0, i + 3, 0});
            break;
        case 1:
            Packet(out, PM4ItOpcode::DrawIndexOffset2, {i + 120, i * 2, i + 5, 0});
            break;
        default:
            Packet(out, PM4ItOpcode::DrawIndexAuto, {i + 7, 2});
            break;
        }
    }
    // The tail must still be replayed when every draw was stale.
    Packet(out, PM4ItOpcode::IndexBufferSize, {seed + 1000});
    Packet(out, PM4ItOpcode::SetUconfigReg, {0x10, seed + 2000});
    return out;
}

struct Scan {
    std::shared_ptr<DrawPreparation::Submission> submission;
    std::vector<Regs> at_draw;
    Regs final_regs{};
};

Scan ScanCommands(std::span<const u32> commands, const Regs& initial, u64 checksum) {
    Scan out;
    out.submission = std::make_shared<DrawPreparation::Submission>();
    auto& sub = *out.submission;
    sub.commands.assign(commands.begin(), commands.end());
    ForEachPacket(sub.commands, [&](auto, const PM4Header* header) {
        sub.num_draws += IsDirectDraw(header);
    });
    sub.draws = std::make_unique<PreparedDraw[]>(sub.num_draws);
    sub.start_checksum = checksum;
    out.final_regs = initial;
    RegDirty dirty;
    dirty.Clear();
    u32 ordinal = 0;
    ForEachPacket(sub.commands, [&](std::span<const u32> packet, const PM4Header* header) {
        assert(ApplyGraphicsRegisterPacket(out.final_regs, packet, checksum, &dirty));
        if (IsDirectDraw(header)) {
            assert(ordinal < sub.num_draws);
            sub.draws[ordinal++].reg_checksum = checksum;
            out.at_draw.push_back(out.final_regs);
        }
    });
    assert(ordinal == sub.num_draws);
    sub.end_checksum = checksum;
    sub.delta.Capture(out.final_regs, dirty);
    sub.scanned.store(true, std::memory_order_release);
    auto delta_regs = initial;
    sub.delta.Apply(delta_regs);
    SameRegs(delta_regs, out.final_regs);
    return out;
}

enum class Cancel { None, BeforeSelect, AfterSelect, AfterStage0, AfterStage1, AfterVertex };

void ReplayCase(u32 draw_count, u32 consumed, Cancel cancel, bool selection_failure) {
    Regs initial{};
    initial.SetDefaults();
    auto scan = ScanCommands(Commands(draw_count, 0x12340000 + draw_count, true), initial, 17);
    auto& sub = *scan.submission;
    sub.progress.ConsumeThrough(consumed);
    assert(sub.scanned.load(std::memory_order_acquire));
    auto regs = initial;
    u64 unhashed = 0x5a5a5a5a5a5a5a5aull;
    u64 legacy_checksum = sub.start_checksum;
    auto legacy_regs = initial;
    FlatArena arena;
    u32 ordinal = 0, selections = 0, stages = 0, vertices = 0, ready = 0, unavailable = 0;
    ForEachPacket(sub.commands, [&](std::span<const u32> packet, const PM4Header* header) {
        assert(ApplyGraphicsRegisterPacket<false>(regs, packet, unhashed));
        assert(ApplyGraphicsRegisterPacket(legacy_regs, packet, legacy_checksum));
        if (!IsDirectDraw(header)) {
            return;
        }
        SameRegs(regs, legacy_regs);
        SameRegs(regs, scan.at_draw[ordinal]);
        auto& draw = sub.draws[ordinal];
        const auto stamp = draw.reg_checksum;
        assert(stamp == legacy_checksum);
        const bool initially_needed = ordinal >= consumed;
        if (cancel == Cancel::BeforeSelect && initially_needed) {
            sub.progress.ConsumeThrough(ordinal + 1);
        }
        const auto result = PrepareIfNeeded(
            sub.progress, ordinal,
            [&]() -> std::optional<u32> {
                ++selections;
                if (cancel == Cancel::AfterSelect) {
                    sub.progress.ConsumeThrough(ordinal + 1);
                }
                if (selection_failure) {
                    return std::nullopt;
                }
                draw.num_stages = 3;
                return draw.num_stages;
            },
            [&](u32 index) {
                ++stages;
                const std::array<u32, 3> values{
                    regs.num_indices, regs.num_instances.num_instances, ordinal * 8 + index};
                draw.stages[index].flat = arena.AppendArray(values.data(), values.size());
                draw.stages[index].flat_size = static_cast<u32>(values.size());
                if ((cancel == Cancel::AfterStage0 && index == 0) ||
                    (cancel == Cancel::AfterStage1 && index == 1)) {
                    sub.progress.ConsumeThrough(ordinal + 1);
                }
            },
            [&] {
                ++vertices;
                draw.vertex.valid = true;
                if (cancel == Cancel::AfterVertex) {
                    sub.progress.ConsumeThrough(ordinal + 1);
                }
            });
        if (result == Result::Ready) {
            ++ready;
            draw.state.store(PreparedDraw::Ready, std::memory_order_release);
        } else if (result == Result::Unavailable) {
            ++unavailable;
            draw.state.store(PreparedDraw::Unavailable, std::memory_order_release);
        }
        assert(draw.reg_checksum == stamp);
        const bool selected = initially_needed && cancel != Cancel::BeforeSelect;
        const bool expect_ready = selected && !selection_failure &&
                                  (cancel == Cancel::None || cancel == Cancel::AfterVertex);
        const u32 expected_state = expect_ready ? PreparedDraw::Ready
                                   : selected && selection_failure ? PreparedDraw::Unavailable
                                                                   : PreparedDraw::Pending;
        assert(draw.state.load(std::memory_order_acquire) == expected_state);
        if (expect_ready) {
            assert(draw.vertex.valid);
            for (u32 index = 0; index < draw.num_stages; ++index) {
                const auto* values = draw.stages[index].flat;
                assert(draw.stages[index].flat_size == 3);
                assert(values[0] == scan.at_draw[ordinal].num_indices);
                assert(values[1] == scan.at_draw[ordinal].num_instances.num_instances);
                assert(values[2] == ordinal * 8 + index);
            }
        }
        ++ordinal;
    });
    const u32 eligible = draw_count - std::min(consumed, draw_count);
    const u32 expected_select = cancel == Cancel::BeforeSelect ? 0 : eligible;
    u32 stages_per_select = 3;
    if (selection_failure || cancel == Cancel::AfterSelect) {
        stages_per_select = 0;
    } else if (cancel == Cancel::AfterStage0) {
        stages_per_select = 1;
    } else if (cancel == Cancel::AfterStage1) {
        stages_per_select = 2;
    }
    assert(selections == expected_select && stages == expected_select * stages_per_select);
    assert(vertices == (selection_failure || stages_per_select != 3 ? 0 : expected_select));
    assert(ready == vertices && unavailable == (selection_failure ? expected_select : 0));
    assert(unhashed == 0x5a5a5a5a5a5a5a5aull);
    assert(legacy_checksum == sub.end_checksum && ordinal == sub.num_draws);
    SameRegs(regs, scan.final_regs);
    sub.flat_chunks = std::move(arena.chunks);

    // Full replay, including the tail after obsolete draws, equals a scanner-delta rebase.
    auto rebased = initial;
    sub.delta.Apply(rebased);
    auto next = ScanCommands(Commands(5, 0x67890000, false), rebased, sub.end_checksum);
    ForEachPacket(next.submission->commands, [&](std::span<const u32> packet, auto*) {
        assert(ApplyGraphicsRegisterPacket<false>(regs, packet, unhashed));
    });
    SameRegs(regs, next.final_regs);
}

void PacketWalkControls() {
    Regs initial{};
    initial.SetDefaults();
    auto stream = Commands(4, 73, false);
    const auto prefix = ScanCommands(stream, initial, 11);
    Packet(stream, PM4ItOpcode::IndirectBuffer, {0x1000, 0, 0x00100002});
    const auto ignored = Commands(7, 91, false);
    stream.insert(stream.end(), ignored.begin(), ignored.end());
    const auto chained = ScanCommands(stream, initial, 11);
    assert(chained.submission->num_draws == 4);
    assert(chained.submission->end_checksum == prefix.submission->end_checksum);
    SameRegs(chained.final_regs, prefix.final_regs);
    stream = Commands(4, 73, false);
    stream.push_back(Header(PM4ItOpcode::DrawIndex2, 5));
    stream.push_back(0); // A truncated direct packet cannot allocate/stamp another ordinal.
    const auto truncated = ScanCommands(stream, initial, 11);
    assert(truncated.submission->num_draws == 4);
    assert(truncated.submission->end_checksum == prefix.submission->end_checksum);
    SameRegs(truncated.final_regs, prefix.final_regs);
    Progress first, second;
    first.ConsumeThrough(5);
    assert(!first.IsNeeded(4) && first.IsNeeded(5) && second.IsNeeded(0));
    second.ConsumeThrough(9); // EndSubmission consumes all remaining ordinals.
    for (u32 i = 0; i < 9; ++i) {
        assert(!second.IsNeeded(i));
    }
}

void ArenaBounds() {
    FlatArena arena;
    const auto* empty = arena.AppendArray(static_cast<const u32*>(nullptr), 0);
    assert(empty == arena.chunks.front().get());
    std::fill_n(arena.chunks.front().get(), FlatArena::ChunkWords, 0xa5a5a5a5);
    const std::array<u8, 3> bytes{0x11, 0x22, 0x33};
    const auto* bytes_copy = arena.AppendArray(bytes.data(), bytes.size());
    const std::array<u64, 3> wide{0x123456789abcdef0ull, 0xfedcba9876543210ull, 7};
    const auto* wide_copy = arena.AppendArray(wide.data(), wide.size());
    assert(reinterpret_cast<uintptr_t>(wide_copy) % 8 == 0);
    assert(std::equal(wide.begin(), wide.end(), wide_copy));
    assert(std::equal(bytes.begin(), bytes.end(), bytes_copy));
    FlatArena generated;
    const auto* first = generated.GenerateArray<u64>(100, [](size_t i) { return 1000 + i; });
    generated.GenerateArray<u64>(FlatArena::ChunkWords, [](size_t i) { return i; });
    assert(first[0] == 1000 && first[99] == 1099);
    FlatArena exact;
    std::vector<u32> full(FlatArena::ChunkWords, 0x12345678);
    const auto* full_copy = exact.Append(full);
    assert(exact.used == FlatArena::ChunkWords && exact.chunks.size() == 1);
    const auto* end = exact.AppendArray(static_cast<const u8*>(nullptr), 0);
    assert(reinterpret_cast<const u32*>(end) == full_copy + full.size());
    assert(exact.chunks.size() == 1);
    exact.AppendArray(wide.data(), wide.size());
    assert(exact.chunks.size() == 2 && std::equal(full.begin(), full.end(), full_copy));
    FlatArena large;
    full.resize(FlatArena::ChunkWords + 3, 0x87654321);
    const auto* large_copy = large.Append(full);
    assert(large.chunks.size() == 1 && large.used == full.size());
    const auto* after_large = large.AppendArray(static_cast<const u8*>(nullptr), 0);
    assert(large.chunks.size() == 2);
    assert(after_large == reinterpret_cast<const u8*>(large.chunks.back().get()));
    assert(reinterpret_cast<uintptr_t>(after_large) % 8 == 0);
    auto keep_chunks = std::move(large.chunks);
    large = {};
    assert(std::equal(full.begin(), full.end(), large_copy));
    ++checks;
}

void ConcurrentCancellation() {
    for (const auto cancel : {Cancel::AfterSelect, Cancel::AfterStage0, Cancel::AfterStage1,
                             Cancel::AfterVertex}) {
        Progress progress;
        PreparedDraw draw;
        std::binary_semaphore reached{0}, resume{0};
        u32 stages = 0, vertices = 0;
        Result result = Result::Unavailable;
        const auto pause = [&] {
            reached.release();
            resume.acquire();
        };
        std::thread worker([&] {
            result = PrepareIfNeeded(
                progress, 0,
                [&]() -> std::optional<u32> {
                    if (cancel == Cancel::AfterSelect) {
                        pause();
                    }
                    return 2;
                },
                [&](u32 index) {
                    ++stages;
                    if ((cancel == Cancel::AfterStage0 && index == 0) ||
                        (cancel == Cancel::AfterStage1 && index == 1)) {
                        pause();
                    }
                },
                [&] {
                    ++vertices;
                    if (cancel == Cancel::AfterVertex) {
                        pause();
                    }
                });
            if (result == Result::Ready) {
                draw.state.store(PreparedDraw::Ready, std::memory_order_release);
            }
        });
        // A completed consumer decision, not NextDraw, advances progress. Synchronization
        // places that event at each phase boundary without artificial timed delays.
        reached.acquire();
        assert(draw.state.load(std::memory_order_acquire) == PreparedDraw::Pending);
        progress.ConsumeThrough(1);
        resume.release();
        worker.join();
        assert(stages == (cancel == Cancel::AfterSelect ? 0u
                         : cancel == Cancel::AfterStage0 ? 1u : 2u));
        assert(vertices == (cancel == Cancel::AfterVertex ? 1u : 0u));
        assert(result == (cancel == Cancel::AfterVertex ? Result::Ready : Result::Obsolete));
        assert(draw.state.load(std::memory_order_acquire) ==
               (cancel == Cancel::AfterVertex ? PreparedDraw::Ready : PreparedDraw::Pending));
        ++checks;
    }
    Progress progress;
    u32 vertices = 0;
    const auto result = PrepareIfNeeded(
        progress, 0, []() -> std::optional<u32> { return 0; },
        [](u32) { std::abort(); }, [&] { ++vertices; });
    assert(result == Result::Ready && vertices == 1);
}

void PublicationAndLifetime() {
    // The scanner alone writes stamps. scanned-acquire then Ready-release publishes both
    // scanner and worker data to a consumer that never examines a Pending payload.
    constexpr u32 Draws = 128;
    auto submission = std::make_shared<DrawPreparation::Submission>();
    submission->num_draws = Draws;
    submission->draws = std::make_unique<PreparedDraw[]>(Draws);
    std::weak_ptr<DrawPreparation::Submission> weak = submission;
    const auto* draws = submission->draws.get();
    std::shared_ptr<const void> keep = submission;
    std::thread scanner([submission] {
        for (u32 i = 0; i < Draws; ++i) {
            submission->draws[i].reg_checksum = 0x1234567800000000ull + i;
        }
        submission->scanned.store(true, std::memory_order_release);
        submission->scanned.notify_one();
    });
    std::thread worker([submission] {
        submission->scanned.wait(false, std::memory_order_acquire);
        FlatArena arena;
        for (u32 i = 0; i < Draws; ++i) {
            auto& draw = submission->draws[i];
            const auto result = PrepareIfNeeded(
                submission->progress, i,
                [&]() -> std::optional<u32> { draw.num_stages = 1; return 1; },
                [&](u32) {
                    std::array<u32, 257> flat{};
                    for (u32 j = 0; j < flat.size(); ++j) {
                        flat[j] = i * 1024 + j;
                    }
                    draw.stages[0].flat = arena.AppendArray(flat.data(), flat.size());
                    draw.stages[0].flat_size = static_cast<u32>(flat.size());
                },
                [&] { draw.vertex.valid = true; });
            assert(result == Result::Ready);
            draw.state.store(PreparedDraw::Ready, std::memory_order_release);
            draw.state.notify_one();
        }
        submission->flat_chunks = std::move(arena.chunks);
    });
    std::thread consumer([draws, keep] {
        (void)keep;
        for (u32 i = 0; i < Draws; ++i) {
            draws[i].state.wait(PreparedDraw::Pending, std::memory_order_acquire);
            assert(draws[i].state.load(std::memory_order_acquire) == PreparedDraw::Ready);
            assert(draws[i].reg_checksum == 0x1234567800000000ull + i);
            assert(draws[i].num_stages == 1 && draws[i].vertex.valid);
            for (u32 j = 0; j < draws[i].stages[0].flat_size; ++j) {
                assert(draws[i].stages[0].flat[j] == i * 1024 + j);
            }
        }
    });
    submission.reset();
    scanner.join();
    worker.join();
    consumer.join();
    assert(!weak.expired());
    // KeepCurrent's erased shared_ptr retains immutable Ready bytes after queue/worker exit.
    for (u32 i = 0; i < Draws; ++i) {
        assert(draws[i].stages[0].flat[256] == i * 1024 + 256);
    }
    keep.reset();
    assert(weak.expired());
    ++checks;
}
void SuffixReplayAndPayloadCache() {
    for (bool reset : {false, true}) {
        Regs initial{};
        initial.SetDefaults();
        auto scan = ScanCommands(Commands(33, 73, reset), initial, 11);
        for (u32 stop = 0; stop <= 33; ++stop) {
            auto regs = initial;
            u64 unhashed = 0;
            u32 ordinal = 0;
            const bool full = ForEachPacketWhile(scan.submission->commands,
                [&](std::span<const u32> packet, const PM4Header* header) {
                    if (IsDirectDraw(header) && ordinal >= stop) return false;
                    assert(ApplyGraphicsRegisterPacket<false>(regs, packet, unhashed));
                    ordinal += IsDirectDraw(header);
                    return true;
                });
            if (!full) scan.submission->delta.Apply(regs);
            SameRegs(regs, scan.final_regs);
        }
    }
    FlatArena arena;
    std::array<u32, 4> words{1, 2, 3, 4};
    PreparedStage key{};
    // Only an opaque identity: never dereferenced by the payload cache.
    alignas(Program) std::byte identity{};
    key.program = reinterpret_cast<const Program*>(&identity);
    key.hash = 13;
    key.hw_stage = Shader::HwStage::Vertex;
    key.pgm_base = 0x1000;
    key.flat = words.data();
    key.flat_size = words.size();
    EldenWork::StagePayloadCache<PreparedStage> cache;
    assert(!cache.Find(key));
    auto saved = key;
    saved.flat = arena.AppendArray(words.data(), words.size());
    AmdGpu::Buffer buffer{};
    saved.num_buffers = 1;
    saved.buffer_sharps = arena.AppendArray(&buffer, 1);
    cache.Store(saved);
    assert(cache.Find(key)->buffer_sharps == saved.buffer_sharps);
    ++words[2];
    assert(!cache.Find(key));
    --words[2];
    assert(cache.Find(key));
    cache.Clear();
    assert(!cache.Find(key));
    ++checks;
}
} // namespace

int main() {
    for (const u32 draws : {0u, 1u, 8u, 33u}) {
        for (const u32 consumed : {0u, draws / 2, draws}) {
            for (const auto cancel : {Cancel::None, Cancel::BeforeSelect, Cancel::AfterSelect,
                                     Cancel::AfterStage0, Cancel::AfterStage1,
                                     Cancel::AfterVertex}) {
                ReplayCase(draws, consumed, cancel, false);
                ReplayCase(draws, consumed, cancel, true);
            }
        }
    }
    PacketWalkControls();
    ArenaBounds();
    ConcurrentCancellation();
    PublicationAndLifetime();
    SuffixReplayAndPayloadCache();
    std::printf("draw preparation state: replay/cancellation/publication/arena PASS (%llu checks)\n",
                static_cast<unsigned long long>(checks));
}
