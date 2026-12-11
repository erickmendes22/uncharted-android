// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include "shader_recompiler/elden_startup_spirv.h"

using Words = std::vector<std::uint32_t>;
static Words Module(std::uint32_t sampled = 2, std::uint32_t format = 1) {
    return {0x07230203, 0x10000, 0, 10, 0,
        (2u << 16) | 17, 1,
        (2u << 16) | 17, 49,
        (2u << 16) | 17, 55,
        (2u << 16) | 17, 56,
        (9u << 16) | 25, 2, 1, 1, 0, 0, 0, sampled, format,
        (1u << 16) | 0};
}
int main() {
    using Shader::EldenStartup::TrimImageCapabilities;
    auto w = Module();
    const auto old = w;
    assert(TrimImageCapabilities(w));
    auto expected = old;
    expected.erase(expected.begin() + 7, expected.begin() + 13);
    assert(w == expected);
    assert(!TrimImageCapabilities(w));
    // R16_UNORM is the actual failing guest descriptor. Retain capability 49.
    auto r16 = Module(2, 14);
    auto r16_expected = r16;
    r16_expected.erase(r16_expected.begin() + 9, r16_expected.begin() + 13);
    assert(TrimImageCapabilities(r16));
    assert(r16 == r16_expected);
    assert(!TrimImageCapabilities(r16));
    auto both = Module();
    both.insert(both.end(), {(9u << 16) | 25, 3, 1, 1, 0, 0, 0, 2, 14});
    auto both_expected = both;
    both_expected.erase(both_expected.begin() + 9, both_expected.begin() + 13);
    assert(TrimImageCapabilities(both) && both == both_expected);
    // Sampled images may use Unknown, but storage images may not.
    auto mixed = Module();
    mixed.insert(mixed.end(), {(9u << 16) | 25, 3, 1, 1, 0, 0, 0, 1, 0});
    assert(TrimImageCapabilities(mixed));
    for (auto candidate : {Module(2, 0), Module(2, 6), Module(0, 1), Module(1, 0),
                           Module(1, 1), Words{}, Words{0x07230203, 0, 0, 0, 0, 25}}) {
        const auto copy = candidate;
        assert(!TrimImageCapabilities(candidate));
        assert(candidate == copy);
    }
    auto truncated = Module();
    truncated.pop_back();
    truncated.pop_back();
    const auto copy = truncated;
    assert(!TrimImageCapabilities(truncated));
    assert(truncated == copy);
    std::puts("PASS: startup R16 and RGBA32F image capability trimming retains required extended formats and rejects unknown formats");
}
