// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <limits>

#include "common/types.h"

namespace Vulkan {

// Learn which render-to-compute boundaries precede enough CPU work to repay a submit.
// All positions count draws recorded by the graphics scheduler, including indirect draws.
class ReadbackOverlap {
public:
    using Clock = std::chrono::steady_clock;

    // This dispatch precedes the slow linear readback in both light and heavy
    // Spider-Man gameplay. It can follow a compute pass instead of a draw.
    static bool IsSceneDispatch(u64 shader, u32 x, u32 y, u32 z) noexcept {
        return shader == 0x8833b881 && x == 20 && y == 12 && z == 1;
    }

    // One already queued submission can run while stage B finishes a measured long tail.
    static constexpr bool CanQueuePrefix(u64 next_tick, u64 completed_tick,
                                         bool long_tail) noexcept {
        const u64 unconfirmed = next_tick > completed_tick ? next_tick - completed_tick - 1 : 0;
        return unconfirmed <= (long_tail ? 1 : 0);
    }

    static constexpr bool CanReuseLinearCopy(u64 copy_tick, u64 current_tick, u64 copied_image,
                                             u64 image, bool unchanged) noexcept {
        return copy_tick != 0 && copy_tick < current_tick && copied_image == image && unchanged;
    }

    void DrawRecorded() noexcept {
        ++draws;
    }

    void Submitted() noexcept {
        last_submit = draws;
        for (auto* tail : {&scene_tail, &producer_tail}) {
            if (tail->active && tail->first_submit == Clock::time_point{}) {
                tail->first_submit = Clock::now();
            }
        }
    }

    void ReadbackBoundary(u32 guest_frame, bool scene_image) noexcept {
        if (candidate.draw != 0 && candidate_frame == guest_frame) {
            auto& lesson = history[SlotFor(candidate.shader)];
            lesson = {candidate.shader, draws - candidate.draw};
        }
        candidate = {};
        if (!scene_image) {
            return;
        }
        scene_boundary_draw = draws;
        if (scene_tail.active && guest_frame - scene_tail.frame <= 1) {
            // Ordinary submissions can occur before the linear image's EOP. Keep
            // the lesson, but only count the CPU window before the first submit.
            const auto end = scene_tail.first_submit != Clock::time_point{}
                                 ? scene_tail.first_submit : Clock::now();
            if (end - scene_tail.start >= MinSceneTail) {
                scene_tail_streak = HasRecentSceneTail(guest_frame) ? 2 : 1;
            } else {
                scene_tail_streak = 0;
            }
            scene_tail_frame = guest_frame;
        }
        scene_tail = {};
        if (producer_tail.active && guest_frame - producer_tail.frame <= 1) {
            const auto end = producer_tail.first_submit != Clock::time_point{}
                                 ? producer_tail.first_submit : Clock::now();
            if (end - producer_tail.start >= MinSceneTail) {
                const u32 age = guest_frame - producer_frame;
                producer_streak = producer_streak && age > 0 && age <= 4 &&
                                          learned_producer == producer_shader
                                      ? 2 : 1;
                learned_producer = producer_shader;
            } else {
                producer_streak = 0;
            }
            producer_frame = guest_frame;
        }
        producer_tail = {};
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
        // Leave this frame's split for the measured dispatch when a recent
        // lesson matches the actual fenced image.
        return !(scene_tail_streak >= 2 && guest_frame - scene_tail_frame == 1) &&
               lesson.shader == compute_shader && lesson.draw >= MinTailDraws &&
               guest_frame != last_split_frame;
    }

    void Split(u32 guest_frame) noexcept {
        last_split_frame = guest_frame;
    }

    bool CanSubmitScene(u32 guest_frame) noexcept {
        if (draws - scene_boundary_draw < MinSceneDraws ||
            (scene_tail.active && guest_frame - scene_tail.frame <= 1) ||
            (scene_tail_streak != 0 && scene_tail_frame == guest_frame)) {
            return false;
        }
        StartSceneTail(guest_frame);
        return last_split_frame != guest_frame && draws - last_submit >= MinSceneDraws &&
               scene_tail_streak >= 2 && HasRecentSceneTail(guest_frame);
    }

    void StartSceneTail(u32 guest_frame) noexcept {
        scene_tail = {.start = Clock::now(), .frame = guest_frame, .active = true};
    }

    bool PrefersProducer(u32 frame) const noexcept {
        const u32 age = frame - producer_frame;
        return producer_streak >= 2 && age > 0 && age <= 4;
    }

    // Called after recording a dispatch with a binding to the actual readback image.
    // If it is rewritten, start measuring from that later write instead.
    bool CanSubmitProducer(u64 shader, u32 frame) noexcept {
        const bool learned = PrefersProducer(frame) && learned_producer == shader;
        producer_shader = shader;
        producer_tail = {.start = Clock::now(), .frame = frame, .active = true};
        return learned && frame != last_split_frame && draws - last_submit >= MinSceneDraws;
    }

    void RestartProducerTail(u32 guest_frame) noexcept {
        producer_tail = {.start = Clock::now(), .frame = guest_frame, .active = true};
    }

private:
    bool HasRecentSceneTail(u32 guest_frame) const noexcept {
        const u32 age = guest_frame - scene_tail_frame;
        return scene_tail_streak != 0 && age > 0 && age <= 4;
    }

    static constexpr u64 MinPrefixDraws = 576;
    static constexpr u64 MinTailDraws = 384;
    static constexpr u64 MinSceneDraws = 96;
    static constexpr auto MinSceneTail = std::chrono::milliseconds(2);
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
    struct Tail {
        Clock::time_point start{};
        Clock::time_point first_submit{};
        u32 frame = 0;
        bool active = false;
    };
    Tail scene_tail;
    Tail producer_tail;
    u64 scene_boundary_draw = 0;
    u32 scene_tail_frame = 0;
    u32 scene_tail_streak = 0;
    u64 producer_shader = 0;
    u64 learned_producer = 0;
    u32 producer_frame = 0;
    u32 producer_streak = 0;
};

} // namespace Vulkan
