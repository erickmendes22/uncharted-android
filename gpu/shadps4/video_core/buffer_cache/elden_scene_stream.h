// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>

namespace VideoCore {
// Exact, bounded snapshots. No hash-only matches and no reuse across command
// buffer ticks, ring wraps or guest frames. Only recurrent ranges are admitted.
class SceneStreamCache {
public:
    static constexpr std::size_t Capacity = 1024 * 1024;
    struct Entry {
        std::uint64_t address{}, tick{}, wrap{}, offset{};
        std::size_t size{}, shadow{};
        bool valid{};
    };
    void NewFrame() {
        entries = {};
        used = 0;
    }
    bool Observe(std::uint64_t address, std::size_t size) {
        auto& seen = observations[Slot(address, size)];
        const bool recurrent = seen.address == address && seen.size == size;
        seen = {address, size};
        return recurrent;
    }
    bool CanRemember(std::size_t size) const {
        return size && size <= Capacity - used;
    }
    std::optional<std::uint64_t> Find(std::uint64_t address,
                                     std::span<const std::uint8_t> data,
                                     std::uint64_t tick, std::uint64_t wrap) const {
        const auto& e = entries[Slot(address, data.size())];
        if (e.valid && e.address == address && e.size == data.size() &&
            e.tick == tick && e.wrap == wrap &&
            std::memcmp(shadow.get() + e.shadow, data.data(), data.size()) == 0) {
            return e.offset;
        }
        return {};
    }
    // Copy once into a stable CPU snapshot, then use precisely those bytes for
    // the new GPU allocation. Never compare against mapped write-combined memory.
    void Remember(std::uint64_t address, std::span<const std::uint8_t> data,
                  std::uint8_t* destination, std::uint64_t offset,
                  std::uint64_t tick, std::uint64_t wrap) {
        if (!CanRemember(data.size())) return;
        if (!shadow) shadow.reset(new std::uint8_t[Capacity]);
        std::memcpy(shadow.get() + used, data.data(), data.size());
        std::memcpy(destination, shadow.get() + used, data.size());
        entries[Slot(address, data.size())] =
            {address, tick, wrap, offset, data.size(), used, true};
        used += data.size();
    }
private:
    struct Seen { std::uint64_t address{}; std::size_t size{}; };
    static constexpr std::size_t Slot(std::uint64_t address, std::size_t size) {
        auto h = (address >> 4) ^ (std::uint64_t(size) * 0x9e3779b97f4a7c15ull);
        h ^= h >> 32;
        h *= 0xff51afd7ed558ccdull;
        return (h ^ (h >> 32)) & 127;
    }
    std::array<Entry,128> entries{};
    std::array<Seen,128> observations{};
    std::unique_ptr<std::uint8_t[]> shadow;
    std::size_t used{};
};
} // namespace VideoCore
