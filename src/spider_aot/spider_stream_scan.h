// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace SpiderStreamScan {

template <typename T>
inline T Load(std::uintptr_t address) {
    return __atomic_load_n(reinterpret_cast<const T*>(address), __ATOMIC_ACQUIRE);
}

struct QueueLayout {
    std::uintptr_t handles, count;
};

constexpr QueueLayout HighQueue{0x300, 0x30c};
constexpr QueueLayout LowQueue{0x160, 0x16c};

struct Pool {
    std::uintptr_t jobs;
    std::uint32_t generation;
    std::int32_t count;
    bool operator==(const Pool&) const = default;
};

inline Pool ReadPool(std::uintptr_t root, unsigned index) {
    const auto pool = root + index * 0x1a0;
    return {Load<std::uintptr_t>(pool + 0x148), Load<std::uint32_t>(pool + 0x190),
            Load<std::int32_t>(pool + 0x154)};
}

// Advance only past jobs that do not trigger a guest callback. Leave the
// first interesting job (and always the last job) to the compiled loop.
template <typename Mapped>
unsigned PassivePrefix(std::uintptr_t root, QueueLayout queue, std::uintptr_t target,
                       Mapped mapped) {
    constexpr unsigned MinQueue = 128;
    constexpr unsigned MaxPrefix = 4096;
    constexpr unsigned JobBytes = 0xc0;
    const auto count = Load<std::int32_t>(root + queue.count);
    if (count < static_cast<int>(MinQueue)) return 0;
    const auto handles = Load<std::uintptr_t>(root + queue.handles);
    const auto end = static_cast<unsigned>(count - 1) < MaxPrefix ?
                         static_cast<unsigned>(count - 1) : MaxPrefix;
    const auto handle_bytes = std::uint64_t(end) * sizeof(std::uint64_t);
    if (!handles || handles % alignof(std::uint64_t) ||
        handle_bytes > std::numeric_limits<std::uintptr_t>::max() - handles ||
        !mapped(handles, handle_bytes)) {
        return 0;
    }
    const auto first = Load<std::uint64_t>(handles);
    if (!first) return 0;
    const unsigned selector = first & 1;
    const auto pool = ReadPool(root, selector);
    if (pool.count <= 0 || !pool.jobs || pool.jobs % alignof(std::uint32_t)) return 0;
    const auto bytes = std::uint64_t(pool.count) * JobBytes;
    if (bytes > std::numeric_limits<std::uintptr_t>::max() - pool.jobs ||
        !mapped(pool.jobs, bytes)) {
        return 0;
    }
    constexpr std::uint64_t PoolMask = 0xffffffff00000001ull;
    const auto key = (std::uint64_t(pool.generation) << 32) | selector;
    unsigned index = 0;
    for (; index < end; ++index) {
        const auto handle = Load<std::uint64_t>(handles + sizeof(std::uint64_t) * index);
        const auto slot = std::uint32_t(handle >> 1) & 0x3fffffff;
        if ((handle & PoolMask) != key || !handle || slot >= static_cast<unsigned>(pool.count)) {
            break;
        }
        const auto job = pool.jobs + JobBytes * std::uint64_t(slot);
        if (job == target) {
            break;
        }
        const auto completed = Load<std::int32_t>(job + 0x84);
        const auto expected = Load<std::int32_t>(job + 0x88);
        if (completed >= expected && Load<std::int32_t>(job + 0x20) == 0) {
            continue;
        }
        if (Load<std::int32_t>(job + 0x80) < expected && Load<std::int32_t>(job + 0x78) < 0) {
            break;
        }
    }
    if (index != 0 && (handles != Load<std::uintptr_t>(root + queue.handles) ||
                       count != Load<std::int32_t>(root + queue.count) ||
                       pool != ReadPool(root, selector))) {
        return 0;
    }
    return index;
}

} // namespace SpiderStreamScan
