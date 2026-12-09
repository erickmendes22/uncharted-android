// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <limits>

#include "common/types.h"

namespace Vulkan {

// Learn which render-to-compute boundaries precede enough CPU work to repay a submit.
// All positions count draws recorded by the graphics scheduler, including indirect draws.
class ReadbackOverlap {
public:
    void DrawRecorded() noexcept {
        ++draws;
    }

    void Submitted() noexcept {
        last_submit = draws;
    }

    void ReadbackBoundary(u32 guest_frame) noexcept {
        if (candidate.draw != 0 && candidate_frame == guest_frame) {
            auto& lesson = history[SlotFor(candidate.shader)];
            lesson = {candidate.shader, draws - candidate.draw};
        }
        candidate = {};
    }

    bool CanSubmit(u64 compute_shader, u32 guest_frame) noexcept {
        if (candidate_frame != guest_frame) {
            candidate = {};
            candidate_frame = guest_frame;
        }
        if (draws - last_submit < MinPrefixDraws || candidate.draw != 0) {
            return false;
        }
        candidate = {compute_shader, draws};
        const auto& lesson = history[SlotFor(compute_shader)];
        return lesson.shader == compute_shader && lesson.draw >= MinTailDraws &&
               guest_frame != last_split_frame;
    }

    void Split(u32 guest_frame) noexcept {
        last_split_frame = guest_frame;
    }

private:
    static constexpr u64 MinPrefixDraws = 576;
    static constexpr u64 MinTailDraws = 384;
    static constexpr std::size_t HistorySize = 16;
    static std::size_t SlotFor(u64 hash) noexcept {
        return ((hash ^ (hash >> 32)) * 0x9E3779B97F4A7C15ull) >> 60;
    }

    struct Position {
        u64 shader = 0;
        u64 draw = 0;
    };
    std::array<Position, HistorySize> history{};
    Position candidate{};
    u64 draws = 0;
    u64 last_submit = 0;
    u32 candidate_frame = 0;
    u32 last_split_frame = std::numeric_limits<u32>::max();
};

} // namespace Vulkan
