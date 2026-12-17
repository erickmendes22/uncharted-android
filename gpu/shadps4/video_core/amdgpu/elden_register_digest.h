// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <xxhash.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace AmdGpu {
// Transient register replay stamp. Both the scanner and live decoder must
// independently consume the complete packet, including header and length.
// Not persisted in shader caches. Existing bytewise resource checks remain.
inline u64 EldenRegisterDigest(u64 prior,const u32* data,u32 count) {
    static const bool profile=std::getenv("BB_ELDEN_TASK_TIMING")!=nullptr;
    if (profile) {
        static thread_local u64 words{},packets{},long_words{};
        static thread_local auto start=std::chrono::steady_clock::now();
        words+=count;
        if (count>=16) long_words+=count;
        if ((++packets&16383)==0) {
            const auto now=std::chrono::steady_clock::now();
            if (now-start>=std::chrono::seconds(5)) {
                std::printf("ER217 PM4 per thread packets=%llu words=%llu wordsIn16Plus=%llu seconds=%.3f\n",
                    (unsigned long long)packets,(unsigned long long)words,(unsigned long long)long_words,
                    std::chrono::duration<double>(now-start).count());
                words=packets=long_words=0;
                start=now;
            }
        }
    }
    return XXH3_64bits_withSeed(data, sizeof(u32)*count, prior);
}
}
