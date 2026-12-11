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
        heavy = learned && scene_draws >= 2600;
        previous_scene_draws = scene_draws;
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
        return CanSplit(CurrentPacing());
    }

    bool CanTry(Clock::time_point now) noexcept {
        const auto pacing = CurrentPacing();
        if (!CanSplit(pacing) || now - submit_time < pacing.delay) {
            return false;
        }
        last_attempt_draw = recorded_draws;
        return true;
    }

    void Split() noexcept {
        ++splits;
    }

    bool Heavy() const noexcept {
        return heavy;
    }

    bool Learned() const noexcept {
        return learned;
    }

private:
    static constexpr unsigned MinSceneDraws = 768;

    struct Pacing {
        unsigned budget;
        unsigned draws;
        std::chrono::microseconds delay;
    };

    Pacing CurrentPacing() const noexcept {
        using namespace std::chrono_literals;
        if (heavy) {
            return {7, 128, 900us};
        }
        const auto progress = recorded_draws - boundary_draw;
        // Keep part of the submission budget for commands recorded near the
        // scene's readback. Small early batches can otherwise use it all up.
        if (progress >= previous_scene_draws - previous_scene_draws / 16) {
            return {7, 32, 450us};
        }
        if (progress >= previous_scene_draws - previous_scene_draws / 8) {
            return {6, 96, 700us};
        }
        if (progress >= previous_scene_draws - previous_scene_draws / 3) {
            return {5, 224, 1200us};
        }
        return {3, 224, 1200us};
    }

    bool CanSplit(Pacing pacing) const noexcept {
        return learned && splits < pacing.budget && recorded_draws - submit_draw >= pacing.draws &&
               recorded_draws - last_attempt_draw >= pacing.draws;
    }

    Clock::time_point submit_time{};
    uint64_t recorded_draws = 0;
    uint64_t boundary_draw = 0;
    uint64_t previous_scene_draws = 0;
    uint64_t submit_draw = 0;
    uint64_t last_attempt_draw = 0;
    unsigned splits = 0;
    bool seen_boundary = false;
    bool learned = false;
    bool heavy = false;
};

} // namespace Vulkan
