// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>

namespace Vulkan {

// Submit completed passes during a heavy scene, without touching readback publication.
// Owned by the graphics recording scheduler, under the same ordering as the draw count.
class SceneSubmit {
public:
    using Clock = std::chrono::steady_clock;

    void SceneReadback() noexcept {
        const auto scene_draws = recorded_draws - boundary_draw;
        learned = seen_boundary && scene_draws >= MinSceneDraws;
        seen_boundary = true;
        boundary_draw = recorded_draws;
        last_attempt_draw = recorded_draws;
        splits = 0;
    }

    void DrawRecorded() noexcept {
        ++recorded_draws;
    }

    void Submitted(Clock::time_point now = Clock::now()) noexcept {
        submit_draw = recorded_draws;
        submit_time = now;
    }

    bool NeedsTimeCheck() const noexcept {
        return learned && splits < MaxSplits && recorded_draws - submit_draw >= MinDraws &&
               recorded_draws - last_attempt_draw >= MinDraws;
    }

    bool CanTry(Clock::time_point now) noexcept {
        if (!NeedsTimeCheck() || now - submit_time < MinAge) {
            return false;
        }
        last_attempt_draw = recorded_draws;
        return true;
    }

    void Split() noexcept {
        ++splits;
    }

private:
    static constexpr unsigned MinSceneDraws = 768;
    static constexpr unsigned MinDraws = 320;
    static constexpr unsigned MaxSplits = 3;
    static constexpr auto MinAge = std::chrono::microseconds{1800};

    Clock::time_point submit_time{};
    uint64_t recorded_draws = 0;
    uint64_t boundary_draw = 0;
    uint64_t submit_draw = 0;
    uint64_t last_attempt_draw = 0;
    unsigned splits = 0;
    bool seen_boundary = false;
    bool learned = false;
};

} // namespace Vulkan
