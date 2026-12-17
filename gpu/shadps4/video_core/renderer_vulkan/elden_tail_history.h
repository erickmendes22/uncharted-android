// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace EldenCpu {
// Guarded by the preparation mutex. A worker behind the tail already owns a
// full image at its position. Only blocks touched since then need refreshing.
// Keep masks only, never pointers into commands or retired submissions.
template<class Dirty, std::size_t Slots = 16>
class TailHistory {
    using Mask = typename Dirty::BlockSet;
    std::array<Mask, Slots> masks{};
    std::uint64_t first{}, end{};

public:
    void Reset(std::uint64_t next) noexcept { first = end = next; }

    void Remember(std::uint64_t seq, const Dirty& dirty) noexcept {
        if (dirty.reset) {
            Reset(seq + 1);
            return;
        }
        if (seq != end) Reset(seq);
        masks[seq % Slots] = dirty.blocks;
        end = seq + 1;
        if (end - first > Slots) first = end - Slots;
    }

    template<class Reg>
    bool Refresh(Reg& dst, const Reg& tail, std::uint64_t pos, std::uint64_t next) const {
        if (next != end || pos < first || pos >= next) return false;
        static_assert(sizeof(Reg) == sizeof(tail.reg_array));
        static_assert(std::is_trivially_copyable_v<Reg>);
        Mask touched = masks[pos % Slots];
        for (++pos; pos < next; ++pos) {
            const auto& other = masks[pos % Slots];
            for (std::size_t i = 0; i < touched.words.size(); ++i)
                touched.words[i] |= other.words[i];
        }
        touched.ForEach([&](auto block) {
            const auto offset = block * Dirty::BlockWords;
            std::memcpy(dst.reg_array.data() + offset, tail.reg_array.data() + offset,
                        Dirty::BlockWords * sizeof(tail.reg_array[0]));
        });
        return true;
    }
};
} // namespace EldenCpu
