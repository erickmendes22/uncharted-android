// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstdlib>
namespace Er213 {
constexpr bool Carry(bool preserve,bool enabled,bool audited) {
    return preserve && enabled && audited;
}
// Pacing only. Never consume an unsignaled frame, signal a guest fence early,
// or submit a third ready frame before the oldest of the two completes.
template<class Queue, class Wait>
void Retire(Queue& q, unsigned keep, Wait&& wait) {
    if (!keep || q.size() <= keep) return;
    while (q.size() > keep) {
        auto oldest = q.front();
        q.pop_front();
        if (q.size() == keep) wait(oldest);
    }
}
constexpr bool Overlap(bool elden, unsigned ahead, bool automatic, bool enabled) {
    return elden && ahead == 1 && automatic && enabled;
}
constexpr bool Pair(bool elden,unsigned colors,unsigned width,unsigned height,
                    bool color,bool depth,bool enabled) {
    return elden && enabled && color && depth && colors>=3 && width==1280 && height==720;
}
constexpr bool Hot(std::uint32_t hash) {
    return hash == 0x9c0e8998 || hash == 0xb572822e;
}
}
