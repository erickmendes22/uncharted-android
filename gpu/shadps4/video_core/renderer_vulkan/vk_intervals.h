// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <chrono>
#include <cstdint>
namespace Vulkan {
// Recorder-owned. Count ordinary submissions as well as early graphics passes.
class LinearIntervals {
    using U = std::uint64_t;
    using Clock = std::chrono::steady_clock;
    U draws{}, last{}, span[2]{}, previous[2]{};
    unsigned next = 2, submissions{};
    Clock::time_point last_time{};
public:
    static unsigned Pressure(unsigned old, std::uint64_t us) noexcept {
        if (us >= 3500) return 8;
        if (us >= 1800) return old < 7 ? old + 2 : 8;
        return old ? old - 1 : 0;
    }
    void Draw() noexcept { ++draws; }
    void Boundary(bool fence) noexcept {
        const unsigned kind = fence;
        if (kind == next) {
            previous[kind] = span[kind];
            span[kind] = draws;
        } else {
            span[0] = span[1] = previous[0] = previous[1] = 0;
        }
        next = kind ^ 1;
        draws = last = submissions = 0;
        last_time = Clock::now();
    }
    void Submit() noexcept {
        if (last != draws) ++submissions;
        last = draws;
        last_time = Clock::now();
    }
    bool Due(unsigned pressure) const noexcept {
        if (next != 1 || pressure < 4) return false;
        const auto n = span[next], p = previous[next];
        if (n < 512 || n > 8192 || p * 8 < 7 * n || p * 8 > 9 * n) return false;
        if (draws * 100 > n * 96) return false;
        // Short scenes only need a single initial pass on an empty queue.
        if (n < 1450) return !submissions && draws >= 48 && draws * 3 <= n;
        if (draws - last < 96) return false;
        // Preserve capacity for long tail passes even if the first passes are CPU-bound.
        return submissions < 1 + draws * 6 / n;
    }
    template<class Queue> bool Take(unsigned pressure, Queue depth) {
        if (!Due(pressure)) return false;
        using namespace std::chrono_literals;
        const auto elapsed = Clock::now() - last_time;
        const bool short_scene = span[next] < 1450;
        if (elapsed < (short_scene ? 650us : 1100us)) return false;
        const auto pending = depth();
        if (pending > 1 || (pending && (short_scene || elapsed < 1950us))) return false;
        Submit();
        return true;
    }
};
}
