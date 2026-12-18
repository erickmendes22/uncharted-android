// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: speculative draw preparation on worker threads (see vk_draw_prep.h).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "video_core/renderer_vulkan/elden210.h"
#include <cstring>

#include "bbport_settings.h"
#include "bbport_threads.h"
#include "bbport_toggles.h"
#include "common/thread.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/pm4_stream.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "elden_vertex_packet.h"
#include "video_core/renderer_vulkan/elden_work_reduction.h"
#include "video_core/renderer_vulkan/elden_cpu_sync.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include <xxhash.h>

namespace Vulkan {

namespace {

using DrawPrep::FlatArena;
using DrawPrep::ForEachPacket;
using DrawPrep::IsDirectDraw;

u32 DefaultWorkerCount() {
    if (const char* env = std::getenv("BB_PREP_WORKERS")) {
        return static_cast<u32>(std::clamp(std::atoi(env), 0, 16));
    }
    // Workers are SCHED_IDLE and claim whole buffers, so more of them only use more idle
    // cores: half the hardware threads (Steam Deck 4, 16-thread desktop 8).
    return std::clamp<u32>(BbThreads::Available() / 2, 1, 8);
}

/// Reads the stage's resource sharps from the worker's flattened user data, so the GPU thread
/// only binds them (the sharp fetches and texture-description hashing were ~7% of it).
void PrepareResources(const Shader::Info& info, PreparedStage& stage, FlatArena& arena) {
    static const bool direct = [] {
        const char* env = std::getenv("BB_ELDEN_PREP_DIRECT");
        return !env || *env != '0';
    }();
    if (direct && BbSettings::Get().elden_ring) {
        stage.num_images = static_cast<u32>(info.images.size());
        stage.num_samplers = static_cast<u32>(info.samplers.size());
        stage.num_buffers = static_cast<u32>(info.buffers.size());
        stage.image_sharps = arena.GenerateArray<AmdGpu::Image>(stage.num_images,
            [&](size_t i) { return info.images[i].GetSharp(info); });
        stage.image_hashes = arena.GenerateArray<u64>(stage.num_images,
            [&](size_t i) { return ImageDescHash(stage.image_sharps[i], info.images[i]); });
        if (Er210::Fast() && stage.program && stage.num_images)
            stage.er_set_key = XXH3_64bits_withSeed(stage.image_hashes, stage.num_images*sizeof(u64),
                reinterpret_cast<u64>(&stage.program->info)) | 1;
        stage.sampler_sharps = arena.GenerateArray<AmdGpu::Sampler>(stage.num_samplers,
            [&](size_t i) { return info.samplers[i].GetSharp(info); });
        stage.buffer_sharps = arena.GenerateArray<AmdGpu::Buffer>(stage.num_buffers,
            [&](size_t i) { const auto& res = info.buffers[i];
                return res.IsSpecial() ? AmdGpu::Buffer::Null() : res.GetSharp(info); });
        return;
    }
    thread_local std::vector<AmdGpu::Image> images;
    thread_local std::vector<u64> hashes;
    thread_local std::vector<AmdGpu::Sampler> samplers;
    thread_local std::vector<AmdGpu::Buffer> buffers;
    images.clear();
    hashes.clear();
    samplers.clear();
    buffers.clear();
    for (const auto& res : info.images) {
        images.push_back(res.GetSharp(info));
        hashes.push_back(ImageDescHash(images.back(), res));
    }
    for (const auto& res : info.samplers) {
        samplers.push_back(res.GetSharp(info));
    }
    for (const auto& res : info.buffers) {
        buffers.push_back(res.IsSpecial() ? AmdGpu::Buffer::Null() : res.GetSharp(info));
    }
    stage.image_sharps = arena.AppendArray(images.data(), images.size());
    stage.image_hashes = arena.AppendArray(hashes.data(), hashes.size());
    stage.sampler_sharps = arena.AppendArray(samplers.data(), samplers.size());
    stage.buffer_sharps = arena.AppendArray(buffers.data(), buffers.size());
    stage.num_images = static_cast<u32>(images.size());
    stage.num_samplers = static_cast<u32>(samplers.size());
    stage.num_buffers = static_cast<u32>(buffers.size());
}

/// Rasterizer::BindVertexBuffers' pure part (GraphicsPipeline::GetVertexInputs for the dynamic
/// vertex input path, and the merge of the stream memory into ranges).
void PrepareVertexInputs(const Shader::Info& vs, const Shader::Gcn::FetchShaderData& fetch,
                         const AmdGpu::Regs& regs, PreparedVertexInputs& out, FlatArena& arena) {
    using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
    if (EldenCandidate::Enabled() && !fetch.attributes.empty() && fetch.attributes.size()<=32) {
        // Keep the format probe even on a prepared draw. Source descriptors
        // can still be changing and the GPU thread must retry on failure.
        out.valid=DrawPrep::BuildVertexPacket(arena,out,fetch.attributes.size(),[&](unsigned i) {
            const auto& attr=fetch.attributes[i];
            const auto rate=attr.GetStepRate();
            const auto buffer=attr.GetSharp(vs);
            const auto format=LiverpoolToVK::TrySurfaceFormat(buffer.GetDataFmt(),buffer.GetNumberFmt());
            const bool valid=format!=vk::Format::eUndefined ||
                             buffer.GetDataFmt()==AmdGpu::DataFormat::FormatInvalid;
            const vk::VertexInputAttributeDescription2EXT attribute{
                .location=attr.semantic,.binding=attr.semantic,.format=format,.offset=0};
            const vk::VertexInputBindingDescription2EXT binding{
                .binding=attr.semantic,.stride=buffer.GetStride(),
                .inputRate=rate==InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                      : vk::VertexInputRate::eInstance,
                .divisor=rate==InstanceIdType::OverStepRate0 ? regs.vgt_instance_step_rate_0
                         : rate==InstanceIdType::OverStepRate1 ? regs.vgt_instance_step_rate_1 : 1u};
            return std::tuple{attribute,binding,buffer,valid};
        });
        if (out.valid)
            out.buffers_hash=XXH3_64bits(out.buffers,out.count*sizeof(AmdGpu::Buffer));
        return;
    }
    thread_local std::vector<vk::VertexInputAttributeDescription2EXT> attributes;
    thread_local std::vector<vk::VertexInputBindingDescription2EXT> bindings;
    thread_local std::vector<AmdGpu::Buffer> buffers;
    thread_local std::vector<PreparedVertexInputs::Range> ranges, merged;
    thread_local std::vector<u8> range_index;
    attributes.clear();
    bindings.clear();
    buffers.clear();
    ranges.clear();
    merged.clear();
    range_index.clear();
    for (const auto& attrib : fetch.attributes) {
        const auto step_rate = attrib.GetStepRate();
        const auto buffer = attrib.GetSharp(vs);
        // The V# may come from user data the guest is still writing: an unknown format leaves
        // the inputs to the GPU thread, which reads them once the draw is submitted (the
        // assertion in SurfaceFormat stopped the process here).
        const vk::Format format =
            LiverpoolToVK::TrySurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        if (format == vk::Format::eUndefined &&
            buffer.GetDataFmt() != AmdGpu::DataFormat::FormatInvalid) {
            out.valid = false;
            return;
        }
        attributes.push_back({
            .location = attrib.semantic,
            .binding = attrib.semantic,
            .format = format,
            .offset = 0,
        });
        bindings.push_back({
            .binding = attrib.semantic,
            .stride = buffer.GetStride(),
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
            .divisor = step_rate == InstanceIdType::OverStepRate0 ? regs.vgt_instance_step_rate_0
                       : step_rate == InstanceIdType::OverStepRate1
                           ? regs.vgt_instance_step_rate_1
                           : 1u,
        });
        buffers.push_back(buffer);
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.push_back({buffer.base_address, buffer.base_address + buffer.GetSize()});
        }
    }
    std::ranges::sort(ranges, {}, &PreparedVertexInputs::Range::base);
    for (const auto& range : ranges) {
        if (merged.empty() || merged.back().end < range.base) {
            merged.push_back(range);
        } else {
            merged.back().end = std::max(merged.back().end, range.end);
        }
    }
    for (const auto& buffer : buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto it = std::ranges::find_if(merged, [&](const auto& range) {
                return buffer.base_address >= range.base && buffer.base_address < range.end;
            });
            range_index.push_back(static_cast<u8>(it - merged.begin()));
        }
    }
    out.attributes = arena.AppendArray(attributes.data(), attributes.size());
    out.bindings = arena.AppendArray(bindings.data(), bindings.size());
    out.buffers = arena.AppendArray(buffers.data(), buffers.size());
    out.range_index = arena.AppendArray(range_index.data(), range_index.size());
    out.ranges = arena.AppendArray(merged.data(), merged.size());
    out.count = static_cast<u32>(attributes.size());
    out.num_ranges = static_cast<u32>(merged.size());
    out.buffers_hash =
        buffers.empty() ? 0 : XXH3_64bits(buffers.data(), buffers.size() * sizeof(AmdGpu::Buffer));
    out.valid = true;
}

} // namespace

DrawPreparation::DrawPreparation(PipelineCache& pipeline_cache_)
    : pipeline_cache{pipeline_cache_} {
    targeted_wakes = BbSettings::Get().elden_ring && Er210::Enabled("BB_ELDEN_PREP214");
    worker_count = DefaultWorkerCount();
    if (worker_count) {
        scanner = std::jthread([this](std::stop_token stop) { ScannerLoop(stop); });
    }
    for (u32 i = 0; i < worker_count; ++i) {
        workers.emplace_back([this, i](std::stop_token stop) { WorkerLoop(stop, i); });
    }
    std::printf("GPU: draw preparation workers: %u (+1 scanner, %u hardware threads)\n",
                worker_count, BbThreads::Available());
}

DrawPreparation::~DrawPreparation() {
    for (auto& worker : workers) {
        worker.request_stop();
    }
    if (scanner.joinable()) {
        scanner.request_stop();
    }
    scan_cv.notify_all();
    cv.notify_all();
    workers.clear();
    scanner = {};
}

std::shared_ptr<DrawPreparation::Submission> DrawPreparation::Build(
    std::span<const u32> commands) {
    if (!Enabled()) {
        return {};
    }
    auto submission = std::make_shared<Submission>();
    submission->commands.assign(commands.begin(), commands.end());
    static const bool lazy = [] {
        const auto* env = std::getenv("BB_ELDEN_LAZY_PREP");
        return !env || *env != '0';
    }();
    submission->lazy_draws = lazy && BbSettings::Get().elden_ring;
    if (!submission->lazy_draws) {
        ForEachPacket(submission->commands, [&](auto, const AmdGpu::PM4Header* header) {
            submission->num_draws += IsDirectDraw(header);
        });
        submission->draws = std::make_unique<PreparedDraw[]>(submission->num_draws);
    }
    return submission;
}

void DrawPreparation::Enqueue(u64 seq, std::shared_ptr<Submission> submission) {
    if (!submission) {
        return;
    }
    submission->seq = seq;
    static const bool timing = std::getenv("BB_ELDEN_TASK_TIMING") != nullptr;
    const bool profile = timing && BbSettings::Get().elden_ring;
    const auto start = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    bool wake_scanner;
    {
        std::scoped_lock lk{mutex};
        submissions.push_back(std::move(submission));
        // The producer owns one notification per sleep. The scanner
        // checks the queue with this same mutex before rearming.
        wake_scanner = scan_waiting;
        if (targeted_wakes) scan_waiting = false;
    }
    // Workers cannot use a buffer until the scanner has published its delta.
    if (!targeted_wakes) cv.notify_all();
    else if (wake_scanner) scan_cv.notify_one();
    if (profile) {
        static thread_local auto last = start;
        static thread_local u64 calls{}, notifications{}, nanos{};
        const auto now = std::chrono::steady_clock::now();
        nanos += std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();
        ++calls;
        notifications += !targeted_wakes || wake_scanner;
        if (now-last >= std::chrono::seconds(5)) {
            std::printf("ER214 prep targeted=%d enqueued=%llu notifications=%llu enqueue_ms=%.3f window=%.2fs\n",
                int(targeted_wakes), static_cast<unsigned long long>(calls),
                static_cast<unsigned long long>(notifications), nanos/1e6,
                std::chrono::duration<double>(now-last).count());
            last=now;
            calls=notifications=nanos=0;
        }
    }
}

void DrawPreparation::BeginSubmission(u64 seq, const AmdGpu::Regs& regs, u64 reg_checksum) {
    current_draw = 0;
    current.reset();
    if (!Enabled()) {
        return;
    }
    gpu_seq.store(seq, std::memory_order_release);
    std::scoped_lock lk{mutex};
    if (!baseline_ready) {
        initial_regs = std::make_unique<AmdGpu::Regs>(regs);
        tail_regs = std::make_unique<AmdGpu::Regs>(regs);
        initial_checksum = tail_checksum = reg_checksum;
        baseline_seq = tail_seq = seq;
        baseline_ready = true;
        if (targeted_wakes) scan_cv.notify_one();
        else cv.notify_all();
    }
    // Idle helpers can starve on a busy CPU. Rather than queueing without bound, restart
    // them from the GPU thread's own state (one register copy) once the scanner lags.
    constexpr u64 MaxScanLag = 64;
    if (!submissions.empty() && seq > tail_seq + MaxScanLag &&
        submissions.front()->seq < seq && !submissions.front()->scanned.load()) {
        *tail_regs = regs;
        tail_seq = seq;
        tail_checksum = reg_checksum;
        while (!submissions.empty() && submissions.front()->seq < seq) {
            submissions.pop_front();
        }
        ++rebases;
        if (targeted_wakes) scan_cv.notify_one();
        else cv.notify_all();
    }
    if (!submissions.empty() && seq >= submissions.front()->seq &&
        seq - submissions.front()->seq < submissions.size()) {
        current = submissions[seq - submissions.front()->seq];
    }
}

void DrawPreparation::EndSubmission() {
    if (current) {
        current->progress.ConsumeThrough(current->lazy_draws ? EldenCpu::FinishedOrdinal
                                                             : current->num_draws);
        current->gpu_done.store(true, std::memory_order_release);
        current.reset();
    }
    if (Enabled()) {
        Collect();
    }
}

const PreparedDraw* DrawPreparation::NextDraw() {
    if (!current) return nullptr;
    // Preserve the actual ordinal even when the scanner has not published yet.
    // No waiting on the GPU command thread, and no read of unpublished count/pointer.
    if (current->lazy_draws && !current->scanned.load(std::memory_order_acquire)) {
        ++current_draw;
        return nullptr;
    }
    if (current_draw >= current->num_draws || !current->draws) return nullptr;
    const PreparedDraw* draw = &current->draws[current_draw++];
    if (BbToggle::Disabled(BbToggle::DrawPreparation)) {
        current->progress.ConsumeThrough(current_draw);
        return nullptr;
    }
    return draw;
}

void DrawPreparation::ConsumeCurrentDraw() {
    if (current) {
        current->progress.ConsumeThrough(current_draw);
    }
}

void DrawPreparation::Collect() {
    std::scoped_lock lk{mutex};
    while (!submissions.empty()) {
        const auto& front = submissions.front();
        if (!baseline_ready || !front->gpu_done.load(std::memory_order_acquire)) {
            break;
        }
        if (front->seq >= baseline_seq) {
            // Its delta moves the restart state to the start of the next buffer.
            if (!front->scanned.load(std::memory_order_acquire)) {
                break;
            }
            front->delta.Apply(*tail_regs);
            tail_seq = front->seq + 1;
            tail_checksum = front->end_checksum;
        }
        submissions.pop_front();
    }
}

void DrawPreparation::ScannerLoop(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:DrawScan");
    BbThreads::MakeBackground();
    std::unique_ptr<AmdGpu::Regs> regs;
    u64 checksum = 0;
    auto& ready = targeted_wakes ? scan_cv : cv;
    u64 next_seq = 0;
    {
        std::unique_lock lk{mutex};
        ready.wait(lk, stop, [&] { return baseline_ready; });
        if (stop.stop_requested()) {
            return;
        }
        regs = std::make_unique<AmdGpu::Regs>(*initial_regs);
        checksum = initial_checksum;
        next_seq = baseline_seq;
    }
    AmdGpu::RegDirty dirty;
    std::vector<u64> stamps;
    while (!stop.stop_requested()) {
        std::shared_ptr<Submission> submission;
        {
            std::unique_lock lk{mutex};
            auto available = [&] {
                return next_seq < tail_seq ||
                       (!submissions.empty() && submissions.back()->seq >= next_seq);
            };
            if (!targeted_wakes || !available()) {
                ready.wait(lk, stop, [&] {
                    if (available()) return true;
                    scan_waiting = true; // rearm even after a rebase or spurious wake
                    return false;
                });
                scan_waiting = false;
            }
            if (stop.stop_requested()) {
                return;
            }
            if (next_seq < tail_seq) {
                // Rebased by the GPU thread: continue from its state.
                *regs = *tail_regs;
                checksum = tail_checksum;
                next_seq = tail_seq;
                continue;
            }
            // Unscanned buffers are only collected by a rebase, so `next_seq` is still queued.
            submission = submissions[next_seq - submissions.front()->seq];
        }
        submission->start_checksum = checksum;
        dirty.Clear();
        u32 ordinal = 0;
        stamps.clear();
#if defined(BB_ELDEN_PM4_SHORT)
        const bool plan = EldenCandidate::Enabled() && submission->lazy_draws && submission->commands.size() <= UINT32_MAX;
        if (plan) submission->steps.reserve(submission->commands.size() / 3);
#endif
        ForEachPacket(submission->commands, [&](std::span<const u32> packet, const auto* header) {
#if defined(BB_ELDEN_PM4_SHORT)
            if (plan) {
                AmdGpu::RegisterStep step{};
                AmdGpu::ScanRegisterStep(*regs, packet, checksum, &dirty, &step);
                if (!step.bits) return; // scanner already consumed the non-graphics packet
                const auto pos = static_cast<u32>(packet.data() - submission->commands.data());
                submission->steps.push_back({pos, step});
                if (step.Prefix()) return; // A short register store cannot be a draw.
            } else {
                AmdGpu::ApplyGeneralRegisterPacket(*regs, packet, checksum, &dirty);
            }
#else
            AmdGpu::Liverpool::ApplyGraphicsRegisterPacket(*regs, packet, checksum, &dirty);
#endif
            if (!IsDirectDraw(header)) return;
            if (submission->lazy_draws) {
                stamps.push_back(checksum);
            } else if (ordinal < submission->num_draws) {
                submission->draws[ordinal++].reg_checksum = checksum;
            }
        });
        if (submission->lazy_draws) {
            submission->num_draws = static_cast<u32>(stamps.size());
            const bool obsolete = submission->gpu_done.load(std::memory_order_acquire) ||
                submission->progress.AllConsumed(submission->num_draws);
            submission->draws = EldenCpu::BuildStampedDraws<PreparedDraw>(stamps, obsolete);
        }
        submission->delta.Capture(*regs, dirty);
        submission->end_checksum = checksum;
        {
            std::scoped_lock lk{mutex};
            submission->scanned.store(true, std::memory_order_release);
        }
        ++next_seq;
        // The scan publishes at most one new claim. Empty or retired
        // submissions still supply deltas but have no work to distribute.
        if (!targeted_wakes) cv.notify_all();
        else if (submission->draws && submission->num_draws &&
                 !submission->gpu_done.load(std::memory_order_acquire) &&
                 !submission->progress.AllConsumed(submission->num_draws))
            cv.notify_one();
    }
}

void DrawPreparation::WorkerLoop(std::stop_token stop, u32 index) {
    Common::SetCurrentThreadName(("bb:DrawPrep" + std::to_string(index)).c_str());
    BbThreads::MakeBackground();
    auto regs = std::make_unique<AmdGpu::Regs>();
    constexpr u64 NoPosition = ~0ull;
    u64 position = NoPosition; ///< `regs` holds the state at the start of this buffer
    PipelineSelection sel{};
    sel.regs = regs.get();
    PrepWorker prep_worker{};
    sel.worker = &prep_worker;
    FlatArena arena;
    EldenWork::StagePayloadCache<PreparedStage> payloads;
    std::vector<std::shared_ptr<Submission>> path;

    // The nearest scanned buffer the GPU thread has not reached and no worker has claimed.
    const auto claimable = [&]() -> std::shared_ptr<Submission> {
        const u64 gpu = gpu_seq.load(std::memory_order_acquire);
        if (submissions.empty()) return {};
        const u64 first = submissions.front()->seq;
        // Scanner publishes in order. Claimed, completed, and empty buffers
        // never become candidates again. Leave the first unscanned one for later.
        const u64 start = targeted_wakes ? std::max({first, gpu, tail_seq, claim_from}) : first;
        for (u64 offset = start - first; offset < submissions.size(); ++offset) {
            const auto& submission = submissions[offset];
            if (targeted_wakes && !submission->scanned.load(std::memory_order_acquire)) break;
            if (targeted_wakes) claim_from = submission->seq + 1;
            if (submission->seq >= gpu && submission->seq >= tail_seq &&
                submission->scanned.load(std::memory_order_acquire) &&
                submission->draws && !submission->gpu_done.load(std::memory_order_acquire) &&
                !submission->claimed.load(std::memory_order_relaxed) &&
                !submission->progress.AllConsumed(submission->num_draws)) {
                return submission;
            }
        }
        return {};
    };

    while (!stop.stop_requested()) {
        std::shared_ptr<Submission> target;
        {
            std::unique_lock lk{mutex};
            // gpu_seq moves without the lock: keep the candidate the predicate found.
            // Predicate checks can run more than once for a stop-aware wait.
            // Never advance the cursor twice after finding a candidate.
            const auto acquire = [&] {
                if (!target && baseline_ready) target = claimable();
                return target != nullptr;
            };
            if (!targeted_wakes || !acquire()) cv.wait(lk, stop, acquire);
            if (stop.stop_requested() || !target) {
                return;
            }
            target->claimed.store(true, std::memory_order_relaxed);
            // Buffers between this worker's state and the target: their deltas. A position
            // already collected (or past the target) restarts from the queue's tail state.
            if (position == NoPosition || position < tail_seq || position > target->seq) {
                *regs = *tail_regs;
                position = tail_seq;
            }
            const u64 front = submissions.front()->seq;
            path.clear();
            for (u64 seq = position; seq < target->seq; ++seq) {
                path.push_back(submissions[seq - front]);
            }
        }
        for (const auto& step : path) {
            step->delta.Apply(*regs);
        }
        path.clear();
        u32 ordinal = 0;
        u64 reused = 0, generated = 0;
        payloads.Clear();
        arena = FlatArena{};
        const auto obsolete = [&] {
            return target->seq < gpu_seq.load(std::memory_order_acquire) ||
                   target->progress.AllConsumed(target->num_draws);
        };
        const auto replay = [&](std::span<const u32> packet, const auto* header) {
            const bool direct = IsDirectDraw(header);
            if (direct && obsolete()) return false;
            // The scanner already stamped the draws and captured every register
            // block changed by this submission, including the trailing packets.
            AmdGpu::Liverpool::ReplayGraphicsRegisterPacket(*regs, packet);
            if (!direct) return true;
            // Past the GPU thread the draws are no longer worth preparing.
            if (ordinal < target->num_draws &&
                target->seq >= gpu_seq.load(std::memory_order_acquire)) {
                auto& draw = target->draws[ordinal];
                const auto result = DrawPrep::PrepareIfNeeded(
                    target->progress, ordinal,
                    [&]() -> std::optional<u32> {
                        prep_worker.stages.clear();
                        prep_worker.failed = false;
                        sel.draw_indirect_params = {};
                        if (!pipeline_cache.PrepareGraphicsPipeline(sel)) {
                            return std::nullopt;
                        }
                        draw.key = sel.graphics_key;
                        draw.num_stages = static_cast<u32>(prep_worker.stages.size());
                        return draw.num_stages;
                    },
                    [&](u32 i) {
                        const auto& stage = prep_worker.stages[i];
                        PreparedStage key{
                            .program = stage.program,
                            .hash = stage.hash,
                            .hw_stage = stage.hw_stage,
                            .pgm_base = stage.pgm_base,
                            .flat = stage.flat->data(),
                            .flat_size = static_cast<u32>(stage.flat->size()),
                        };
                        if (const auto* hit = payloads.Find(key)) {
                            draw.stages[i] = *hit;
                            ++reused;
                        } else {
                            key.flat = arena.Append(*stage.flat);
                            PrepareResources(prep_worker.infos.at(stage.program), key, arena);
                            draw.stages[i] = key;
                            payloads.Store(key);
                            ++generated;
                        }
                    },
                    [&] {
                        draw.vertex.valid = false;
                        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
                        if (vs && sel.fetch_shader) {
                            PrepareVertexInputs(*vs, *sel.fetch_shader, *regs, draw.vertex, arena);
                        }
                    });
                if (result == DrawPrep::Result::Ready) {
                    draw.state.store(PreparedDraw::Ready, std::memory_order_release);
                } else if (result == DrawPrep::Result::Unavailable) {
                    draw.state.store(PreparedDraw::Unavailable, std::memory_order_release);
                }
            }
            ++ordinal;
            return true;
        };
        const auto walk = [&] {
#if defined(BB_ELDEN_PM4_SHORT)
            if (!target->steps.empty()) {
                auto words = std::span<const u32>{target->commands};
                // Scanner offsets refer to this immutable buffer and already
                // skip TYPE2 padding and stop at an indirect chain.
                for (const auto [pos, step] : target->steps) {
                    if (step.Prefix()) {
                        step.Store(*regs, words.data() + pos);
                    } else if (!replay(words.subspan(pos, step.Words()),
                                       reinterpret_cast<const AmdGpu::PM4Header*>(words.data() + pos))) {
                        return false;
                    }
                }
                return true;
            }
#endif
            return DrawPrep::ForEachPacketWhile(target->commands, replay);
        };
        const bool replayed = !obsolete() && walk();
        if (!replayed) {
            // Applying the scanner's final block values is equivalent to the
            // remaining immutable packet replay, including ClearState.
            target->delta.Apply(*regs);
        }
        if (BbStats::Enabled()) {
            BbStats::prep_resources_reused.fetch_add(reused, std::memory_order_relaxed);
            BbStats::prep_resources_generated.fetch_add(generated, std::memory_order_relaxed);
            if (!replayed)
                BbStats::prep_obsolete_suffixes.fetch_add(1, std::memory_order_relaxed);
        }
        // The arena's chunks live as long as the submission.
        target->flat_chunks = std::move(arena.chunks);
        position = target->seq + 1;
    }
}

void DrawPreparation::Count(bool was_used) {
    ++(was_used ? used : unused);
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    // The clock is read every 1024 draws: per draw it was 8% of the GPU thread.
    if (!stats || ((used + unused) & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5)) {
        return;
    }
    window = now;
    std::printf("Draw preparation: %llu prepared pipelines used, %llu not (%u workers, "
                "%llu scanner rebases)\n",
                static_cast<unsigned long long>(used), static_cast<unsigned long long>(unused),
                worker_count, static_cast<unsigned long long>(rebases));
    used = unused = 0;
}

} // namespace Vulkan
