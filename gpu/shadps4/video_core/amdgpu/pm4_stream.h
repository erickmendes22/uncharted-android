// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include "common/types.h"

namespace AmdGpu {

constexpr u32 Pm4PacketDwords(u32 header) {
    const u32 count = (header >> 16) & 0x3fff;
    switch (header >> 30) {
    case 0:
        return count + 2;
    case 2:
        return 1;
    case 3:
        // GNM uses a type-3 NOP with count 0x3fff for a single trailing DWORD.
        return ((count + 1) & 0x3fff) + 1;
    default:
        return 0;
    }
}

constexpr std::span<const u32> ReadPm4Packet(std::span<const u32> commands) {
    if (commands.empty()) {
        return {};
    }
    const u32 words = Pm4PacketDwords(commands.front());
    return words <= commands.size() ? commands.first(words) : std::span<const u32>{};
}

constexpr u32 Pm4Type0Base(u32 header) {
    return header & 0xffff;
}

constexpr bool WritePm4Type0Registers(std::span<u32> registers, std::span<const u32> packet) {
    if (packet.empty() || packet.front() >> 30 != 0 ||
        Pm4PacketDwords(packet.front()) != packet.size()) {
        return false;
    }
    const u32 base = Pm4Type0Base(packet.front());
    const auto values = packet.subspan(1);
    if (base >= registers.size() || values.size() > registers.size() - base) {
        return false;
    }
    std::copy(values.begin(), values.end(), registers.begin() + base);
    return true;
}

} // namespace AmdGpu
