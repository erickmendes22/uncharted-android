#pragma once
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>

namespace GuestCallRet {
// The embedded backend requires 4 KiB host pages at startup.
constexpr std::size_t Guard = 4096;
constexpr std::size_t Entry = 16;

inline void* Allocate(std::size_t size) {
    const auto length = size + 2 * Guard;
    auto* region = mmap(nullptr, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) return nullptr;
    auto* base = static_cast<char*>(region) + Guard;
    if (mprotect(base, size, PROT_READ | PROT_WRITE) == 0) return base;
    munmap(region, length);
    return nullptr;
}

inline std::uintptr_t Initial(std::uintptr_t base, std::size_t size) {
    return base + size / 4;
}

// FEX's AArch64 backend pre-decrements x25 on CALL and post-increments it
// on RET. On a synchronous fault its writeback has not happened yet.
inline bool AtBoundary(std::uintptr_t base, std::size_t size,
                       std::uintptr_t cursor, std::uintptr_t fault) {
    return base && ((cursor == base && fault == base - Entry) ||
                    (cursor == base + size && fault == cursor));
}
}
