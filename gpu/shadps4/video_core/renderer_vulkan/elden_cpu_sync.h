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
// Formatted data may be an image. Only stage B can inspect live image aliases.
constexpr bool RingRead(bool formatted, std::uint64_t available, std::uint64_t requested) {
    return !formatted && available && available == requested;
}
// Never consult a CPU snapshot before proving ownership of the whole range.
template<class Written, class Aliased>
constexpr bool SceneRead(bool dirty, Written written, Aliased aliased) {
    return dirty && !written() && !aliased();
}

// One front-end owner. Each epoch starts with the ordinary sampler lookup,
// which touches the LRU before the handle may be reused during that epoch.
struct SamplerKey {
    std::uint64_t raw0, raw1;
    std::uint32_t bias;
    bool depth;
    bool operator==(const SamplerKey&) const = default;
};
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
// A signal can join the copy pool directly only if no earlier copy or
// signal still depends on the Vulkan recorder. Pool tasks keep their order
// through AfterCopies, including tasks already in flight.
constexpr bool RecorderCaughtUp(std::uint64_t host_done, std::uint64_t host_issued,
                                std::uint64_t signals_done, std::uint64_t prior) {
    return host_done == host_issued && signals_done == prior;
}

// A long depth prepass can occupy most of the first half of a frame.
// Move the single geometry feed forward, never add another submit.
constexpr bool DepthLead(unsigned depth, unsigned geometry, bool closed,
                         bool draining, bool submitted) {
    return !submitted && closed && draining && depth >= 256 &&
           geometry >= 64 && geometry < 192;
}
constexpr bool CanStreamDepth(std::uint64_t used, std::uint64_t size) {
    constexpr auto cap = 3ULL << 20;
    return size > 16384 && size <= 262144 && used <= cap && size <= cap - used;
}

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
