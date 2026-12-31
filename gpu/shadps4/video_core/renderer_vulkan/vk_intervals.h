// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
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
        if (n < 512 || n > 8192) return false;
        if (n < 1024 && p >= 512 && p < 1024) {
            // Keep a single early opportunity when two short scenes vary.
            return !submissions && draws >= 48 && draws * 2 <= n;
        }
        if (n < 1450) {
            if (p * 8 < 7 * n || p * 8 > 9 * n)
                return n >= 1024 && p >= 1024 && p <= 8192 &&
                       submissions < 8 && draws >= last + 144 && draws < 8192;
            return !submissions && draws >= 48 && draws * 3 <= n;
        }
        // Long scenes: limit work in flight by actual GPU progress. The
        // previous scene length cannot predict the final dispatch reliably.
        if (p < 1024 || p > 8192 || draws >= 8192 || submissions >= 11) return false;
        // Track progress in draw space so a succession of short prefixes
        // cannot exhaust all queue slots before the readback.
        if (!last) return draws >= 64;
        // Avoid back-to-back small dispatches after a short first pass.
        if (last < n / 10) return draws >= last + 112;
        if (submissions >= 2 + 9 * draws / n) return false;
        return draws >= last + (draws * 3 >= 2 * n ? 48 : 96);
    }
    bool ComputeBoundary(bool producer, bool scene, bool skin, bool capture) const noexcept {
        return !producer && !scene && !skin && !capture && next == 1 &&
               ((span[1] >= 1450 && span[1] <= 8192 && previous[1] >= 1024 &&
                 previous[1] <= 8192 && draws >= last + (last ? 48 : 64)) ||
                (span[1] >= 512 && span[1] < 1024 && !submissions && draws >= 48));
    }
    template<class Queue> bool Take(unsigned pressure, Queue depth) {
        if (!Due(pressure)) return false;
        using namespace std::chrono_literals;
        const auto elapsed = Clock::now() - last_time;
        const bool short_scene = span[next] < 1450;
        const bool late = !short_scene && draws * 3 >= span[next] * 2;
        const bool tail = late && draws * 8 >= span[next] * 7;
        // Idle device: replenish early. With an outstanding pass,
        // amortize submit cost over a larger batch before another kick.
        const bool startup = !short_scene && last < span[next] / 10;
        if (elapsed < (startup ? 320us : tail ? 310us : late ? 580us :
                       short_scene ? 650us : 980us)) return false;
        const auto pending = depth();
        if (pending > 1) return false;
        if (!pending && !short_scene && !startup && !late &&
            draws < last + span[next] / 10 && elapsed < 1500us) return false;
        if (pending) {
            if (short_scene || elapsed < (tail ? 410us : late ? 850us : 1450us)) return false;
            const U n = span[next];
            const U remaining = n > last ? n - last : 0;
            const U stride = std::clamp<U>(remaining / 4, 48, n / 7);
            if (draws < last + stride) return false;
        }
        Submit();
        return true;
    }
};
}
