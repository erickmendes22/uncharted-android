// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_GPU_PROFILE=1 — GPU time per render pass, dispatch and upscaler run. A timestamp is
// written where each of them starts (and at the frame end); the time to the next timestamp is
// charged to its label, barriers and copies recorded in between included. Results are read four
// frames later and printed every 5 s: GPU ms per frame by label.

#pragma once

#include "elden_pair.h"
#include <array>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

class GpuProfiler {
    std::recursive_mutex mutex;

public:
    /// g2-arm64: the label of the GPU's wait between two submissions (Scheduler::SubmitExecution).
    static constexpr u64 IdleKey = 0x5B317ull;

    /// The profiler when BB_GPU_PROFILE=1, else null.
    static GpuProfiler* Get() noexcept {
        return instance_ptr && instance_ptr->sample_active.load(std::memory_order_relaxed)
            ? instance_ptr : nullptr;
    }
    static GpuProfiler* GetForFrameBoundary() noexcept { return instance_ptr; }
    static void Init(const Instance& instance, Scheduler& scheduler);

    /// Starts a segment labelled `key`; `describe` names it the first time the key is seen.
    template <typename Describe>
    void Mark(u64 key, Describe&& describe) {
        std::scoped_lock lock{mutex};
        if (!described.contains(key)) {
            described.emplace(key, describe());
        }
        WriteTimestamp(key);
    }

    /// The label of the open segment, for Resume after a nested segment (transfers).
    [[nodiscard]] u64 Current() const noexcept {
        return current;
    }
    /// Continues the segment of `key` (a label seen before) where a nested one ends.
    void Resume(u64 key) {
        WriteTimestamp(key);
    }

    /// Whether `other` is the scheduler it records into (the presenter has its own).
    [[nodiscard]] bool Records(const Scheduler* other) const noexcept {
        return other == &scheduler;
    }

    /// At the display pass: closes the frame's last segment, reads an old frame's results.
    void BeginFrame();
    // Pair by guest work. Mark count is itself changed by pass fusion.
    void EligibleCopy() { ++eligible; }
    void GuestWork() { ++guest_work; }

private:
    GpuProfiler(const Instance& instance, Scheduler& scheduler, u32 stride);
    unsigned guest_work{}, eligible{};
    bool control_recording{}, started{};
    void WriteTimestamp(u64 key);
    /// g2-arm64: on the thread recording the command buffer, in stream order.
    void Stamp(vk::CommandBuffer cmdbuf, u64 key);
    void NextSlice(vk::CommandBuffer cmdbuf, u64 label, EldenPair::Choice choice, unsigned work, unsigned copies);
    bool Collect(u32 slice);
    void Print();

    static constexpr u32 NumSlices = 8; // g2-arm64: two profiler frames a guest frame (U1)
    static constexpr u32 SliceQueries = 4096;
    static inline GpuProfiler* instance_ptr = nullptr;

    vk::Device device;
    Scheduler& scheduler;
    vk::UniqueQueryPool pool;
    double period_ns = 1.0;
    u32 slice = 0;
    const u32 sample_stride;
    std::atomic<bool> sample_active{false};
    u64 frame_index = 0;
    // Sample adjacent intervals in both orders. The control keeps only the
    // first mark, boundaries of idle gaps and the end of the interval.
    std::array<bool, NumSlices> is_control{};
    std::array<EldenPair::Choice, NumSlices> tags{};
    std::array<unsigned, NumSlices> loads{}, opportunities{};
    unsigned marks{};
    EldenPair::Pairs pairs;
    u64 controls{}, control_marks{}, detail_marks{};
    double control_ms{}, control_gap{}, detail_gap{};
    std::array<std::vector<u64>, NumSlices> keys; ///< label of each timestamp but the last
    std::array<u32, NumSlices> used{};
    std::array<bool, NumSlices> pending{};
    std::unordered_map<u64, std::string> described;
    struct Total {
        double ms = 0;
        u64 segments = 0;
    };
    std::unordered_map<u64, Total> totals;
    /// g2-arm64: idle gaps between submissions by length (ms bounds below), and the longest
    /// gaps of the last collected frame with the labels around them (where the GPU waits).
    static constexpr std::array<double, 6> IdleBounds{0.05, 0.2, 0.5, 1.0, 2.0, 4.0};
    std::array<Total, IdleBounds.size() + 1> idle_lengths{};
    struct Gap {
        double ms;
        u64 before, after;
        u32 index; ///< the gap's place among the frame's gaps
    };
    std::vector<Gap> last_gaps;
    u32 last_gap_count = 0;
    u64 frames = 0;
    u64 current = 0;
    u64 skipped = 0, out_of_order = 0; // g2-arm64
    u64 dropped_marks = 0, discarded_samples = 0;
    std::array<bool, NumSlices> truncated{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
};

} // namespace Vulkan
