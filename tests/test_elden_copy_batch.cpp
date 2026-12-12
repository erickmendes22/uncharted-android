// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_copy_batch.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>

// Standalone test linking bbport_copy.cpp.
namespace Common { void SetCurrentThreadName(const char*) {} }
extern "C" { std::uint64_t runtime_disabled_optimizations = 0; }

int main() {
    Vulkan::EldenCopyBatch batch;
    for (unsigned count : {1u, 7u, 8u, 12u, 13u, 127u, 193u}) {
        for (unsigned bytes : {64u, 256u, 4096u, 16384u, 17920u, 32768u, 65536u}) {
            std::vector<unsigned char> src(count * bytes), dst(src.size(), 0);
            for (unsigned i=0; i<src.size(); ++i) src[i] = (i * 37u + (i >> 11)) % 251u;
            std::atomic<unsigned> copies{};
            const auto run = [](const BbCopy::Item& item) {
                std::memcpy(reinterpret_cast<void*>(item.destination),
                            reinterpret_cast<const void*>(item.source), item.size);
                ++*static_cast<std::atomic<unsigned>*>(item.context);
            };
            std::thread stage_b([&] {
                for (unsigned i=0; i<count; ++i) {
                    BbCopy::Item item{run, &copies, reinterpret_cast<uintptr_t>(src.data()+i*bytes),
                                reinterpret_cast<uintptr_t>(dst.data()+i*bytes), bytes, 0};
                    if (bytes <= 16384 && i % 5) batch.PushSmall(item);
                    else batch.Push(item);
                    if (i % 73 == 72) batch.Flush();
                }
            });
            stage_b.join();
            batch.Flush();
            batch.Flush();
            std::atomic<bool> signaled{};
            BbCopy::AfterCopies([&] {
                assert(copies == count && src == dst);
                signaled = true;
            });
            BbCopy::WaitAsync();
            assert(signaled && copies == count);
        }
    }
}
