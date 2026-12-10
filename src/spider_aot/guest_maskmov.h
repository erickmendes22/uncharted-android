// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "guest_state.h"
#include <cstring>

namespace bbaot {
struct MaskMov {
    unsigned length, vector_bytes, element_bytes, mask, reg, base, index, scale;
    int32_t displacement;
    bool store, rip_relative;
};

inline bool DecodeMaskMov(const uint8_t* code, size_t size, MaskMov& op) {
    if (size < 5 || code[0] != 0xc4 || (code[1] & 31) != 2 || (code[2] & 3) != 1) return false;
    const uint8_t opcode = code[3], modrm = code[4];
    const unsigned mod = modrm >> 6;
    const bool fp = opcode >= 0x2c && opcode <= 0x2f;
    if (mod == 3 || (!fp && opcode != 0x8c && opcode != 0x8e)) return false;
    const unsigned extended = ~unsigned(code[1]);
    op = {};
    op.vector_bytes = (code[2] & 4) ? 32 : 16;
    op.element_bytes = (fp ? opcode & 1 : code[2] & 0x80) ? 8 : 4;
    op.store = (opcode & 2) != 0;
    op.mask = (~unsigned(code[2]) >> 3) & 15;
    op.reg = ((modrm >> 3) & 7) | ((extended >> 4) & 8);
    op.base = modrm & 7;
    op.index = 16;
    unsigned at = 5;
    if (op.base == 4) {
        if (at == size) return false;
        const unsigned sib = code[at++];
        op.base = sib & 7;
        op.index = ((sib >> 3) & 7) | ((extended >> 3) & 8);
        if (op.index == RSP) op.index = 16;
        op.scale = sib >> 6;
    } else {
        op.rip_relative = !mod && op.base == 5;
    }
    if ((!mod && op.base == 5) || mod == 2) {
        if (size - at < 4) return false;
        std::memcpy(&op.displacement, code + at, 4);
        at += 4;
    } else if (mod == 1) {
        if (at == size) return false;
        op.displacement = int8_t(code[at++]);
    }
    op.base = !mod && op.base == 5 ? 16 : op.base | ((extended >> 2) & 8);
    op.length = at;
    return true;
}

inline void ExecuteMaskMov(GuestState& s, const MaskMov& op) {
    uint64_t address = uint64_t(int64_t(op.displacement));
    if (op.rip_relative) address += s.rip + op.length;
    if (op.base < 16) address += s.gregs[op.base];
    if (op.index < 16) address += s.gregs[op.index] << op.scale;

    uint8_t mask[32], data[32] = {};
    std::memcpy(mask, s.xmm.sse.data[op.mask], 16);
    std::memcpy(mask + 16, s.avx_high[op.mask], 16);
    if (op.store) {
        std::memcpy(data, s.xmm.sse.data[op.reg], 16);
        std::memcpy(data + 16, s.avx_high[op.reg], 16);
    }
    for (unsigned lane = 0; lane < op.vector_bytes; lane += op.element_bytes) {
        if (!(mask[lane + op.element_bytes - 1] & 0x80)) continue;
        auto* memory = reinterpret_cast<uint8_t*>(address + lane);
        if (op.store) std::memcpy(memory, data + lane, op.element_bytes);
        else std::memcpy(data + lane, memory, op.element_bytes);
    }
    if (!op.store) {
        std::memcpy(s.xmm.sse.data[op.reg], data, 16);
        std::memcpy(s.avx_high[op.reg], data + 16, 16);
    }
    s.rip += op.length;
}
} // namespace bbaot
