#pragma once
#include <cstdint>
namespace EldenSubmit {
constexpr bool ShouldFlush(std::uint32_t count, std::uint32_t interval,
                           std::uint32_t minimum, std::uint64_t pending,
                           std::uint64_t low, std::uint64_t high) {
    if (!interval || count < minimum) return false;
    if (count >= std::uint64_t(interval)*2) return true;
    if (pending <= low) return true;
    if (pending >= high) return false;
    return count >= interval;
}
}
