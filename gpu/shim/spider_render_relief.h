// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bbport_android_cpu.h"

namespace BbAndroidCpu {
// Choose once at startup. Keep the Render prime available and never include
// the recorder prime. The kernel can schedule ready work without waiting for
// a frame sample or migrating either producer from its current mask.
inline cpu_set_t StableRenderMask(std::span<const Core> ranked, const FixedLayout& plan,
                                  int main_cpu, int command_cpu) {
    auto mask = plan.masks[GuestRender];
    if (plan.render < 0 || plan.draw < 0 || ranked.empty()) return mask;
    const auto& prime = ranked.front();
    if (int(prime.id) != plan.render) return mask;
    for (const Core& core : ranked) {
        if (CPU_COUNT(&mask) >= 4) break;
        const auto id = int(core.id);
        if (core.id >= CPU_SETSIZE || id == plan.render || id == plan.draw ||
            id == main_cpu || id == command_cpu) continue;
        if (prime.max_khz && core.max_khz * 100 < prime.max_khz * 72) continue;
        if (prime.capacity && core.capacity * 100 < prime.capacity * 65) continue;
        if (!prime.max_khz && (!prime.capacity || core.capacity * 100 < prime.capacity * 72)) continue;
        CPU_SET(core.id, &mask);
    }
    return mask;
}
}
