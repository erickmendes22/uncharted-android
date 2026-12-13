// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_input_reads.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>

int main() {
    using namespace Vulkan;
    EldenInputReads inputs;
    inputs.Add(1, 8192, 0);
    assert(!inputs.Overlaps({1, 8192, 8192}));
    inputs.Add(1, 1024, 32);
    assert(inputs.Overlaps({1, 1055, 1055}));
    assert(!inputs.Overlaps({1, 1056, 4095}));
    assert(!inputs.Overlaps({2, 1024, 1055}));
    inputs.Clear();
    assert(!inputs.Overlaps({1, 1024, 1055}));

    std::mt19937 rng(77);
    std::vector<AddressRange> expected;
    for (int epoch = 0; epoch < 1000; ++epoch) {
        for (int i = 0; i < 150; ++i) {
            const u64 token = (1 + rng() % 6) << 12;
            const u64 base = (u64{1} << 33) + rng() % 65536;
            const u64 bytes = 1 + rng() % 4096;
            const AddressRange range{token, base, base + bytes - 1};
            if (i % 3) {
                inputs.Add(token, base, bytes);
                expected.push_back(range);
            } else {
                const bool hit = std::any_of(expected.begin(), expected.end(),
                    [&](const auto& read) { return read.Overlaps(range); });
                assert(inputs.Overlaps(range) == hit);
            }
        }
        inputs.Clear();
        for (const auto& read : expected) assert(!inputs.Overlaps(read));
        expected.clear();
    }
    std::puts("PASS: draw input ranges, aliases, adjacency, partial overwrite and reset");
}
