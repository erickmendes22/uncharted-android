// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Shader::EldenStartup {

// SPIR-V core grammar: OpCapability=17, OpTypeImage=25, Rgba32f=1.
// Only remove image capabilities from this known compute shader when the final
// module proves every storage image is explicitly Rgba32f and no other image
// format requires extended formats. Leave unknown or malformed modules intact.
inline bool TrimImageCapabilities(std::vector<std::uint32_t>& words) {
    if (words.size() < 5 || words[0] != 0x07230203u) return false;
    bool storage = false;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16;
        const auto op = words[i] & 0xffffu;
        if (!count || count > words.size() - i) return false;
        if (op == 17 && count != 2) return false;
        if (op == 25) {
            if (count != 9 && count != 10) return false;
            const auto sampled = words[i + 7];
            const auto format = words[i + 8];
            if (sampled == 2 && format == 1) storage = true;
            else if (sampled != 1 || format != 0) return false;
        }
        i += count;
    }
    if (!storage) return false;
    std::size_t out = 5;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16;
        const auto op = words[i] & 0xffffu;
        const bool remove = op == 17 &&
            (words[i + 1] == 49 || words[i + 1] == 55 || words[i + 1] == 56);
        if (!remove) {
            for (std::size_t k = 0; k < count; ++k) words[out++] = words[i + k];
        }
        i += count;
    }
    const bool changed = out != words.size();
    words.resize(out);
    return changed;
}

} // namespace Shader::EldenStartup
