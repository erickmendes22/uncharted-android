// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace EldenCpu {
// Front-end-only memo of scalar writes. Every unknown command invalidates it.
// A full push is mandatory on layout changes, command-buffer changes, and
// failed validation. The caller owns the Vulkan resource lifetime checks.
template<class Layout, class Key, std::size_t Slots=64>
class DescriptorDelta {
    static_assert(Slots > 0 && Slots <= 64);
    std::array<Key, Slots> previous{};
    Layout layout{};
    std::size_t count{};
    bool valid=false;
public:
    void Invalidate() noexcept { valid=false; }
    template<class Read> std::optional<std::uint64_t> Update(Layout next, std::size_t n, Read&& read) {
        if (!n || n > Slots) { Invalidate(); return std::nullopt; }
        const bool same = valid && layout == next && count == n;
        std::uint64_t changed=0;
        for (std::size_t i=0; i<n; ++i) {
            const auto key = read(i);
            if (!key) { Invalidate(); return std::nullopt; }
            if (!same || previous[i] != *key) {
                previous[i] = *key;
                changed |= std::uint64_t{1} << i;
            }
        }
        valid=true; layout=next; count=n;
        return changed;
    }
};
}
