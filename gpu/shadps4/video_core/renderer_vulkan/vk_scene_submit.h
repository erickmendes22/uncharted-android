// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace Vulkan {

// Qualify early submissions on full guest flip intervals. Only the flip
// owner mutates this state. The recorder consumes a separate atomic flag.
class SceneTrial {
public:
    using Clock = std::chrono::steady_clock;
    bool Next(std::uint32_t frame, std::uint64_t draws, unsigned pressure,
              Clock::time_point now) {
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - last).count();
        const bool sequential = frame == previous + 1;
        previous = frame;
        last = now;
        if (cooldown) { --cooldown; return false; }
        if (frame < 600 || draws < 1500 || !sequential || us < 1000 || us > 100000 ||
            (anchor && (draws < anchor - anchor/16 || draws > anchor + anchor/16))) {
            Reset();
            return false;
        }
        if (!anchor) {
            if (pressure < 4) return false;
            anchor = draws;
        }
        if (accepted) {
            if (us > reference + 2000 || pressure < 2) ++slow;
            else slow = 0;
            if (slow >= 4 || --accepted == 0) {
                Reset();
                cooldown = 120;
                return false;
            }
            return true;
        }
        // ABBA: omit four transition frames per block. Reject changes in
        // workload, a worse p95, or either comparison below four milliseconds.
        if (offset >= 4) {
            times[block][offset-4] = us;
            counts[block] += draws;
        }
        if (++offset == 36) {
            std::sort(times[block].begin(), times[block].end());
            offset = 0;
            if (++block == 4) {
                bool ok = true;
                for (unsigned i : {0u,3u}) {
                    const auto j = i == 0 ? 1u : 2u;
                    ok = ok && counts[j]*100 >= counts[i]*98 && counts[j]*100 <= counts[i]*102 &&
                         times[i][16] >= times[j][16]+4000 && times[j][30] <= times[i][30] &&
                         times[j][31] <= times[i][31];
                }
                if (!ok) { Reset(); cooldown = 600; return false; }
                reference = (times[0][16]+times[3][16])/2;
                accepted = 600;
                return true;
            }
        }
        return block == 1 || block == 2;
    }
private:
    void Reset() {
        block = offset = accepted = slow = 0;
        anchor = 0;
        counts = {};
    }
    std::array<std::array<std::int64_t,32>,4> times{};
    std::array<std::uint64_t,4> counts{};
    unsigned block{}, offset{}, accepted{}, slow{}, cooldown{};
    std::uint32_t previous{};
    std::uint64_t anchor{};
    std::int64_t reference{};
    Clock::time_point last{};
};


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
    // First eligible pass after each surface. Only consume the slot
    // after a verified transfer. R32 is independent of the R16 boundary.
    bool LinearWindow(unsigned pressure) const noexcept {
        return learned && previous_scene_draws >= 1500 && pressure >= 4 &&
               linear_count < 2 && (!linear_count || recorded_draws - staged_draw >= 64) &&
               recorded_draws - boundary_draw <
                   previous_scene_draws - (linear_count ? 96 : previous_scene_draws / 8);
    }
    static constexpr bool LinearQueueReady(std::uint64_t next, std::uint64_t done) {
        return next > done && next - done <= 3;
    }
    void LinearBoundary() noexcept { linear_count = 0; }
    template<class Ready, class Prepare>
    bool StageLinear(unsigned pressure, Ready ready, Prepare prepare) {
        if (!LinearWindow(pressure) || !ready() || !prepare()) return false;
        // PrepareSpiderSceneReadback(true) rejects an unchanged watched image.
        // The prior staging lease remains valid through its own completion.
        ++linear_count;
        staged_draw = recorded_draws;
        last_attempt_draw = recorded_draws;
        return true;
    }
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
    unsigned linear_count{};
    std::uint64_t staged_draw{};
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
