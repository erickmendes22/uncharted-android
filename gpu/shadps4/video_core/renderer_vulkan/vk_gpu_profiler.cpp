// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "bbport_settings.h"
#include "core/emulator_settings.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("BB_GPU_PROFILE");
    if (!env || env[0] != '1' || instance_ptr) {
        return;
    }
    auto* profiler = new GpuProfiler(instance, scheduler);
    if (profiler->pool) {
        instance_ptr = profiler;
    } else {
        delete profiler;
    }
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_)
    : device{instance.GetDevice()}, scheduler{scheduler_},
      readback_mode{BbSettings::Get().spider_man &&
                    EmulatorSettings.IsReadbackLinearImagesEnabled()} {
    const auto physical_device = instance.GetPhysicalDevice();
    const auto queues = physical_device.getQueueFamilyProperties();
    const u32 timestamp_bits = queues[instance.GetGraphicsQueueFamilyIndex()].timestampValidBits;
    if (timestamp_bits == 0) {
        std::printf("GPU profile: timestamp queries unavailable on the graphics queue\n");
        return;
    }
    timestamp_mask = ~u64{0} >> (64 - timestamp_bits);
    const vk::QueryPoolCreateInfo info = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = readback_mode ? ReadbackQueries : NumSlices * SliceQueries,
    };
    auto [result, queries] = device.createQueryPoolUnique(info);
    if (result != vk::Result::eSuccess) {
        std::printf("GPU profile: could not create the timestamp query pool (%d)\n", int(result));
        return;
    }
    pool = std::move(queries);
    period_ns = physical_device.getProperties().limits.timestampPeriod;
    if (readback_mode) {
        std::printf("GPU profile: readback sampling on (timestamp period %.2f ns)\n", period_ns);
        return;
    }
    device.resetQueryPool(*pool, 0, NumSlices * SliceQueries);
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns)\n", period_ns);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    std::scoped_lock lock{mutex};
    if (readback_mode) {
        // Keep the last query free for the boundary immediately before the copy.
        const u32 limit = ReadbackQueries - (key != ReadbackEnd);
        if (readback_used >= limit) {
            readback_truncated = true;
            return;
        }
        const u32 query = readback_used++;
        readback_keys[query] = key;
        current = key;
        scheduler.EndRendering();
        scheduler.Record([queries = *pool, query](vk::CommandBuffer cmd) {
            cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, queries, query);
        });
        return;
    }
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    scheduler.EndRendering();
    current = key;
    // g2-arm64: the query and its label are taken when the command reaches the command buffer
    // (the Vulkan recording thread, in stream order). The GPU command thread and the draw
    // recording thread both mark segments: queries taken in call order came out of order, and
    // those intervals were dropped (about half of the GPU's time went uncounted).
    scheduler.Record([this, key](vk::CommandBuffer cmdbuf) { Stamp(cmdbuf, key); });
}

void GpuProfiler::Stamp(vk::CommandBuffer cmdbuf, u64 key) {
    std::scoped_lock lock{mutex};
    if (used[slice] + 1 >= SliceQueries) {
        return; // the frame's slice is full: the rest of the frame goes to the last label
    }
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *pool, query);
}

void GpuProfiler::BeginFrame() {
    if (readback_mode) {
        return;
    }
    std::scoped_lock lock{mutex};
    scheduler.EndRendering();
    // g2-arm64: in stream order too; the open segment goes on in the next frame's slice.
    scheduler.Record([this, label = Current()](vk::CommandBuffer cmdbuf) { NextSlice(cmdbuf, label); });
}

GpuProfiler* GpuProfiler::ForReadback(const Scheduler& scheduler) noexcept {
    auto* profiler = instance_ptr;
    return profiler && profiler->readback_mode && profiler->Records(&scheduler) ? profiler
                                                                               : nullptr;
}

void GpuProfiler::BeforeReadbackCopy() {
    if (readback_active.exchange(false, std::memory_order_relaxed)) {
        WriteTimestamp(ReadbackEnd);
    }
}

void GpuProfiler::AfterReadbackWait(u64 host_wait_ns, u64 total_draws) {
    std::scoped_lock lock{mutex};
    const u64 draws = total_draws - previous_readback_draws;
    previous_readback_draws = total_draws;
    if (readback_remaining != 0) {
        CollectReadbackSample(host_wait_ns, draws);
        --readback_remaining;
        if (readback_remaining != 0) {
            StartReadbackSample();
        } else {
            next_readback_sample = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        }
        return;
    }
    if (++readback_batches < 64 || draws > 800 || host_wait_ns < 8'000'000 ||
        std::chrono::steady_clock::now() < next_readback_sample) {
        return;
    }
    readback_remaining = ReadbackBurst;
    StartReadbackSample();
}

void GpuProfiler::StartReadbackSample() {
    readback_used = 0;
    readback_truncated = false;
    described.clear();
    described.emplace(ReadbackStart, "start to first pass");
    scheduler.EndRendering();
    scheduler.Record([queries = *pool](vk::CommandBuffer cmd) {
        cmd.resetQueryPool(queries, 0, ReadbackQueries);
    });
    WriteTimestamp(ReadbackStart);
    readback_active.store(true, std::memory_order_relaxed);
}

void GpuProfiler::CollectReadbackSample(u64 host_wait_ns, u64 draws) {
    if (readback_used < 2 || readback_keys[readback_used - 1] != ReadbackEnd) {
        return;
    }
    std::array<u64, ReadbackQueries> timestamps{};
    const auto result = device.getQueryPoolResults(
        *pool, 0, readback_used, readback_used * sizeof(u64), timestamps.data(), sizeof(u64),
        vk::QueryResultFlagBits::e64);
    if (result != vk::Result::eSuccess) {
        std::printf("Spider-Man GPU before readback: timestamp results unavailable (%d)\n",
                    int(result));
        return;
    }
    std::unordered_map<u64, double> costs;
    double total_ms = 0.0;
    for (u32 i = 0; i + 1 < readback_used; ++i) {
        const u64 ticks = (timestamps[i + 1] - timestamps[i]) & timestamp_mask;
        const double ms = ticks * period_ns * 1.e-6;
        if (ms > 10'000.0) {
            std::printf("Spider-Man GPU before readback: invalid timestamp order\n");
            return;
        }
        // The part after the last recorded pass is unknown when the query pool fills.
        const u64 label = readback_truncated && i + 2 == readback_used ? 0 : readback_keys[i];
        costs[label] += ms;
        total_ms += ms;
    }
    std::vector<std::pair<u64, double>> sorted(costs.begin(), costs.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string top;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 5); ++i) {
        const auto& [key, ms] = sorted[i];
        const auto label = described.find(key);
        top += fmt::format(" | {:.3f} ms {}", ms,
                           label == described.end() ? "unattributed" : label->second.c_str());
    }
    std::printf("Spider-Man GPU before readback: %llu draws, %.3f ms host wait, "
                "%.3f ms between GPU timestamps, %u intervals%s%s\n",
                static_cast<unsigned long long>(draws), host_wait_ns * 1.e-6, total_ms,
                readback_used - 1, readback_truncated ? " (query limit reached)" : "",
                top.c_str());
}

void GpuProfiler::NextSlice(vk::CommandBuffer cmdbuf, u64 label) {
    std::scoped_lock lock{mutex};
    // Close the frame: one more timestamp without a label.
    if (used[slice] > 0 && used[slice] < SliceQueries) {
        const u32 query = slice * SliceQueries + used[slice]++;
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *pool, query);
        pending[slice] = true;
    }
    slice = (slice + 1) % NumSlices;
    // The oldest slice: its frame was submitted eight profiler frames ago.
    if (pending[slice]) {
        Collect(slice);
    }
    if (used[slice]) {
        device.resetQueryPool(*pool, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    if (label) {
        Stamp(cmdbuf, label);
    }
    Print();
}

void GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // Four frames on this is complete unless the GPU lags that far. g2-arm64: no wait (a
    // timestamp recorded out of slot order may never come): an incomplete frame is skipped.
    const auto result = device.getQueryPoolResults(
        *pool, which * SliceQueries, count, count * sizeof(u64), stamps.data(), sizeof(u64),
        vk::QueryResultFlagBits::e64);
    if (result != vk::Result::eSuccess) {
        ++skipped;
        return;
    }
    std::vector<Gap> gaps;
    for (u32 i = 0; i + 1 < count; ++i) {
        if (stamps[i + 1] < stamps[i]) {
            ++out_of_order;
            continue;
        }
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
        if (keys[which][i] == IdleKey) {
            const size_t bucket = std::ranges::upper_bound(IdleBounds, ms) - IdleBounds.begin();
            idle_lengths[bucket].ms += ms;
            ++idle_lengths[bucket].segments;
            gaps.push_back({ms, i > 0 ? keys[which][i - 1] : 0,
                            i + 2 < count ? keys[which][i + 1] : 0, u32(gaps.size())});
        }
    }
    last_gap_count = u32(gaps.size());
    std::ranges::sort(gaps, [](const Gap& a, const Gap& b) { return a.ms > b.ms; });
    gaps.resize(std::min<size_t>(gaps.size(), 6));
    last_gaps = std::move(gaps);
    ++frames;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5) || frames == 0) {
        return;
    }
    window = now;
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
    }
    // g2-arm64: a profiler frame runs from one display pass to the next (U1 has more than one
    // per guest frame); ms per second divided by the frame rate is ms per guest frame.
    const double secs = std::chrono::duration<double>(now - window_start).count();
    window_start = now;
    std::printf("GPU profile: %.2f ms/frame over %llu frames (%.0f ms/s), %zu labels; frames not "
                "ready %llu, intervals out of order %llu\n",
                sum / frames, static_cast<unsigned long long>(frames), sum / secs, sorted.size(),
                static_cast<unsigned long long>(skipped),
                static_cast<unsigned long long>(out_of_order));
    skipped = out_of_order = 0;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 30); ++i) {
        const auto& [key, total] = sorted[i];
        std::printf("  %6.3f ms/frame %5.1f/frame  %s\n", total.ms / frames,
                    double(total.segments) / frames, described[key].c_str());
    }
    std::printf("  idle gaps by length (ms: count/frame, ms/frame):");
    for (size_t b = 0; b < idle_lengths.size(); ++b) {
        if (b < IdleBounds.size()) {
            std::printf(" <%g: %.1f, %.2f;", IdleBounds[b], double(idle_lengths[b].segments) / frames,
                        idle_lengths[b].ms / frames);
        } else {
            std::printf(" >=%g: %.1f, %.2f\n", IdleBounds.back(),
                        double(idle_lengths[b].segments) / frames, idle_lengths[b].ms / frames);
        }
    }
    std::printf("  longest idle gaps of the last frame (%u gaps):\n", last_gap_count);
    const auto name = [this](u64 key) { return key ? described[key].c_str() : "(frame edge)"; };
    for (const auto& gap : last_gaps) {
        std::printf("    %6.3f ms (#%u) after: %s | before: %s\n", gap.ms, gap.index, name(gap.before),
                    name(gap.after));
    }
    idle_lengths = {};
    totals.clear();
    frames = 0;
}

} // namespace Vulkan
