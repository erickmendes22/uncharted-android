// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace Er211 {
constexpr bool TailProbe(unsigned draws,unsigned next,bool open,bool feedback,bool draining) {
    return !open && !feedback && !draining && draws>=704 && draws<=832 && draws>=next;
}
constexpr bool TailFeed(unsigned draws,std::uint64_t queued) {
    return queued<=1 && draws>=704 && draws<=832;
}
}
