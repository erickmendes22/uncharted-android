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
        graphics = 0;
        splits = 0;
        producer_used = false;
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

    // A pass that wrote a linear image can share a reserved prefix
    // only if its copy is actually recorded. A refused attempt must leave
    // the next compute pass eligible at the same draw count.
    template <class Ready, class Prepare>
    bool TryPrefixCopy(Clock::time_point now, Ready ready, Prepare prepare) {
        const auto previous = last_attempt_draw;
        if (!CanTry(now)) return false;
        if (!ready() || !prepare()) {
            last_attempt_draw = previous;
            return false;
        }
        Split();
        return true;
    }

    // Allow a single verified linear producer even when ordinary
    // prefix pacing has no budget. The caller requires an idle queue.
    bool CanStageProducer() const noexcept {
        return learned && !producer_used;
    }

    template <class Ready, class Prepare>
    bool StageProducer(Ready ready, Prepare prepare) {
        if (!CanStageProducer() || !ready() || !prepare()) return false;
        producer_used = true;
        last_attempt_draw = recorded_draws;
        return true;
    }

    // The previous scene must be substantial and the readback worker must
    // have observed sustained GPU waits. Keep the late compute slots free.
    bool FirstPrefix() const noexcept { return splits == 0; }

    bool GraphicsWindow(unsigned pressure) const noexcept {
        return learned && previous_scene_draws >= 1500 && pressure >= 4 &&
               graphics < 2 && splits < 2 &&
               recorded_draws - boundary_draw < previous_scene_draws * 2 / 3;
    }

    template<class Ready>
    bool TryGraphics(Clock::time_point now, unsigned pressure, Ready ready) {
        if (!GraphicsWindow(pressure)) return false;
        const auto prior = last_attempt_draw;
        if (!CanTry(now)) return false;
        if (!ready()) {
            // A full queue must not suppress the next compute boundary.
            last_attempt_draw = prior;
            return false;
        }
        ++graphics;
        Split();
        return true;
    }

    static constexpr unsigned Pressure(unsigned prior, std::uint64_t wait_us) {
        if (wait_us >= 2000) return prior < 8 ? prior + 1 : 8;
        return prior > 1 ? prior - 2 : 0;
    }

    void Split() noexcept {
        ++splits;
    }

    // Ordinary prefixes must not consume the final heavy-scene slot
    // before half of the previous scene's draw count. Producer copies
    // can still use it immediately.
    bool ReserveLastPrefix() const noexcept {
        return heavy && splits == 6 && recorded_draws - boundary_draw < previous_scene_draws / 2;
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
    unsigned graphics = 0;
    unsigned splits = 0;
    bool producer_used = false;
    bool seen_boundary = false;
    bool learned = false;
    bool heavy = false;
};

} // namespace Vulkan
