// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>

namespace EldenCpu {
// One front-end owner. Each epoch starts with the ordinary sampler lookup,
// which touches the LRU before the handle may be reused during that epoch.
struct SamplerKey {
    std::uint64_t raw0, raw1;
    std::uint32_t bias;
    bool depth;
    bool operator==(const SamplerKey&) const = default;
};
template<class Sampler>
constexpr SamplerKey MakeSamplerKey(const Sampler& sampler, float bias, bool depth) {
    return {sampler.raw0, sampler.raw1, std::bit_cast<std::uint32_t>(bias), depth};
}

template<class Handle, std::size_t Slots=256>
class SamplerMemo {
    static_assert(Slots && !(Slots & (Slots - 1)));
    struct Entry { SamplerKey key{}; Handle value{}; std::uint64_t epoch{}; bool valid{}; };
    std::array<Entry, Slots> entries{};
public:
    template<class Resolve> Handle Get(SamplerKey key, std::uint64_t epoch, Resolve&& resolve) {
        auto h = key.raw0 ^ std::rotl(key.raw1, 23) ^ (std::uint64_t(key.bias) << 1) ^ key.depth;
        h = (h ^ (h >> 29)) * 0x9e3779b97f4a7c15ULL;
        auto& e = entries[(h ^ (h >> 32)) & (Slots - 1)];
        if (e.valid && e.epoch == epoch && e.key == key) return e.value;
        const auto value = resolve();
        e = {key, value, epoch, true};
        return value;
    }
};
// An additional submission only at an existing closed scope, with enough
// recorded geometry and no earlier queued work. No mid-pass split is added.
constexpr bool ProbeSecond(unsigned draws, unsigned first, unsigned next, bool closed,
                           bool enabled, bool done) {
    return enabled && closed && !done && first != 0 && draws >= 384 && draws <= 1088 &&
           draws >= first && draws - first >= 192 && draws >= next;
}
constexpr bool FeedSecond(std::uint64_t pending) { return pending == 0; }

// Scanner-only allocation, published by Submission::scanned release. The
// completed submission still needs its register delta, but not draw payloads.
template<class Draw>
std::unique_ptr<Draw[]> BuildStampedDraws(std::span<const std::uint64_t> stamps, bool obsolete) {
    if (obsolete || stamps.empty()) return {};
    auto draws = std::make_unique<Draw[]>(stamps.size());
    for (std::size_t i = 0; i < stamps.size(); ++i) draws[i].reg_checksum = stamps[i];
    return draws;
}
constexpr std::uint32_t FinishedOrdinal = std::numeric_limits<std::uint32_t>::max();
}
