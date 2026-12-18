// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "video_core/amdgpu/pm4_registers.h"

// A private validation run can supply the unmodified release implementation.
// It is intentionally not a benchmark input or a second production path.
#ifdef PM4_REFERENCE_HEADER
#include PM4_REFERENCE_HEADER
#endif

namespace {
using namespace AmdGpu;

std::vector<u32> Packet(PM4ItOpcode opcode, std::initializer_list<u32> payload) {
    assert(payload.size() > 0);
    std::vector<u32> result{0xc0000000u | (u32(payload.size() - 1) << 16) |
                            (static_cast<u32>(opcode) << 8)};
    result.insert(result.end(), payload);
    return result;
}

struct Replay {
    Regs tracked{}, untracked{}, initial{};
#ifdef BB_ELDEN_PM4_SHORT
    Regs scanner{}, worker{};
    RegDirty scanner_dirty{};
    u64 scanner_hash = 0x123456789abcdef0ull;
#endif
    RegDirty tracked_dirty{}, untracked_dirty{};
    u64 checksum = 0x123456789abcdef0ull;
    u64 sentinel = 0xfedcba9876543210ull;
    u64 packets{};
#ifdef PM4_REFERENCE_HEADER
    Regs reference{};
    RegDirty reference_dirty{};
    u64 reference_checksum = checksum;
#endif

    Replay() {
        initial.SetDefaults();
        tracked = untracked = initial;
#ifdef BB_ELDEN_PM4_SHORT
        scanner = worker = initial;
#endif
#ifdef PM4_REFERENCE_HEADER
        reference = initial;
#endif
    }

    void Apply(std::span<const u32> packet, bool expected = true) {
        assert(ReadPm4Packet(packet).size() == packet.size());
        const bool a = ApplyGraphicsRegisterPacket<true>(tracked, packet, checksum, &tracked_dirty);
        const bool b = ApplyGraphicsRegisterPacket<false>(untracked, packet, sentinel,
                                                         &untracked_dirty);
        assert(a == expected && b == a);
#ifdef BB_ELDEN_PM4_SHORT
        RegisterStep step{};
        assert(ScanRegisterStep(scanner, packet, scanner_hash, &scanner_dirty, &step) == a);
        assert(scanner_hash == checksum && scanner.reg_array == tracked.reg_array);
        assert(scanner_dirty.reset == tracked_dirty.reset);
        assert(scanner_dirty.blocks.words == tracked_dirty.blocks.words);
        if (step.Prefix()) {
            assert(step.Words() == packet.size());
            step.Store(worker, packet.data());
        } else if (step.bits) {
            assert(step.Words() == packet.size());
            assert(ApplyGeneralRegisterPacket<false>(worker, packet, sentinel) == a);
        }
        assert(worker.reg_array == tracked.reg_array);
#endif
        assert(tracked.reg_array == untracked.reg_array);
        assert(tracked_dirty.reset == untracked_dirty.reset);
        assert(tracked_dirty.blocks.words == untracked_dirty.blocks.words);
        assert(sentinel == 0xfedcba9876543210ull);
#ifdef PM4_REFERENCE_HEADER
        const bool c = Baseline::ApplyGraphicsRegisterPacket(reference, packet, reference_checksum,
                                                             &reference_dirty);
        assert(c == a);
        assert(reference.reg_array == tracked.reg_array);
        assert(reference_checksum == checksum);
        assert(reference_dirty.reset == tracked_dirty.reset);
        assert(reference_dirty.blocks.words == tracked_dirty.blocks.words);
#endif
        ++packets;
    }

    void CheckDelta() const {
        RegDelta delta;
        delta.Capture(tracked, tracked_dirty);
        Regs reconstructed = initial;
        delta.Apply(reconstructed);
        assert(reconstructed.reg_array == tracked.reg_array);
    }
};
} // namespace

int main() {
    using namespace AmdGpu;
    Replay replay;
    replay.Apply(Packet(PM4ItOpcode::SetConfigReg, {8, 42, 84}));
    assert(replay.tracked.reg_array[Regs::ConfigRegWordOffset + 8] == 42);
    replay.Apply(Packet(PM4ItOpcode::SetContextReg, {31, 0x12345678, 0xabcdef}));
    assert(replay.tracked_dirty.blocks.test((Regs::ContextRegWordOffset + 31) / 32));
    assert(replay.tracked_dirty.blocks.test((Regs::ContextRegWordOffset + 32) / 32));
    replay.Apply(Packet(PM4ItOpcode::SetShReg, {0x4c, 0x89abcdef}));
    assert(replay.tracked.vs_program.user_data[0] == 0x89abcdef);
    replay.Apply(Packet(PM4ItOpcode::SetUconfigReg, {1, 31415}));
    assert(replay.tracked.reg_array[Regs::UconfigRegWordOffset + 1] == 31415);
    replay.Apply(std::array<u32, 3>{0x00010008, 11, 12});
    assert(replay.tracked.reg_array[8] == 11 && replay.tracked.reg_array[9] == 12);

    // Compute SH writes are hashed, but belong to cs_state, not the graphics Regs.
    const auto before_compute = replay.tracked.reg_array;
    const u64 before_compute_hash = replay.checksum;
    replay.Apply(Packet(PM4ItOpcode::SetShReg, {0x200, 0xa5a5a5a5, 0x1234}));
    assert(replay.tracked.reg_array == before_compute);
    assert(replay.checksum != before_compute_hash);

    replay.Apply(Packet(PM4ItOpcode::IndexType, {5}));
    assert(replay.tracked.index_buffer_type.raw == 5);
    replay.Apply(Packet(PM4ItOpcode::DrawIndex2, {4096, 0x12340000, 2, 72, 1}));
    assert(replay.tracked.num_indices == 72 && replay.tracked.max_index_size == 4096);
    assert(replay.tracked.index_base_address.base_addr_lo == 0x12340000);
    replay.Apply(Packet(PM4ItOpcode::DrawIndexOffset2, {2048, 16, 96, 3}));
    assert(replay.tracked.num_indices == 96 && replay.tracked.max_index_size == 2048);
    replay.Apply(Packet(PM4ItOpcode::DrawIndexAuto, {48, 2}));
    assert(replay.tracked.num_indices == 48 && replay.tracked.draw_initiator == 2);
    replay.Apply(Packet(PM4ItOpcode::NumInstances, {7}));
    assert(replay.tracked.num_instances.num_instances == 7);
    replay.Apply(Packet(PM4ItOpcode::IndexBase, {0x76540000, 3}));
    assert(replay.tracked.index_base_address.base_addr_lo == 0x76540000);
    assert(replay.tracked.index_base_address.base_addr_hi == 3);
    replay.Apply(Packet(PM4ItOpcode::IndexBufferSize, {512}));
    assert(replay.tracked.num_indices == 512);
    replay.Apply(Packet(PM4ItOpcode::EventWrite,
                        {static_cast<u32>(EventType::SoVgtStreamoutFlush)}));
    assert(replay.tracked.cp_strmout_cntl.offset_update_done == 1);
    const u64 before_ignored = replay.checksum;
    replay.Apply(Packet(PM4ItOpcode::EventWrite, {0}));
    replay.Apply(Packet(PM4ItOpcode::Nop, {0x12345678}));
    replay.Apply(std::array<u32, 1>{0x80000000});
    replay.Apply(std::array<u32, 1>{0xffff1000});
    assert(replay.checksum == before_ignored);
    replay.CheckDelta();

    // Rejected writes must preserve data, dirty blocks, and the running checksum.
    const auto before_invalid = replay.tracked.reg_array;
    const auto dirty_before_invalid = replay.tracked_dirty.blocks.words;
    const u64 before_invalid_hash = replay.checksum;
    replay.Apply(Packet(PM4ItOpcode::SetContextReg, {0}), false);
    replay.Apply(Packet(PM4ItOpcode::SetUconfigReg, {0xffff, 1}), false);
    replay.Apply(std::array<u32, 3>{0x0001cfff, 1, 2}, false);
    constexpr u32 cs_end = 0x200 + sizeof(ComputeProgram) / sizeof(u32);
    replay.Apply(Packet(PM4ItOpcode::SetShReg, {cs_end - 1, 1, 2}), false);
    assert(replay.tracked.reg_array == before_invalid);
    assert(replay.tracked_dirty.blocks.words == dirty_before_invalid);
    assert(replay.checksum == before_invalid_hash);
    assert(ReadPm4Packet(std::array<u32, 2>{0xc0012d00, 42}).empty());
    assert(ReadPm4Packet(std::array<u32, 1>{0x40000000}).empty());

    // ClearState invalidates earlier dirty history; the delta must reconstruct it.
    replay.Apply(Packet(PM4ItOpcode::ClearState, {0}));
    assert(replay.tracked.reg_array == replay.initial.reg_array);
    assert(replay.tracked_dirty.reset && !replay.tracked_dirty.blocks.any());
    replay.Apply(Packet(PM4ItOpcode::SetContextReg, {0x1b1, 123}));
    replay.CheckDelta();

    // Exercise boundaries and packet mixtures without guest memory or Vulkan mocks.
    u32 rng = 0x6a09e667;
    const auto random = [&] { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };
    constexpr std::array<PM4ItOpcode, 4> writes{PM4ItOpcode::SetConfigReg,
        PM4ItOpcode::SetContextReg, PM4ItOpcode::SetShReg, PM4ItOpcode::SetUconfigReg};
    for (u32 i = 0; i < 1024; ++i) {
        const u32 length = 1 + random() % 64;
        std::vector<u32> packet{0xc0000000u | (length << 16) |
            (static_cast<u32>(writes[i % writes.size()]) << 8), random() % 0x100};
        for (u32 j = 0; j < length; ++j) packet.push_back(random());
        replay.Apply(packet);
        replay.Apply(Packet(PM4ItOpcode::DrawIndexAuto, {random() % 4096, 2}));
        if (i % 127 == 0) {
            replay.CheckDelta();
            replay.Apply(Packet(PM4ItOpcode::ClearState, {0}));
        }
    }
    replay.CheckDelta();
    std::printf("pm4_registers: %llu packets, exact register/dirty/delta equivalence, stamp=%llu\n",
                static_cast<unsigned long long>(replay.packets),
                static_cast<unsigned long long>(replay.checksum));
}
