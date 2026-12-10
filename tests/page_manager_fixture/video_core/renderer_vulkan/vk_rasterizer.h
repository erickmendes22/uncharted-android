// SPDX-License-Identifier: GPL-2.0-or-later
// Renderer boundary only. Compile production page_manager.cpp with this include
// directory first; no PageManager/RegionManager algorithm is replaced here.
#pragma once
#include <pthread.h>
// Exercise Android's non-Adaptive selection on the Linux test host: PageManager
// retains SpinLock; RegionManager selects its production platform lock.
#undef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
#include "common/types.h"

namespace Vulkan {
class Rasterizer {
public:
    VAddr begin{};
    u64 length{};
    bool (*write_fault)(VAddr, bool){};
    bool (*read_fault)(VAddr, u64, bool){};

    bool IsMapped(VAddr addr, u64 size) {
        return addr >= begin && size <= length && addr - begin <= length - size;
    }
    bool IsGpuSideThread() const { return false; }
    bool IsGpuSideThreadId(u32) const { return false; }
    bool OnWriteFault(VAddr addr, bool owner) {
        return write_fault && write_fault(addr, owner);
    }
    bool ReadMemory(VAddr addr, u64 size, bool owner = false) {
        return read_fault && read_fault(addr, size, owner);
    }
};
} // namespace Vulkan
