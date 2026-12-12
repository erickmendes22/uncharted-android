// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <span>
#include "video_core/amdgpu/pm4_opcodes.h"

namespace AmdGpu {
// Only the exact 64-word tail emitted by GnmDriver::PatchFlipRequest.
// Leave any trailing label or interrupt packet for the normal PM4 decoder.
inline u32 SpiderDisplayPairWords(std::span<const u32> words, std::span<const u64> labels) {
    constexpr auto header = [](PM4ItOpcode opcode, u32 count) {
        return 0xc0000000u | (count << 16) | (static_cast<u32>(opcode) << 8);
    };
    if (words.size() != 64 || words[0] != header(PM4ItOpcode::WriteData, 3) ||
        words[1] != 0x500 || words[4] != 1 || words[6] != 0x68750776u) {
        return 0;
    }
    const auto address = u64{words[2]} | (u64{words[3]} << 32);
    const auto offset = address - reinterpret_cast<uintptr_t>(labels.data());
    if (offset >= labels.size_bytes() || offset % sizeof(u64) != 0) {
        return 0;
    }
    for (const u32 count : {0x39u, 0x34u, 0x33u}) {
        if (words[5] == header(PM4ItOpcode::Nop, count)) {
            return 5 + count + 2;
        }
    }
    return 0;
}
} // namespace AmdGpu
