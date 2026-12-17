// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_vertex_packet.h"
#include <cassert>
#include <random>
#include <vector>

namespace {
using Word = std::uint64_t;
struct Buffer {
    Word base_address, size;
    Word GetSize() const { return size; }
};
struct Packet {
    struct Range { Word start, end; };
    const Word* attributes{};
    const Word* bindings{};
    const Buffer* buffers{};
    const Range* ranges{};
    const std::uint8_t* range_index{};
    unsigned num_ranges{}, count{};
};
struct Arena {
    alignas(8) std::byte storage[32 * 49];
    unsigned calls{};
    auto* AllocateVertexBytes(std::size_t bytes) {
        assert(++calls == 1 && bytes <= sizeof(storage));
        return storage;
    }
};
} // namespace

int main() {
    std::mt19937 rng(225);
    for (unsigned trial = 0; trial < 20000; ++trial) {
        const unsigned n = trial % 34;
        Arena arena{};
        Packet out{};
        std::array<Buffer, 33> input;
        std::vector<std::pair<Word, Word>> intervals, merged;
        for (auto& b : input) {
            b = {rng() % 48, rng() % 6};
        }
        const bool abort = trial % 7 == 0;
        const bool ok = Vulkan::DrawPrep::BuildVertexPacket(arena, out, n, [&](unsigned i) {
            return std::tuple{Word(i), Word(2 * i), input[i], !abort || i != n / 2};
        });
        assert(ok == (n && n <= 32 && !abort));
        if (!ok) {
            assert(!out.attributes && !out.count);
            continue;
        }
        assert(out.count == n && arena.calls == 1);
        for (unsigned i = 0; i < n; ++i) {
            const auto [base, size] = input[i];
            assert(out.attributes[i] == i && out.bindings[i] == 2 * i);
            assert(out.buffers[i].base_address == base && out.buffers[i].size == size);
            if (base && size) intervals.emplace_back(base, base + size);
        }
        std::sort(intervals.begin(), intervals.end());
        for (const auto& range : intervals) {
            if (merged.empty() || range.first > merged.back().second) merged.push_back(range);
            else merged.back().second = std::max(merged.back().second, range.second);
        }
        assert(out.num_ranges == merged.size());
        for (unsigned i = 0; i < merged.size(); ++i) {
            assert(out.ranges[i].start == merged[i].first && out.ranges[i].end == merged[i].second);
        }
        for (unsigned i = 0, j = 0; i < n; ++i) {
            const auto [base, size] = input[i];
            if (!base || !size) continue;
            const auto idx = out.range_index[j++];
            assert(idx < merged.size());
            assert(merged[idx].first <= base && merged[idx].second >= base + size);
        }
    }
}
