// SPDX-License-Identifier: GPL-2.0-or-later

// Synthetic CPU benchmark of the production register replay helpers, not a
// renderer or a capture replay. All workload sizes are supplied by the caller.
// Defining PM4_BENCH_BASELINE_HEADER uses an independently preserved reference
// exposing Baseline::ApplyGraphicsRegisterPacket(regs, packet, hash, dirty).
// Otherwise the reference is the current checksum-tracking helper.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

#include "video_core/amdgpu/pm4_registers.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"

#ifdef PM4_BENCH_BASELINE_HEADER
#include PM4_BENCH_BASELINE_HEADER
#endif

namespace {
using namespace AmdGpu;
constexpr u64 InitialChecksum = 0x123456789abcdef0ULL;

struct Options {
    bool candidate = false;
    u32 draws = 512;
    u32 words_per_draw = 64;
    u32 words_per_packet = 32;
    u32 iterations = 32;
    u32 warmup = 2;
    u32 seed = 1;
    bool record_batches = false;
};

u32 ParseNumber(const char* value) {
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    if (!*value || *value == '-' || *end || parsed > UINT32_MAX) {
        throw std::runtime_error("invalid unsigned argument");
    }
    return static_cast<u32>(parsed);
}

Options Parse(int argc, char** argv) {
    Options out;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (i + 1 == argc) {
            throw std::runtime_error("each option requires a value");
        }
        const char* value = argv[++i];
        if (key == "--mode") {
            if (std::string_view(value) != "baseline" && std::string_view(value) != "candidate") {
                throw std::runtime_error("mode must be baseline or candidate");
            }
            out.candidate = std::string_view(value) == "candidate";
        } else if (key == "--draws") {
            out.draws = ParseNumber(value);
        } else if (key == "--words-per-draw") {
            out.words_per_draw = ParseNumber(value);
        } else if (key == "--words-per-packet") {
            out.words_per_packet = ParseNumber(value);
        } else if (key == "--iterations") {
            out.iterations = ParseNumber(value);
        } else if (key == "--warmup") {
            out.warmup = ParseNumber(value);
        } else if (key == "--seed") {
            out.seed = ParseNumber(value);
        } else if (key == "--batch-samples") {
            const u32 enabled = ParseNumber(value);
            if (enabled > 1) {
                throw std::runtime_error("batch-samples must be zero or one");
            }
            out.record_batches = enabled != 0;
        } else {
            throw std::runtime_error("unknown option");
        }
    }
    if (!out.draws || out.draws > 100000 || !out.words_per_packet || out.words_per_packet > 128 ||
        out.words_per_draw > 16384 || !out.iterations || out.iterations > 100000 ||
        out.warmup > 10000 || u64{out.draws} * (out.words_per_draw + 6) > 16000000) {
        throw std::runtime_error("workload exceeds benchmark bounds");
    }
    return out;
}

u32 RandomWord(u32& state) {
    state = state * 1664525u + 1013904223u;
    return state;
}

u32 Header(PM4ItOpcode opcode, u32 body_words) {
    return PM4Type3Header{opcode, body_words - 1}.raw;
}

// The cyclic packet mix and write lengths are sensitivity inputs. They are not
// inferred from aggregate draw, memcpy, or recorder statistics.
std::vector<u32> MakeCommands(const Options& opt) {
    std::vector<u32> commands;
    commands.reserve(size_t{opt.draws} * (opt.words_per_draw +
                     2 * ((opt.words_per_draw + opt.words_per_packet - 1) /
                          opt.words_per_packet) + 6));
    u32 seed = opt.seed;
    u32 packet_index = 0;
    for (u32 draw = 0; draw < opt.draws; ++draw) {
        for (u32 done = 0; done < opt.words_per_draw;) {
            const u32 words = std::min(opt.words_per_packet, opt.words_per_draw - done);
            const u32 offset = (packet_index * 17u) % (256u - words + 1u);
            switch (packet_index++ % 4) {
            case 0:
                commands.push_back(Header(PM4ItOpcode::SetContextReg, words + 1));
                commands.push_back(offset);
                break;
            case 1:
                commands.push_back(Header(PM4ItOpcode::SetShReg, words + 1));
                commands.push_back(offset); // Entirely below the compute-only range.
                break;
            case 2:
                commands.push_back(Header(PM4ItOpcode::SetUconfigReg, words + 1));
                commands.push_back(offset);
                break;
            default:
                commands.push_back(((words - 1) << 16) | (0x1000u + offset));
                break;
            }
            for (u32 i = 0; i < words; ++i) {
                commands.push_back(RandomWord(seed));
            }
            done += words;
        }
        // Exercise all direct-draw register effects. No draw is executed.
        switch (draw % 3) {
        case 0:
            commands.insert(commands.end(), {Header(PM4ItOpcode::DrawIndexAuto, 2),
                                             3u + draw % 997u, 2u});
            break;
        case 1:
            commands.insert(commands.end(), {Header(PM4ItOpcode::DrawIndex2, 5),
                                             4096u, draw * 256u, 1u, 3u + draw % 997u, 0u});
            break;
        default:
            commands.insert(commands.end(), {Header(PM4ItOpcode::DrawIndexOffset2, 4),
                                             4096u, draw % 64u, 3u + draw % 997u, 0u});
            break;
        }
    }
    return commands;
}

bool IsDraw(std::span<const u32> packet) {
    if (packet.front() >> 30 != 3) {
        return false;
    }
    switch (static_cast<PM4ItOpcode>((packet.front() >> 8) & 0xff)) {
    case PM4ItOpcode::DrawIndex2:
    case PM4ItOpcode::DrawIndexOffset2:
    case PM4ItOpcode::DrawIndexAuto:
        return true;
    default:
        return false;
    }
}

template <typename F>
void Walk(std::span<const u32> commands, F&& func) {
    while (!commands.empty()) {
        const auto packet = ReadPm4Packet(commands);
        if (packet.empty()) {
            throw std::runtime_error("invalid synthetic packet stream");
        }
        if (packet.front() >> 30 != 2) {
            func(packet);
        }
        if (IsPm4IndirectChain(packet)) {
            break;
        }
        commands = commands.subspan(packet.size());
    }
}

bool ApplyReference(Regs& regs, std::span<const u32> packet, u64& checksum, RegDirty* dirty) {
#ifdef PM4_BENCH_BASELINE_HEADER
    return Baseline::ApplyGraphicsRegisterPacket(regs, packet, checksum, dirty);
#else
    return ApplyGraphicsRegisterPacket<true>(regs, packet, checksum, dirty);
#endif
}

struct State {
    std::unique_ptr<Regs> scanner = std::make_unique<Regs>();
    std::unique_ptr<Regs> worker = std::make_unique<Regs>();
    RegDirty dirty;
    RegDelta delta;
    const u32 draw_count;
    std::unique_ptr<Vulkan::PreparedDraw[]> draws;
    std::atomic<bool> scanned{false};
    u64 scanner_checksum = 0;
    u64 worker_checksum = 0;
    u32 scanner_draws = 0;
    u32 worker_draws = 0;

    explicit State(u32 count) : draw_count(count) {}
};

template <bool Candidate>
void Replay(std::span<const u32> commands, State& state) {
    // Both paths include the real PreparedDraw stride, value initialization,
    // allocation, scanned publication, and Ready publication. Shader selection
    // and resource preparation are absent: the common payload is empty, with
    // zero stages and invalid vertex inputs. No Vulkan work is manufactured.
    state.draws = std::make_unique<Vulkan::PreparedDraw[]>(state.draw_count);
    state.scanned.store(false, std::memory_order_relaxed);
    // Both paths also include real register initialization and delta capture. The
    // scanner and worker run sequentially to measure aggregate CPU work only;
    // this does not reproduce scheduling, submission interleaving, or fallback.
    state.scanner->SetDefaults();
    state.worker->SetDefaults();
    state.dirty.Clear();
    state.scanner_checksum = state.worker_checksum = InitialChecksum;
    state.scanner_draws = state.worker_draws = 0;
    Walk(commands, [&](auto packet) {
        const bool ok = [&] {
            if constexpr (Candidate) {
                return ApplyGraphicsRegisterPacket<true>(*state.scanner, packet,
                                                         state.scanner_checksum, &state.dirty);
            } else {
                return ApplyReference(*state.scanner, packet, state.scanner_checksum, &state.dirty);
            }
        }();
        if (!ok) {
            throw std::runtime_error("scanner replay rejected packet");
        }
        if (IsDraw(packet)) {
            if constexpr (Candidate) {
                state.draws[state.scanner_draws].reg_checksum = state.scanner_checksum;
            }
            ++state.scanner_draws;
        }
    });
    state.delta.Capture(*state.scanner, state.dirty);
    state.scanned.store(true, std::memory_order_release);
    if (!state.scanned.load(std::memory_order_acquire)) {
        throw std::runtime_error("submission was not published");
    }
    Walk(commands, [&](auto packet) {
        const bool ok = [&] {
            if constexpr (Candidate) {
                return ApplyGraphicsRegisterPacket<false>(*state.worker, packet,
                                                          state.worker_checksum);
            } else {
                return ApplyReference(*state.worker, packet, state.worker_checksum, nullptr);
            }
        }();
        if (!ok) {
            throw std::runtime_error("worker replay rejected packet");
        }
        if (IsDraw(packet)) {
            auto& draw = state.draws[state.worker_draws];
            if constexpr (!Candidate) {
                draw.reg_checksum = state.worker_checksum;
            }
            draw.state.store(Vulkan::PreparedDraw::Ready, std::memory_order_release);
            ++state.worker_draws;
        }
    });
    // Preserve the observable output of every iteration without adding a fake
    // shader/Vulkan workload or hashing the complete register file in the timer.
    asm volatile("" : : "g"(state.scanner.get()), "g"(state.worker.get()),
                 "g"(state.draws.get()) : "memory");
}

u64 Fingerprint(std::span<const u32> words) {
    return HashGraphicsRegisterPacket(InitialChecksum, words.data(), static_cast<u32>(words.size()));
}

void Check(const State& expected, const State& actual, bool candidate, u32 draws) {
    if (actual.scanner_draws != draws || actual.worker_draws != draws ||
        expected.scanner_checksum != actual.scanner_checksum ||
        expected.scanner->reg_array != actual.scanner->reg_array ||
        expected.worker->reg_array != actual.worker->reg_array ||
        actual.scanner->reg_array != actual.worker->reg_array ||
        expected.delta.reset != actual.delta.reset || expected.delta.blocks != actual.delta.blocks ||
        expected.delta.words != actual.delta.words ||
        actual.worker_checksum != (candidate ? InitialChecksum : actual.scanner_checksum)) {
        throw std::runtime_error("reference, stamps, delta, registers, or checksum differ");
    }
    for (u32 i = 0; i < draws; ++i) {
        const auto& draw = actual.draws[i];
        const auto& reference = expected.draws[i];
        if (draw.state.load(std::memory_order_acquire) != Vulkan::PreparedDraw::Ready ||
            reference.state.load(std::memory_order_acquire) != Vulkan::PreparedDraw::Ready ||
            draw.reg_checksum != reference.reg_checksum || draw.num_stages != 0 ||
            draw.vertex.valid || draw.vertex.count != 0 || draw.vertex.num_ranges != 0) {
            throw std::runtime_error("published draw stamp or initialized payload differs");
        }
        for (const auto& stage : draw.stages) {
            if (stage.program || stage.flat || stage.image_sharps || stage.image_hashes ||
                stage.sampler_sharps || stage.buffer_sharps || stage.num_images ||
                stage.num_samplers || stage.num_buffers || stage.flat_size) {
                throw std::runtime_error("empty PreparedDraw was not initialized");
            }
        }
    }
}

double ProcessSeconds() {
    timespec now{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now)) {
        throw std::runtime_error("process CPU clock unavailable");
    }
    return static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) * 1e-9;
}
} // namespace

int main(int argc, char** argv) {
    try {
        const Options opt = Parse(argc, argv);
        const auto commands = MakeCommands(opt);
        State reference(opt.draws);
        State state(opt.draws);
        Replay<false>(commands, reference);
        Replay<true>(commands, state);
        Check(reference, state, true, opt.draws);
        const auto replay = opt.candidate ? Replay<true> : Replay<false>;
        for (u32 i = 0; i < opt.warmup; ++i) {
            replay(commands, state);
        }
        std::vector<double> batch_cpu_ms(opt.record_batches ? opt.iterations : 0);
        std::vector<double> batch_wall_ms(opt.record_batches ? opt.iterations : 0);
        const auto wall_start = std::chrono::steady_clock::now();
        const double cpu_start = ProcessSeconds();
        for (u32 i = 0; i < opt.iterations; ++i) {
            if (opt.record_batches) {
                const auto batch_wall_start = std::chrono::steady_clock::now();
                const double batch_cpu_start = ProcessSeconds();
                replay(commands, state);
                batch_cpu_ms[i] = (ProcessSeconds() - batch_cpu_start) * 1000.0;
                batch_wall_ms[i] = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - batch_wall_start).count();
            } else {
                replay(commands, state);
            }
        }
        const double cpu_ms = (ProcessSeconds() - cpu_start) * 1000.0;
        const double wall_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - wall_start).count();
        Check(reference, state, opt.candidate, opt.draws);
        u64 stamp_fingerprint = InitialChecksum;
        for (u32 i = 0; i < opt.draws; ++i) {
            const u64 stamp = state.draws[i].reg_checksum;
            const u32 halves[]{static_cast<u32>(stamp), static_cast<u32>(stamp >> 32)};
            stamp_fingerprint = HashGraphicsRegisterPacket(stamp_fingerprint, halves, 2);
        }
        size_t packets = 0;
        Walk(commands, [&](auto) { ++packets; });
#ifdef PM4_BENCH_BASELINE_HEADER
        constexpr const char* baseline_source = "provided_reference";
#else
        constexpr const char* baseline_source = "same_helper_track_checksum";
#endif
        std::printf("{\"mode\":\"%s\",\"baseline_source\":\"%s\","
                    "\"model\":\"serial_scanner_plus_one_worker_real_prepared_draw\","
                    "\"payload\":\"value_initialized_empty_stages_and_vertex\","
                    "\"packet_mix\":\"synthetic_cyclic_context_sh_uconfig_type0_and_three_draw_types\","
                    "\"draws_per_batch\":%u,\"register_values_per_draw\":%u,"
                    "\"max_values_per_register_packet\":%u,\"iterations\":%u,\"warmup\":%u,"
                    "\"seed\":%u,\"command_words_per_batch\":%zu,\"packets_per_pass\":%zu,"
                    "\"applied_packets_per_batch\":%zu,\"hashed_words_per_batch\":%zu,"
                    "\"stamp_stores_per_batch\":%u,\"ready_release_stores_per_batch\":%u,"
                    "\"prepared_draw_bytes\":%zu,\"prepared_array_bytes_per_batch\":%zu,"
                    "\"delta_blocks_per_batch\":%zu,"
                    "\"delta_bytes_per_batch\":%zu,\"final_hash\":\"%016llx\","
                    "\"register_fingerprint\":\"%016llx\",\"stamp_fingerprint\":\"%016llx\","
                    "\"equivalence\":true,\"process_cpu_ms\":%.9f,\"wall_ms\":%.9f,"
                    "\"cpu_ms_per_batch\":%.9f,\"wall_ms_per_batch\":%.9f",
                    opt.candidate ? "candidate" : "baseline", baseline_source, opt.draws,
                    opt.words_per_draw, opt.words_per_packet, opt.iterations, opt.warmup, opt.seed,
                    commands.size(), packets, 2 * packets,
                    commands.size() * (opt.candidate ? 1u : 2u), opt.draws, opt.draws,
                    sizeof(Vulkan::PreparedDraw), opt.draws * sizeof(Vulkan::PreparedDraw),
                    state.delta.blocks.size(), state.delta.words.size() * sizeof(u32),
                    static_cast<unsigned long long>(state.scanner_checksum),
                    static_cast<unsigned long long>(Fingerprint(state.scanner->reg_array)),
                    static_cast<unsigned long long>(stamp_fingerprint), cpu_ms, wall_ms,
                    cpu_ms / opt.iterations, wall_ms / opt.iterations);
        if (opt.record_batches) {
            std::printf(",\"batch_cpu_ms\":[");
            for (size_t i = 0; i < batch_cpu_ms.size(); ++i) {
                std::printf("%s%.9f", i ? "," : "", batch_cpu_ms[i]);
            }
            std::printf("],\"batch_wall_ms\":[");
            for (size_t i = 0; i < batch_wall_ms.size(); ++i) {
                std::printf("%s%.9f", i ? "," : "", batch_wall_ms[i]);
            }
            std::printf("]");
        }
        std::printf("}\n");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "PM4 replay benchmark: %s\n", error.what());
        return 1;
    }
}
