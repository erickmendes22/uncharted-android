// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_GPU_PROFILE=1 — GPU time per render pass, dispatch and upscaler run. A timestamp is
// written where each of them starts (and at the frame end); the time to the next timestamp is
// charged to its label, barriers and copies recorded in between included. Results are read four
// frames later and printed every 5 s: GPU ms per frame by label.

#pragma once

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
        auto* profiler = instance_ptr;
        return profiler && (!profiler->readback_mode || profiler->readback_active.load(
                                                               std::memory_order_relaxed))
                   ? profiler
                   : nullptr;
    }
    static void Init(const Instance& instance, Scheduler& scheduler);
    static GpuProfiler* ForReadback(const Scheduler& scheduler) noexcept;
    void BeforeReadbackCopy();
    bool ReadbackSamplePending() const noexcept {
        return readback_remaining != 0;
    }
    void AfterReadbackWait(u64 host_wait_ns, u64 total_draws);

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
        return current.load(std::memory_order_relaxed);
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

private:
    GpuProfiler(const Instance& instance, Scheduler& scheduler);
    void WriteTimestamp(u64 key);
    /// g2-arm64: on the thread recording the command buffer, in stream order.
    void Stamp(vk::CommandBuffer cmdbuf, u64 key);
    void NextSlice(vk::CommandBuffer cmdbuf, u64 label);
    void Collect(u32 slice);
    void Print();
    void StartReadbackSample();
    void CollectReadbackSample(u64 host_wait_ns, u64 draws);

    static constexpr u32 NumSlices = 8; // g2-arm64: two profiler frames a guest frame (U1)
    static constexpr u32 SliceQueries = 4096;
    static constexpr u32 ReadbackQueries = 512;
    static constexpr u32 ReadbackBurst = 4;
    static constexpr u64 ReadbackStart = 0x5B318ull;
    static constexpr u64 ReadbackEnd = 0x5B319ull;
    static inline GpuProfiler* instance_ptr = nullptr;

    vk::Device device;
    Scheduler& scheduler;
    vk::UniqueQueryPool pool;
    double period_ns = 1.0;
    const bool readback_mode;
    u64 timestamp_mask = ~u64{0};
    std::atomic<bool> readback_active{false};
    std::chrono::steady_clock::time_point next_readback_sample{};
    u64 previous_readback_draws = 0;
    u32 readback_batches = 0;
    u32 readback_remaining = 0;
    u32 readback_used = 0;
    bool readback_truncated = false;
    std::array<u64, ReadbackQueries> readback_keys{};
    u32 slice = 0;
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
    std::atomic<u64> current{0};
    u64 skipped = 0, out_of_order = 0; // g2-arm64
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
};

} // namespace Vulkan
