// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <span>

#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/pm4_stream.h"
#include "video_core/amdgpu/regs.h"

namespace AmdGpu {

// Apply the same graphics-register effects for the GPU, scanner, and workers.
// TrackChecksum=false is only for replaying the immutable submission already
// scanned and stamped by the scanner; GPU validation always tracks its own hash.
inline u64 HashGraphicsRegisterPacket(u64 checksum, const u32* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        checksum = (checksum ^ words[i]) * 0x9E3779B97F4A7C15ull;
        checksum ^= checksum >> 29;
    }
    return checksum;
}

template <bool TrackChecksum = true>
#if defined(BB_ELDEN_PM4_SHORT)
bool ApplyGeneralRegisterPacket(Regs& regs, std::span<const u32> packet, u64& checksum,
#else
bool ApplyGraphicsRegisterPacket(Regs& regs, std::span<const u32> packet, u64& checksum,
#endif
                                 RegDirty* dirty = nullptr, u32* replay_words = nullptr) {
    const auto* header = reinterpret_cast<const PM4Header*>(packet.data());
    const auto mark = [&](u32 word, u32 words) {
        if (dirty) {
            dirty->Mark(word, words);
        }
    };
    if (header->type == 0) {
        if (!WritePm4Type0Registers(regs.reg_array, packet)) {
            return false;
        }
        mark(Pm4Type0Base(packet.front()), packet.size() - 1);
        if constexpr (TrackChecksum) {
            checksum = HashGraphicsRegisterPacket(checksum, packet.data(), packet.size());
        }
        return true;
    }
    const u32 count = header->type3.NumWords();
    const auto write_regs = [&](u32 base) {
        if (count < 2) {
            return false;
        }
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        const u32 first = base + set_data->reg_offset;
        const u32 size = count - 1;
        if (first >= regs.reg_array.size() || size > regs.reg_array.size() - first) {
            return false;
        }
        std::memcpy(regs.reg_array.data() + first, packet.data() + 2, size * sizeof(u32));
        mark(first, size);
        return true;
    };
    const auto mark_field = [&](const auto& field) {
        if (dirty) {
            dirty->MarkField(regs, field);
        }
    };
    switch (header->type3.opcode) {
    case PM4ItOpcode::ClearState:
        regs.SetDefaults();
        if (dirty) {
            dirty->Clear();
            dirty->reset = true;
        }
        break;
    case PM4ItOpcode::SetConfigReg: {
        if (!write_regs(Regs::ConfigRegWordOffset)) {
            return false;
        }
        break;
    }
    case PM4ItOpcode::SetContextReg: {
        if (!write_regs(Regs::ContextRegWordOffset)) {
            return false;
        }
        break;
    }
    case PM4ItOpcode::SetShReg: {
        if (count < 2) {
            return false;
        }
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        // The compute program range goes to the queue's cs_state, not to regs.
        constexpr u32 cs_end = 0x200 + sizeof(ComputeProgram) / sizeof(u32);
        const u32 offset = set_data->reg_offset;
        if (offset >= 0x200 && offset < cs_end) {
            if (replay_words) *replay_words = 0; // hashed here, no graphics replay
            if (count - 1 > cs_end - offset) {
                return false;
            }
        } else if (!write_regs(Regs::ShRegWordOffset)) {
            return false;
        }
        break;
    }
    case PM4ItOpcode::SetUconfigReg: {
        if (!write_regs(Regs::UconfigRegWordOffset)) {
            return false;
        }
        break;
    }
    case PM4ItOpcode::IndexType:
        regs.index_buffer_type.raw = reinterpret_cast<const PM4CmdDrawIndexType*>(header)->raw;
        mark_field(regs.index_buffer_type);
        break;
    case PM4ItOpcode::DrawIndex2: {
        const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndex2*>(header);
        regs.max_index_size = draw_index->max_size;
        regs.index_base_address.base_addr_lo = draw_index->index_base_lo;
        regs.index_base_address.base_addr_hi = draw_index->index_base_hi;
        regs.num_indices = draw_index->index_count;
        mark_field(regs.max_index_size);
        mark_field(regs.index_base_address);
        mark_field(regs.num_indices);
        regs.draw_initiator = draw_index->draw_initiator;
        mark_field(regs.draw_initiator);
        break;
    }
    case PM4ItOpcode::DrawIndexOffset2: {
        const auto* draw_index_off = reinterpret_cast<const PM4CmdDrawIndexOffset2*>(header);
        regs.max_index_size = draw_index_off->max_size;
        regs.num_indices = draw_index_off->index_count;
        regs.draw_initiator = draw_index_off->draw_initiator;
        mark_field(regs.max_index_size);
        mark_field(regs.num_indices);
        mark_field(regs.draw_initiator);
        break;
    }
    case PM4ItOpcode::DrawIndexAuto: {
        const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndexAuto*>(header);
        mark_field(regs.num_indices);
        mark_field(regs.draw_initiator);
        regs.num_indices = draw_index->index_count;
        regs.draw_initiator = draw_index->draw_initiator;
        break;
    }
    case PM4ItOpcode::NumInstances:
        regs.num_instances.num_instances =
            reinterpret_cast<const PM4CmdDrawNumInstances*>(header)->num_instances;
        mark_field(regs.num_instances);
        break;
    case PM4ItOpcode::IndexBase: {
        const auto* index_base = reinterpret_cast<const PM4CmdDrawIndexBase*>(header);
        regs.index_base_address.base_addr_lo = index_base->addr_lo;
        regs.index_base_address.base_addr_hi = index_base->addr_hi;
        mark_field(regs.index_base_address);
        break;
    }
    case PM4ItOpcode::IndexBufferSize:
        regs.num_indices = reinterpret_cast<const PM4CmdDrawIndexBufferSize*>(header)->num_indices;
        mark_field(regs.num_indices);
        break;
    case PM4ItOpcode::EventWrite: {
        const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
        if (event->event_type.Value() != EventType::SoVgtStreamoutFlush) {
            if (replay_words) *replay_words = 0;
            return true;
        }
        // TODO: handle proper synchronization, for now signal that update is done immediately
        regs.cp_strmout_cntl.offset_update_done = 1;
        mark_field(regs.cp_strmout_cntl);
        break;
    }
    default:
        if (replay_words) *replay_words = 0; // no graphics register effects
        return true;
    }
    if constexpr (TrackChecksum) {
        checksum = HashGraphicsRegisterPacket(checksum, packet.data(), packet.size());
    }
    return true;
}

#if defined(BB_ELDEN_PM4_SHORT)

// Plans describe validated stores in immutable submissions. Zero skips replay.
// General packets retain their length and are decoded normally by the worker.
struct RegisterStep {
    u32 bits;
    constexpr u32 Prefix() const { return bits >> 24; }
    constexpr u32 Count() const { return (bits >> 16) & 255; }
    constexpr u32 First() const { return bits & 0xffff; }
    constexpr u32 Words() const { return Prefix() ? Prefix() + Count() : bits; }
    static constexpr RegisterStep Decode(std::span<const u32> packet) {
        const RegisterStep general{static_cast<u32>(packet.size())};
        if (packet.empty()) return general;
        const u32 h = packet.front();
        const bool type0 = (h >> 30) == 0;
        const u32 prefix = type0 ? 1 : 2;
        if (packet.size() <= prefix || packet.size() > prefix + 3 ||
            Pm4PacketDwords(h) != packet.size()) return general;
        const u32 n = static_cast<u32>(packet.size()) - prefix;
        u32 first = Pm4Type0Base(h);
        if (!type0) {
            if ((h >> 30) != 3) return general;
            const auto op = PM4ItOpcode((h >> 8) & 255);
            first = packet[1] & 0xffff;
            if (op == PM4ItOpcode::SetShReg && first < 0x200) {
                first += Regs::ShRegWordOffset;
            } else if (op == PM4ItOpcode::SetContextReg) {
                first += Regs::ContextRegWordOffset;
            } else if (op == PM4ItOpcode::SetUconfigReg) {
                first += Regs::UconfigRegWordOffset;
            } else {
                return general;
            }
        }
        static_assert(Regs::NumRegs <= 65536);
        if (first > Regs::NumRegs - n) return general;
        return {(prefix << 24) | (n << 16) | first};
    }
    // Even a one-word store stays inside the packet and dirties at most two blocks.
    void Store(Regs& regs, const u32* packet, RegDirty* dirty = nullptr) const {
        const auto n = Count(), first = First();
        const auto* src = packet + Prefix();
        auto* dst = regs.reg_array.data() + first;
        dst[0] = src[0];
        dst[n >> 1] = src[n >> 1];
        dst[n - 1] = src[n - 1];
        if (dirty) {
            dirty->blocks.set(first / RegDirty::BlockWords);
            dirty->blocks.set((first + n - 1) / RegDirty::BlockWords);
        }
    }
};

template <bool TrackChecksum = true>
[[gnu::always_inline]] inline bool ScanRegisterStep(
    Regs& regs, std::span<const u32> packet, u64& checksum, RegDirty* dirty = nullptr,
    RegisterStep* plan = nullptr) {
    if (packet.empty()) return false;
    const auto step = RegisterStep::Decode(packet);
    if (plan) *plan = step;
    if (!step.Prefix())
        return ApplyGeneralRegisterPacket<TrackChecksum>(regs, packet, checksum, dirty,
                                                        plan ? &plan->bits : nullptr);
    step.Store(regs, packet.data(), dirty);
    if constexpr (TrackChecksum) {
        checksum = HashGraphicsRegisterPacket(checksum, packet.data(), packet.size());
    }
    return true;
}

template <bool TrackChecksum = true>
[[gnu::always_inline]] inline bool ApplyGraphicsRegisterPacket(
    Regs& regs, std::span<const u32> packet, u64& checksum, RegDirty* dirty = nullptr) {
    if (!EldenCandidate::Enabled())
        return ApplyGeneralRegisterPacket<TrackChecksum>(regs, packet, checksum, dirty);
    return ScanRegisterStep<TrackChecksum>(regs, packet, checksum, dirty);
}
#endif

} // namespace AmdGpu
