// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cassert>

#include "video_core/amdgpu/pm4_stream.h"

int main() {
    using namespace AmdGpu;

    // The gameplay log reported base 8 and one value. Exercise that shape followed
    // by padding, a multi-register write, a draw, and the single-word GNM NOP.
    constexpr std::array<u32, 11> stream{
        0x00000008, 0x12345678, 0x80000000, 0x0001000a, 0x42, 0x84,
        0xc0012d00, 3, 2, 0xffff1000, 0x00000008,
    };
    std::array<u32, 12> regs{};
    auto remaining = std::span{stream}.subspan(0);
    auto packet = ReadPm4Packet(remaining);
    assert(packet.size() == 2 && WritePm4Type0Registers(regs, packet));
    assert(regs[7] == 0 && regs[8] == 0x12345678 && regs[9] == 0);
    remaining = remaining.subspan(packet.size());

    packet = ReadPm4Packet(remaining);
    assert(packet.size() == 1 && packet.front() == 0x80000000);
    remaining = remaining.subspan(packet.size());

    packet = ReadPm4Packet(remaining);
    assert(packet.size() == 3 && WritePm4Type0Registers(regs, packet));
    assert(regs[10] == 0x42 && regs[11] == 0x84);
    remaining = remaining.subspan(packet.size());

    packet = ReadPm4Packet(remaining);
    assert(packet.size() == 3 && packet.front() == 0xc0012d00);
    assert(!WritePm4Type0Registers(regs, packet));
    remaining = remaining.subspan(packet.size());

    packet = ReadPm4Packet(remaining);
    assert(packet.size() == 1 && packet.front() == 0xffff1000);
    remaining = remaining.subspan(packet.size());
    assert(ReadPm4Packet(remaining).empty());
    assert(!WritePm4Type0Registers(regs, remaining));

    constexpr std::array<u32, 3> out_of_bounds{0x0001000b, 0, 0};
    assert(!WritePm4Type0Registers(regs, ReadPm4Packet(out_of_bounds)));
    assert(regs[11] == 0x84);

    constexpr std::array<u32, 1> unsupported_type{0x40000000};
    constexpr std::array<u32, 2> truncated_draw{0xc0012d00, 3};
    assert(ReadPm4Packet(unsupported_type).empty());
    assert(ReadPm4Packet(truncated_draw).empty());

    // A chain ends this segment even if old commands still follow it.
    constexpr std::array<u32, 6> chained{0xc0023f00, 0x1000, 0, 0x00100002, 8, 42};
    constexpr std::array<u32, 4> called{0xc0023f00, 0x1000, 0, 2};
    constexpr std::array<u32, 4> ce_chain{0xc0023300, 0x1000, 0, 0x00100002};
    static_assert(IsPm4IndirectChain(ReadPm4Packet(chained)));
    static_assert(IsPm4IndirectChain(ReadPm4Packet(ce_chain)));
    static_assert(!IsPm4IndirectChain(ReadPm4Packet(called)));
    static_assert(!IsPm4IndirectChain(ReadPm4Packet(truncated_draw)));

    // CE waits when it is too far ahead, not when DE has already passed it.
    static_assert(Pm4CeWaitsForDe(5, 3, 2));
    static_assert(!Pm4CeWaitsForDe(5, 4, 2));
    static_assert(!Pm4CeWaitsForDe(3, 5, 2));
}
