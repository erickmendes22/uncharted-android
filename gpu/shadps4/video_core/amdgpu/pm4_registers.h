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

template <bool TrackChecksum = true, auto Digest = HashGraphicsRegisterPacket>
bool ApplyGraphicsRegisterPacket(Regs& regs, std::span<const u32> packet, u64& checksum,
                                 RegDirty* dirty = nullptr) {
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
            checksum = Digest(checksum, packet.data(), packet.size());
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
        auto* dst = regs.reg_array.data() + first;
        const auto* src = packet.data() + 2;
        // Avoid a variable-size libc call for short SET packets.
        if (size == 1) {
            *dst = *src;
        } else if (size == 2) {
            std::memcpy(dst, src, 2 * sizeof(u32));
        } else {
            std::memcpy(dst, src, size * sizeof(u32));
        }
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
            return true;
        }
        // TODO: handle proper synchronization, for now signal that update is done immediately
        regs.cp_strmout_cntl.offset_update_done = 1;
        mark_field(regs.cp_strmout_cntl);
        break;
    }
    default:
        return true;
    }
    if constexpr (TrackChecksum) {
        checksum = Digest(checksum, packet.data(), packet.size());
    }
    return true;
}

} // namespace AmdGpu
