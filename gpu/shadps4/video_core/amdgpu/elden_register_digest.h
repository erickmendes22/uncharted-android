// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <xxhash.h>

namespace AmdGpu {
// The scanner and live decoder still hash every word independently. Keep
// the exact replay stamp, without clocks or per-packet thread-local counters.
inline u64 EldenRegisterDigest(u64 prior, const u32* data, u32 count) {
    return XXH3_64bits_withSeed(data, sizeof(u32) * count, prior);
}
}
