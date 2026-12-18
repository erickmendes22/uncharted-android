// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/elden_workload.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("BB_GPU_PROFILE");
    if (!env || (env[0] != '1' && std::string_view(env) != "sample") || instance_ptr) {
        return;
    }
    instance_ptr = new GpuProfiler(instance, scheduler, env[0] == '1' ? 1u : 16u);
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_, u32 stride)
    : device{instance.GetDevice()}, scheduler{scheduler_}, sample_stride{stride},
      sample_active{stride == 1} {
    const vk::QueryPoolCreateInfo info = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = NumSlices * SliceQueries,
    };
    pool = Check<"create timestamp query pool">(device.createQueryPoolUnique(info));
    device.resetQueryPool(*pool, 0, NumSlices * SliceQueries);
    period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns, 1/%u display intervals)\n",
                period_ns, sample_stride==16 && EldenCandidate::Standalone("BB_ELDEN_LIGHT_PROFILE") ? 64u : sample_stride);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    std::scoped_lock lock{mutex};
    const auto previous = current;
    current = key;
    if (control_recording && started && key != IdleKey && previous != IdleKey) return;
    started = true;
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    scheduler.EndRendering(BbStats::RenderBreak::Profile);
    // g2-arm64: the query and its label are taken when the command reaches the command buffer
    // (the Vulkan recording thread, in stream order). The GPU command thread and the draw
    // recording thread both mark segments: queries taken in call order came out of order, and
    // those intervals were dropped (about half of the GPU's time went uncounted).
    scheduler.Record([this, key](vk::CommandBuffer cmdbuf) { Stamp(cmdbuf, key); });
}

void GpuProfiler::Stamp(vk::CommandBuffer cmdbuf, u64 key) {
    std::scoped_lock lock{mutex};
    if (pending[slice] || used[slice] + 1 >= SliceQueries) {
        ++dropped_marks;
        // Do not silently charge the rest of the frame to the final label.
        if (!pending[slice]) truncated[slice] = true;
        return;
    }
    if (is_control[slice] && !keys[slice].empty() &&
        key != IdleKey && keys[slice].back() != IdleKey) return;
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *pool, query);
}

void GpuProfiler::BeginFrame() {
    std::scoped_lock lock{mutex};
    const bool was_active = sample_active.load(std::memory_order_relaxed);
    const auto frame = frame_index++;
    static const bool light = EldenCandidate::Standalone("BB_ELDEN_LIGHT_PROFILE");
    const auto choice = sample_stride == 16
        ? EldenPair::Profile(frame, EldenPair::Enabled(), light)
        : EldenPair::Choice{0,true,false,true};
    const bool next_active = choice.sample;
    const auto work = frame_work;
    frame_work = {};
    if (was_active) {
        scheduler.EndRendering(BbStats::RenderBreak::Profile);
        scheduler.Record([this, label = sample_stride == 1 ? current : 0,
                          choice, work](vk::CommandBuffer cmdbuf) {
            NextSlice(cmdbuf, label, choice, work);
        });
    } else if (next_active) {
        scheduler.Record([this,choice](vk::CommandBuffer) {
            std::scoped_lock guard{mutex};
            if (!pending[slice]) {
                is_control[slice] = choice.control;
                tags[slice] = choice;
            }
        });
    }
    control_recording = choice.control;
    // Compare only the new GPU path. Keep the 0.2.16 optimizations in both arms.
    EldenCandidate::gpu_trial.store(choice.optimized, std::memory_order_relaxed);
    EldenPair::candidate.store(EldenCandidate::Enabled() || choice.optimized, std::memory_order_relaxed);
    started = false;
    if (sample_stride != 1) current = 0;
    sample_active.store(next_active, std::memory_order_relaxed);
}

void GpuProfiler::NextSlice(vk::CommandBuffer cmdbuf, u64 label, EldenPair::Choice choice, EldenDelivery::Work work) {

    std::scoped_lock lock{mutex};
    // Close the frame: one more timestamp without a label.
    if (!pending[slice] && used[slice] > 0 && used[slice] < SliceQueries) {
        const u32 query = slice * SliceQueries + used[slice]++;
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *pool, query);
        pending[slice] = true;
        loads[slice] = work;
    }
    slice = (slice + 1) % NumSlices;
    // The oldest slice: its frame was submitted eight profiler frames ago.
    if (pending[slice] && !Collect(slice)) {
        // Never host-reset a query still in flight. This slice is unavailable
        // until a subsequent rotation; timestamps for this interval are skipped.
        Print();
        return;
    }
    if (used[slice]) {
        device.resetQueryPool(*pool, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    truncated[slice] = false;
    is_control[slice] = choice.control;
    tags[slice] = choice;
    if (label) {
        Stamp(cmdbuf, label);
    }
    Print();
}

bool GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // Four frames on this is complete unless the GPU lags that far. g2-arm64: no wait (a
    // timestamp recorded out of slot order may never come): an incomplete frame is skipped.
    const auto result = device.getQueryPoolResults(
        *pool, which * SliceQueries, count, count * sizeof(u64), stamps.data(), sizeof(u64),
        vk::QueryResultFlagBits::e64);
    if (result != vk::Result::eSuccess) {
        ++skipped;
        return false;
    }
    if (truncated[which] || keys[which].size() + 1 != count) {
        ++discarded_samples;
        return true;
    }
    if (!std::ranges::is_sorted(stamps)) {
        ++out_of_order;
        ++discarded_samples;
        return true;
    }
    if (is_control[which]) {
        const double prev_gap = control_gap;
        ++controls;
        control_marks += count;
        control_ms += double(stamps.back() - stamps.front()) * period_ns / 1e6;
        for (u32 i = 0; i + 1 < count; ++i) {
            if (keys[which][i] == IdleKey)
                control_gap += double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        }
        const double gap = control_gap - prev_gap;
        pairs.Add({tags[which], double(stamps.back()-stamps.front())*period_ns/1e6-gap,
                   gap, loads[which]}, true);
        return true;
    }
    detail_marks += count;
    std::vector<Gap> gaps;
    for (u32 i = 0; i + 1 < count; ++i) {
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
        if (keys[which][i] == IdleKey) {
            detail_gap += ms;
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
    return true;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5)) return;
    if (!frames) {
        if (discarded_samples || dropped_marks || skipped) {
            std::printf("GPU profile quality: no valid samples, discarded %llu dropped marks %llu not ready %llu\n",
                        static_cast<unsigned long long>(discarded_samples),
                        static_cast<unsigned long long>(dropped_marks),
                        static_cast<unsigned long long>(skipped));
            discarded_samples = dropped_marks = skipped = out_of_order = 0;
            window = window_start = now;
        }
        return;
    }
    window = now;
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
    }
    pairs.Report("draw_active_est");
    if (controls) {
        std::printf("ER216 sampled GPU intervals: control=%llu marks=%.1f active_est=%.3f gap=%.3f "
                    "detailed=%llu marks=%.1f active_est=%.3f gap=%.3f ms/interval\n",
                    static_cast<unsigned long long>(controls), double(control_marks) / controls,
                    (control_ms - control_gap) / controls, control_gap / controls,
                    static_cast<unsigned long long>(frames), double(detail_marks) / frames,
                    (sum - detail_gap) / frames, detail_gap / frames);
    }
    controls = control_marks = detail_marks = 0;
    control_ms = control_gap = detail_gap = 0;
    // g2-arm64: a profiler frame runs from one display pass to the next (U1 has more than one
    // per guest frame); ms per second divided by the frame rate is ms per guest frame.
    const double secs = std::chrono::duration<double>(now - window_start).count();
    window_start = now;
    std::printf("GPU profile: %.2f ms/sampled display interval over %llu samples (%.0f sampled ms/s), %zu labels; frames not "
                "ready %llu, intervals out of order %llu\n",
                sum / frames, static_cast<unsigned long long>(frames), sum / secs, sorted.size(),
                static_cast<unsigned long long>(skipped),
                static_cast<unsigned long long>(out_of_order));
    std::printf("GPU profile quality: stride 1/%u, window %.2f s, valid %llu, discarded %llu, dropped marks %llu (incomplete samples excluded)\n",
                sample_stride==16 && EldenCandidate::Standalone("BB_ELDEN_LIGHT_PROFILE") ? 64u : sample_stride, secs, static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(discarded_samples), static_cast<unsigned long long>(dropped_marks));
    skipped = out_of_order = discarded_samples = dropped_marks = 0;
    std::array<Total, static_cast<unsigned>(EldenWorkload::GpuLoad::Count)> workload{};
    Total shadow_atlas{}, other_depth{};
    constexpr std::array<std::string_view,4> hot_hashes{"455f6cb8","9c0e8998","b572822e","8fb80459"};
    std::array<Total,4> hot_ps{};
    for (const auto& [key,total] : sorted) {
        if ((described[key] == "ER215 SDR transfer" || described[key] == "ER215 SDR shader" ||
             described[key].starts_with("dispatch cs 00000000d32275e0 (")) &&
            total.segments) {
            std::printf("%s: %.4f ms/pass over %llu segments, %.4f ms/sampled interval\n",
                        described[key].c_str(), total.ms / total.segments,
                        static_cast<unsigned long long>(total.segments), total.ms / frames);
        }
        const auto classification = EldenWorkload::Classify(described[key]);
        if (classification == EldenWorkload::GpuLoad::DepthOnly) {
            auto& detail = EldenWorkload::IsShadowAtlas(described[key]) ? shadow_atlas : other_depth;
            detail.ms += total.ms;
            detail.segments += total.segments;
        }
        // Sum all segment labels, not just the displayed top ten. A segment
        // is attributed to its starting pipeline; it can include other draws.
        if (classification == EldenWorkload::GpuLoad::Gbuffer) {
            const std::string_view desc = described[key];
            const auto ps = desc.rfind(" ps ");
            if (ps != std::string_view::npos && desc.size() == ps + 20) {
                for (unsigned i=0;i<hot_hashes.size();++i) {
                    if (desc.ends_with(hot_hashes[i])) {
                        hot_ps[i].ms += total.ms;
                        hot_ps[i].segments += total.segments;
                        break;
                    }
                }
            }
        }
        auto& group=workload[static_cast<unsigned>(classification)];
        group.ms+=total.ms;group.segments+=total.segments;
    }
    const char* names[]={"inter-submit gap","depth only","G-buffer","other color","compute","transfer","other"};
    for (unsigned i=0;i<workload.size();++i)
        std::printf("GPU load %s: %.3f ms/sample, %.1f segments/sample\n",names[i],
                    workload[i].ms/frames,double(workload[i].segments)/frames);
    std::printf("GPU detail shadow atlas 4096 D16: %.3f ms/sample, %.1f segments/sample\n",
                shadow_atlas.ms/frames,double(shadow_atlas.segments)/frames);
    std::printf("GPU detail other depth: %.3f ms/sample, %.1f segments/sample\n",
                other_depth.ms/frames,double(other_depth.segments)/frames);
    std::printf("GPU hot PS labels (ms/sample, segments/sample):");
    for (unsigned i=0;i<hot_hashes.size();++i) {
        std::printf(" %.*s=%.3f/%.1f", int(hot_hashes[i].size()), hot_hashes[i].data(),
            hot_ps[i].ms/frames, double(hot_ps[i].segments)/frames);
    }
    std::printf("\n");
    static const bool verbose = [] {
        const char* env = std::getenv("BB_ELDEN_GPU_PROFILE_VERBOSE");
        return env && env[0] == '1';
    }();
    const size_t top = std::min<size_t>(sorted.size(), verbose ? 30 : 10);
    double shown_ms = 0;
    for (size_t i = 0; i < top; ++i) {
        const auto& [key, total] = sorted[i];
        shown_ms += total.ms;
        std::printf("  %6.3f ms/frame %5.1f/frame  %s\n", total.ms / frames,
                    double(total.segments) / frames, described[key].c_str());
    }
    std::printf("GPU detail remaining labels: %zu, %.3f ms/sample\n", sorted.size()-top, (sum-shown_ms)/frames);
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
    for (size_t i=0;i<std::min<size_t>(last_gaps.size(),verbose ? 6 : 2);++i) {
        const auto& gap = last_gaps[i];
        std::printf("    %6.3f ms (#%u) after: %s | before: %s\n", gap.ms, gap.index, name(gap.before),
                    name(gap.after));
    }
    idle_lengths = {};
    totals.clear();
    frames = 0;
}

} // namespace Vulkan
