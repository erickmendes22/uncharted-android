// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace SpiderFlow {
enum class Mode : unsigned { Full, SkipResult, SkipBoth };
constexpr Mode Parse(const char* s) {
    if (!s || !*s || s[1]) return Mode::Full;
    return *s == '1' ? Mode::SkipResult : *s == '2' ? Mode::SkipBoth : Mode::Full;
}

// One gate per game launch. Count real guest flips, never host presents.
// The opening in the reference trace averages 28-176 draws per flip.
struct Gate {
    Mode mode = Mode::Full;
    unsigned streak = 0;
    bool active = false;
    bool Flip(unsigned frame, std::uint64_t draws, bool pending) {
        if (mode == Mode::Full || active) return false;
        if (frame < 600 || draws < 512) streak = 0;
        else if (streak < 24) ++streak;
        if (streak < 24 || pending) return false;
        return active = true;
    }
    bool Skip(bool result, bool fence) const {
        return active && (result || (mode == Mode::SkipBoth && fence));
    }
};

// ASC can give a peer one turn, never forwarding an uncommitted label.
constexpr bool CanTurn(unsigned op, bool memory, bool me, bool unconditional,
                       unsigned swap, unsigned mask, std::uint64_t address) {
    return op >= 1 && op <= 6 && memory && me && unconditional && !swap && mask &&
           address && !(address & 3) && address <= (1ull << 39) - 4;
}
} // namespace SpiderFlow
