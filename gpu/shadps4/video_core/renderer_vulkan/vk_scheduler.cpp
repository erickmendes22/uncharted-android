// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "elden_pair.h"
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include "bbport_tsc.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include <cstdlib>
#include <unordered_map>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <functional>

#include "bbport_copy.h"
#include "bbport_settings.h"
#include "bbport_owner_wait.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_toggles.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/elden210.h"
#include "bbport_threads.h"

#include "video_core/renderer_vulkan/elden_loss.h"

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

extern void (*g_gpu_stall_report)();
bool (*g_draw_pipe_busy)() = nullptr;
// g2-arm64: the latest GPU checkpoint recorded (BB_GPU_CHECKPOINTS, vk_rasterizer.cpp).
u64 (*g_checkpoint_seq)() = nullptr;

namespace {
// bbport: the last submissions to the graphics queue (all schedulers share it), printed when a
// GPU wait stalls: which timeline value each one signals and which semaphores it waits for.
struct SubmitRecord {
    const Scheduler* scheduler;
    VkSemaphore timeline;
    u64 signal;
    u32 waits;
    std::array<VkSemaphore, 4> wait_semaphore;
    std::array<u64, 4> wait_value;
    u64 checkpoint; // the latest checkpoint at submission (its draws are the ones up to it)
    std::chrono::steady_clock::time_point time;
};
std::mutex g_recent_mutex;
std::array<SubmitRecord, 32> g_recent;
u64 g_recent_count;
std::vector<std::pair<const Scheduler*, const Instance*>> g_schedulers;
} // namespace

// Diagnostic only. Query raw counters without advancing the scheduler's cached
// ticks, adding queue dependencies or waiting on the CPU. The submit lock is held.
void Scheduler::ProbeBeforeSparse(vk::Semaphore mapping, u64 mapping_tick) const {
    Trail::Probe sample{};
    sample.tick = CurrentTick() - 1;
    sample.sparse_target = mapping_tick;
    const auto device = instance.GetDevice();
    const VkSemaphore draw = work_semaphore.Handle();
    bool lost = false;
    const auto read = [&](vk::Semaphore timeline, Trail::Wide& value, int& status) {
        if (lost) return;
        const auto [result, counter] = device.getSemaphoreCounterValue(timeline);
        status = static_cast<int>(result);
        if (result == vk::Result::eSuccess) value = counter;
        lost = result == vk::Result::eErrorDeviceLost;
    };
    read(draw, sample.draw, sample.draw_result);
    if (!lost) {
        // Locate a live presentation submission by its wait on our draw
        // timeline. The registration lock keeps its semaphore alive.
        std::scoped_lock lock{g_recent_mutex};
        const auto n = std::min<u64>(g_recent_count, g_recent.size());
        for (u64 i = 0; i < n && !sample.present_target; ++i) {
            const auto& rec = g_recent[(g_recent_count - 1 - i) % g_recent.size()];
            if (rec.scheduler == this || rec.waits != 2 || rec.wait_semaphore[1] != draw) continue;
            for (const auto& [other, inst] : g_schedulers) {
                if (inst != &instance || other != rec.scheduler ||
                    other->work_semaphore.Handle() != rec.timeline) continue;
                sample.present_target = rec.signal;
                sample.frame = rec.wait_value[1];
                read(rec.timeline, sample.present, sample.present_result);
                break;
            }
        }
    }
    read(mapping, sample.sparse, sample.sparse_result);
    {
        std::lock_guard lock{Trail::gate};
        Trail::before_bind = sample;
    }
    if (lost) {
        std::printf("ER78 device loss observed BEFORE vkQueueBindSparse, tick=%llu\n", sample.tick);
        DeviceLost(device);
    }
}

void Scheduler::ReportStall() {
    std::scoped_lock lk{g_recent_mutex};
    for (const auto& [scheduler, inst] : g_schedulers) {
        const VkSemaphore timeline = scheduler->work_semaphore.Handle();
        const auto [result, value] = inst->GetDevice().getSemaphoreCounterValue(timeline);
        const bool available = result == vk::Result::eSuccess;
        const u64 completed = available ? value : scheduler->work_semaphore.KnownGpuTick();
        std::printf("GPU stall: scheduler %p timeline %p: %s %llu, next tick %llu (%s)\n",
                    static_cast<const void*>(scheduler), static_cast<void*>(timeline),
                    available ? "GPU reached" : "last confirmed",
                    static_cast<unsigned long long>(completed),
                    static_cast<unsigned long long>(scheduler->work_semaphore.CurrentTick()),
                    vk::to_string(result).c_str());
    }
    const u64 count = std::min<u64>(g_recent_count, g_recent.size());
    // Print the newest submit first in case the Android log is truncated.
    for (u64 n = 0; n < count; ++n) {
        const auto i = g_recent_count - 1 - n;
        const auto& r = g_recent[i % g_recent.size()];
        std::printf("GPU stall: submit #%llu scheduler %p signals %p=%llu, waits",
                    static_cast<unsigned long long>(i), static_cast<const void*>(r.scheduler),
                    static_cast<void*>(r.timeline), static_cast<unsigned long long>(r.signal));
        for (u32 w = 0; w < r.waits; ++w) {
            std::printf(" %p=%llu", static_cast<void*>(r.wait_semaphore[w]),
                        static_cast<unsigned long long>(r.wait_value[w]));
        }
        if (g_checkpoint_seq) {
            std::printf(", checkpoints up to #%llu", static_cast<unsigned long long>(r.checkpoint));
        }
        std::printf(", %lld ms ago\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - r.time)
                                               .count()));
    }
    std::fflush(stdout);
}

Scheduler::Scheduler(const Instance& instance, bool threaded_recording)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
    {
        std::scoped_lock lk{g_recent_mutex};
        g_schedulers.emplace_back(this, &instance);
        g_gpu_stall_report = &Scheduler::ReportStall;
    }
    // bbport: BB_VK_RECORD_THREAD=0 records on the calling thread.
    const char* env = std::getenv("BB_VK_RECORD_THREAD");
    if (threaded_recording && !(env && env[0] == '0')) {
        use_record_queue = BbSettings::Get().elden_ring && Er210::Enabled("BB_ELDEN_QUEUE216") &&
                           !std::getenv("BB_RECORDER_SPIN_US");
        record_chunk = AcquireChunk();
        recorder_thread = std::jthread(std::bind_front(&Scheduler::RecorderThread, this));
        recording_threaded = true;
    }
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    AllocateWorkerCommandBuffers();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    {
        std::scoped_lock lk{g_recent_mutex};
        std::erase_if(g_schedulers, [this](const auto& entry) { return entry.first == this; });
    }
    if (recorder_thread.joinable()) {
        SyncRecording();
        if (use_record_queue) record_queue.Close();
        recorder_thread.request_stop();
        recorder_cv.notify_all();
        recorder_thread.join();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

void Scheduler::BeginRendering(const RenderState& new_state, vk::Image depth_target,
                               bool native_load_scope) {
    FrontCheck check{this, "BeginRendering"};
    const auto include_draw = [&] {
        if (!pass_bounds) return;
        if (!native_load_scope || dynamic_state.feedback_loop_enabled ||
            dynamic_state.scissors.size() != 1 || dynamic_state.viewports.size() != 1) {
            pass_bounds = nullptr;
            return;
        }
        const auto& sc = dynamic_state.scissors.front();
        if (!pass_bounds->Include(sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height,
                                  new_state.width, new_state.height, dynamic_state.stencil_test_enabled))
            pass_bounds = nullptr;
    };
    if (is_rendering && render_state == new_state) {
        include_draw();
        return;
    }
    EndRendering(BbStats::RenderBreak::State);
    if (reopened_graphics && (!native_load_scope || new_state.num_color_attachments < 3)) {
        guest_graphics_bind.Invalidate();
        reopened_graphics = false;
    }
    // A reopened color view may have no layout transition. Order its previous
    // STORE before LOAD or CLEAR even when no texture barrier was generated.
    const bool color_order = BbSettings::Get().elden_ring && new_state.num_color_attachments &&
                             color_stores.Begin(new_state);
    const bool depth_order = depth_target && depth_stores.Begin(depth_target,
        new_state.depth_store_op == vk::AttachmentStoreOp::eStore);
    if (color_order || depth_order) {
        RecordGuest([color_order, depth_order, optimize = EldenPair::Baseline216()](vk::CommandBuffer cmd) {
            vk::MemoryBarrier2 dep[2]{};
            u32 n=0;
            if (color_order) {
                constexpr auto stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
                constexpr auto write = vk::AccessFlagBits2::eColorAttachmentWrite;
                dep[n++] = vk::MemoryBarrier2{
                    .srcStageMask = stage, .srcAccessMask = write,
                    .dstStageMask = stage,
                    .dstAccessMask = write | vk::AccessFlagBits2::eColorAttachmentRead,
                };
            }
            if (depth_order) dep[n++]=EldenDepth::StoreDependency();
            const auto emit = [&](u32 start,u32 count){
                cmd.pipelineBarrier2(vk::DependencyInfo{
                    .dependencyFlags = vk::DependencyFlagBits::eByRegion,
                    .memoryBarrierCount = count, .pMemoryBarriers = dep+start,
                });
            };
            // Each entry already carries its own Sync2 stage and access
            // masks. Both have the same BY_REGION flag and are independent.
            static const bool combine = Er210::Enabled("BB_ELDEN_JOIN216");
            if (combine && optimize && color_order && depth_order) emit(0, n);
            else for (u32 i=0; i<n; ++i) emit(i,1);
        });
        if (depth_order && Trail::Active(*this)) {
            Trail::depth_orders.fetch_add(1, std::memory_order_relaxed);
            Trail::depth_tick.store(CurrentTick(), std::memory_order_relaxed);
        }
    }
    is_rendering = true;
    render_state = new_state;

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments{};
    bool color_clear = false;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_clear |= cb.is_clear != 0;
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    if (db.has_depth && render_state.depth_store_op == vk::AttachmentStoreOp::eNone &&
        BbStats::Enabled()) {
        BbStats::depth_store_none_passes.fetch_add(1, std::memory_order_relaxed);
    }
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = render_state.depth_store_op,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = render_state.stencil_store_op,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const auto area = render_state.shadow_area;
    const bool restricted = area.Restricted();
    if (restricted && BbStats::Enabled()) {
        BbStats::shadow_area_passes.fetch_add(1, std::memory_order_relaxed);
        BbStats::shadow_area_pixels_saved.fetch_add(
            u64(render_state.width) * render_state.height - u64(area.width) * area.height,
            std::memory_order_relaxed);
    }
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {restricted ? s32(area.x) : 0, restricted ? s32(area.y) : 0},
                .extent = {restricted ? u32(area.width) : u32(render_state.width),
                           restricted ? u32(area.height) : u32(render_state.height)},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    if (!recording_threaded) {
        current_cmdbuf.beginRendering(rendering_info);
        return;
    }
    // The attachment infos live on this stack frame: the recorded closure keeps copies.
    if (native_load_scope && IsRecordingDeferred() && !restricted && !color_clear &&
        !db.depth_clear && !db.stencil_clear) {
        using Plan = EldenCpu::PassBounds;
        pass_bounds = new (AllocateRecordData(sizeof(Plan), alignof(Plan))) Plan{};
        include_draw();
    }
    auto begin_pass = [info = rendering_info, color_attachments, depth_attachment,
            stencil_attachment = stencil_attachment, plan = pass_bounds](vk::CommandBuffer cmdbuf) mutable {
        if (plan && plan->sealed) {
            if (plan->partial) {
                info.renderArea = vk::Rect2D{
                    .offset = {s32(plan->x0), s32(plan->y0)},
                    .extent = {plan->x1-plan->x0, plan->y1-plan->y0}};
            }
            if (info.pStencilAttachment && !plan->stencil)
                stencil_attachment.storeOp = vk::AttachmentStoreOp::eNone;
        }
        info.pColorAttachments = color_attachments.data();
        if (info.pDepthAttachment) {
            info.pDepthAttachment = &depth_attachment;
        }
        if (info.pStencilAttachment) {
            info.pStencilAttachment = &stencil_attachment;
        }
        cmdbuf.beginRendering(info);
    };
    // AllocateRecordData reserves the next 1024 bytes in the same block.
    static_assert(sizeof(begin_pass) + 64 <= 1024);
    RecordGuest(std::move(begin_pass));
}

void Scheduler::SelectShadowArea(RenderState& next) {
    if (dynamic_state.scissors.size() != 1 || dynamic_state.viewports.size() != 1) return;
    const auto& s = dynamic_state.scissors.front();
    bool same = false;
    EldenWork::ShadowArea previous{};
    if (is_rendering) {
        auto base = render_state;
        previous = base.shadow_area;
        base.shadow_area = {};
        same = base == next;
    }
    next.shadow_area = shadow_history.Select(s.offset.x, s.offset.y, s.extent.width,
                                             s.extent.height, same, previous);
}

bool Scheduler::ContinueClearedRendering(const RenderState& next) {
    return is_rendering && ContinueClearedRenderState(render_state, next);
}

void Scheduler::CountOpening(const RenderState& state, u64 vs, u64 ps) {
    // Inspect before BeginRendering closes an incompatible state. Distinguish
    // target changes from fresh clears and incompatible layouts/store ops.
    struct Counts {
        u64 opened{}, target{}, incompatible{}, same{}, reasons[unsigned(BbStats::RenderBreak::Count)]{};
    };
    static thread_local Counts groups[3]{};
    static thread_local auto start = std::chrono::steady_clock::now();
    if (state.num_color_attachments >= 3 && state.width == 1280 && state.height == 720) {
        const unsigned group = ps == 0xb572822e ? 0 :
            (vs == 0x3e561c71 && ps == 0x9c0e8998 ? 1 : 2);
        auto& g = groups[group];
        ++g.opened;
        auto old = render_state;
        bool changed = !had_pass || old.num_color_attachments != state.num_color_attachments ||
            old.depth_stencil_attachment.image_view != state.depth_stencil_attachment.image_view;
        for (unsigned i=0;!changed && i<state.num_color_attachments;++i)
            changed = old.color_attachments[i].image_view != state.color_attachments[i].image_view;
        bool clear = state.depth_stencil_attachment.depth_clear || state.depth_stencil_attachment.stencil_clear;
        for (unsigned i=0;i<state.num_color_attachments;++i) clear |= state.color_attachments[i].is_clear != 0;
        if (changed) ++g.target;
        else if (clear || (!(old == state) && !ContinueClearedRenderState(old,state))) ++g.incompatible;
        else {
            ++g.same;
            ++g.reasons[unsigned(is_rendering ? BbStats::RenderBreak::State : last_end)];
        }
        if ((g.opened & 127) == 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now-start >= std::chrono::seconds(5)) {
                for (unsigned i=0;i<3;++i) {
                    const auto& a=groups[i];
                    std::printf("ER217 Gbuffer %s opens=%lu target=%lu incompatible=%lu same=%lu "
                                "state/submit/profile/transfer/barrier/other=%lu/%lu/%lu/%lu/%lu/%lu\n",
                        i==0?"b572822e":i==1?"3e561c71+9c0e8998":"rest",
                        (unsigned long)a.opened,(unsigned long)a.target,(unsigned long)a.incompatible,
                        (unsigned long)a.same,(unsigned long)a.reasons[0],(unsigned long)a.reasons[1],
                        (unsigned long)a.reasons[2],(unsigned long)a.reasons[3],
                        (unsigned long)a.reasons[4],(unsigned long)a.reasons[5]);
                }
                for(auto& a:groups) a={};
                start=now;
            }
        }
    }
}

void Scheduler::EndRendering(BbStats::RenderBreak reason) {
    FrontCheck check{this, "EndRendering"};
    // A rendering boundary does not reset vertex input or push descriptors.
    // Still invalidate on direct access, new command buffers and unknown work.
    // Ending dynamic rendering does not unbind a graphics pipeline.
    // Preserve it only across a native G-buffer break in this command buffer.
    // Record(), raw access, and submit all invalidate it independently.
    static const bool keep = Er210::Enabled("BB_ELDEN_GBUFFER219");
    if (is_rendering) {
        reopened_graphics = EldenDelivery::KeepGraphics(
            keep && BbSettings::Get().elden_ring && EldenPair::Use(),
            IsRecordingDeferred(), Er210::GeometryReplay(), render_state.num_color_attachments,
            render_state.width, render_state.height);
    }
    if (!reopened_graphics || reason == BbStats::RenderBreak::Submit) {
        guest_graphics_bind.Invalidate();
        reopened_graphics = false;
    }
    static const bool preserve = Er210::Enabled("BB_ELDEN_PASS_STATE");
    if (!preserve || !BbSettings::Get().elden_ring || !IsRecordingDeferred() ||
        Er210::GeometryReplay()) {
        guest_vertex_layout.Invalidate();
        guest_descriptor_memo.Invalidate();
    }
    if (!is_rendering) {
        return;
    }
    if (auto* plan = std::exchange(pass_bounds, nullptr)) {
        plan->Seal(render_state.width, render_state.height);
        if (BbStats::Enabled() && plan->sealed) {
            static thread_local u64 scopes{}, small{}, stencil{}, pixels{};
            static thread_local auto start = std::chrono::steady_clock::now();
            if (plan->partial) {
                ++small;
                pixels += u64(render_state.width)*render_state.height -
                          u64(plan->x1-plan->x0)*(plan->y1-plan->y0);
            }
            stencil += render_state.depth_stencil_attachment.has_stencil && !plan->stencil &&
                       render_state.stencil_store_op == vk::AttachmentStoreOp::eStore;
            if ((++scopes & 127u) == 0) {
                const auto now = std::chrono::steady_clock::now();
                const double secs = std::chrono::duration<double>(now-start).count();
                if (secs >= 5.) {
                    std::printf("ER216 native scopes=%llu smaller=%llu stencilStoresAvoided=%llu "
                                "areaPixelsAvoided=%llu seconds=%.3f\n",
                                (unsigned long long)scopes, (unsigned long long)small,
                                (unsigned long long)stencil, (unsigned long long)pixels, secs);
                    scopes = small = stencil = pixels = 0;
                    start = now;
                }
            }
        }
    }
    is_rendering = false;
    last_end = reason;
    had_pass = true;
    if (BbStats::Enabled())
        BbStats::render_breaks[static_cast<unsigned>(reason)].fetch_add(1, std::memory_order_relaxed);
    RecordGuest([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
    if (Trail::Active(*this)) Trail::Boundary(*this);
}

void Scheduler::TraceDirectRecording(void* caller) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_RECORDER_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 calls;
    std::scoped_lock lk{mutex};
    ++callers[caller];
    if (++calls % 2000) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
#ifdef _WIN32
        struct { const char* dli_fname; void* dli_fbase; } info{nullptr, nullptr};
#else
        Dl_info info{};
        dladdr(top[i].second, &info);
#endif
        std::printf("Recorder sync caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
}

#ifndef _WIN32
void PrintHostBacktrace(const char* prefix); // vk_semaphore.cpp
#endif

void Scheduler::ReportFront(const char* what, const char* other) {
    static std::mutex report_mutex;
    static u32 reports = 0;
    std::scoped_lock lk{report_mutex};
    if (reports >= 24) {
        return;
    }
    ++reports;
    char name[32] = "?";
#ifndef _WIN32
    pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
    std::printf("Record check: scheduler %p: %s on thread '%s' while another thread is in %s\n",
                static_cast<const void*>(this), what, name, other ? other : "?");
#ifndef _WIN32
    PrintHostBacktrace("Record check:");
#endif
    std::fflush(stdout);
}

void Scheduler::CheckDirectOwner(const char* what) {
    const uintptr_t me = bb_thread_pointer();
    uintptr_t owner = 0;
    if (!direct_owner.compare_exchange_strong(owner, me, std::memory_order_acq_rel) && owner != me) {
        ReportFront(what, "direct mode taken by another thread (raw command buffer held there)");
    }
}

void Scheduler::CheckDirect(const char* what) {
    bool busy;
    if (use_record_queue) busy = record_queue.Busy();
    else {
        std::scoped_lock lk{recorder_mutex};
        busy = recorder_busy || !recorder_queue.empty();
    }
    if (busy) {
        ReportFront(what, "the recording thread (commands queued or running)");
    }
}

std::unique_ptr<RecordChunk> Scheduler::AcquireChunk() {
    if (use_record_queue) return record_queue.Acquire();
    std::scoped_lock lk{recorder_mutex};
    if (free_chunks.empty()) {
        return std::make_unique<RecordChunk>();
    }
    auto chunk = std::move(free_chunks.back());
    free_chunks.pop_back();
    return chunk;
}

void Scheduler::SignalAfterHostCopies(std::function<void()> signal) {
    scene_copies.Flush();
    if (!IsRecordingDeferred()) {
        WaitHostCopies();
        signal();
        return;
    }
    BbCopy::FlushBatch();
    static const bool front = Er210::Enabled("BB_ELDEN_SIGNALS219");
    const auto id = deferred_signals_issued.fetch_add(1, std::memory_order_relaxed) + 1;
    auto complete = [signal = std::move(signal), done = deferred_signals_done] {
        signal();
        done->CompleteOne();
    };
    // No recorder dependencies, copy tasks or earlier callbacks may be
    // outstanding. Never move the pool's callback queue onto the front.
    const bool enabled = front && use_record_queue && BbSettings::Get().elden_ring && EldenPair::Use();
    if (EldenDelivery::CanPublish(enabled, DeferredSubmitsPending(), host_copies_done.Load(),
                                  host_copies_issued, deferred_signals_done->Load(), id - 1) &&
        BbCopy::TryIdleSignal()) {
        ++direct_labels;
        complete();
        KickRecording();
        return;
    }
    ++queued_labels;
    Record([complete = std::move(complete)](vk::CommandBuffer) mutable {
        BbCopy::AfterCopies(std::move(complete));
    });
    KickRecording(true);
}

void Scheduler::WaitDeferredSignals() {
    const u64 issued = deferred_signals_issued.load(std::memory_order_relaxed);
    if (deferred_signals_done->Load() >= issued ||
        BbToggle::Disabled(BbToggle::OrderedGuestWrites)) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    BbStats::CompletionWaitTimer timer{BbStats::signal_completion_wait};
    const BbOwnerWait::Scope owner_waits; // g2-arm64: the signals may need the owner
    KickRecording(true);
    // Retain helping: queued copies and this thread's batch must make progress
    // before parking. Future copies are handled by the pool/recording threads;
    // the ordered signal completion wakes us, with owner_waits still active.
    BbCopy::WaitAsync();
    timer.Parked(deferred_signals_done->Wait(issued));
    ++label_waits;
    label_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
}

void Scheduler::WaitHostCopies() {
    scene_copies.Flush();
    // g2-arm64: a fence label on the recording or a copy thread may need the owner meanwhile.
    const BbOwnerWait::Scope owner_waits;
    if (host_copies_done.Load() < host_copies_issued) {
        BbStats::CompletionWaitTimer timer{BbStats::host_completion_wait};
        BbStats::host_copy_waits.fetch_add(1, std::memory_order_relaxed);
        KickRecording(true);
        timer.Parked(host_copies_done.Wait(host_copies_issued));
    }
    BbStats::WaitTimer timer{BbStats::copy_threads_wait_ns};
    BbCopy::WaitAsync();
}

void Scheduler::KickRecording(bool force) {
    FrontCheck check{this, "KickRecording"};
    if (!recording_threaded) {
        return;
    }
    if (check.on) {
        direct_owner.store(0, std::memory_order_release);
    }
    // Callers kick where nobody holds the raw command buffer: deferral resumes.
    direct_mode = false;
    // Batches of tens of KiB keep the queue handoff cheap relative to the work it carries.
    // Hand off the first commands of a burst sooner. Keep normal batching
    // while the recorder already has queued chunks.
    static const bool prompt = [] {
        const auto* env = std::getenv("BB_ELDEN_PROMPT_RECORD");
        return !env || *env != '0';
    }();
    const bool er = BbSettings::Get().elden_ring;
    constexpr auto threshold = 12u;
    if (!force && full_chunks.empty() && record_chunk->Size() < 32 * 1024 &&
        (record_chunk->Size() < threshold * 1024 || !prompt || !er ||
         (use_record_queue ? record_queue.Queued() : queued_chunks.load(std::memory_order_relaxed) != 0))) {
        return;
    }
    if (full_chunks.empty() && record_chunk->Empty()) {
        return;
    }
    // Once visible to the consumer, even an open scope must remain immutable.
    pass_bounds = nullptr;
    // Recycle and publish under one lock. Keep the front chunk valid
    // throughout, including on allocation failure.
    bool wake;
    if (use_record_queue) {
        wake = record_queue.Publish(full_chunks, record_chunk);
    } else {
        std::scoped_lock lk{recorder_mutex};
        std::unique_ptr<RecordChunk> next;
        if (!record_chunk->Empty()) {
            if (free_chunks.empty()) {
                next = std::make_unique<RecordChunk>();
            } else {
                next = std::move(free_chunks.back());
                free_chunks.pop_back();
            }
        }
        for (auto& chunk : full_chunks) {
            recorder_queue.push_back(std::move(chunk));
        }
        if (next) {
            recorder_queue.push_back(std::exchange(record_chunk, std::move(next)));
        }
        wake = recorder_sleeping;
        queued_chunks.store(recorder_queue.size(), std::memory_order_release);
    }
    full_chunks.clear();
    // A busy recorder picks the new chunks up by itself: waking it is a syscall per draw.
    if (wake && !use_record_queue) {
        recorder_cv.notify_one();
    }
    static const bool profile = std::getenv("BB_ELDEN_TASK_TIMING") != nullptr;
    if (er && profile) {
        static thread_local unsigned kicks{}, wakes{}, forced{};
        static thread_local auto start = std::chrono::steady_clock::now();
        forced += force;
        wakes += wake;
        if ((++kicks & 255) == 0) {
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - start).count();
            if (elapsed >= 5.) {
                std::printf("ER219 delivery seconds=%.3f idle=%llu recorder=%llu waits=%llu "
                            "wait_ms=%.3f samePipeline=%llu\n",
                    elapsed,
                    (unsigned long long)direct_labels, (unsigned long long)queued_labels,
                    (unsigned long long)label_waits, double(label_ns) / 1e6,
                    (unsigned long long)cross_pass_skips);
                direct_labels = queued_labels = label_waits = label_ns = cross_pass_skips = 0;
                std::printf("ER216 recorder queue=%d seconds=%.3f kicks=%u forced=%u notify=%u\n",
                            int(use_record_queue), elapsed, kicks, forced, wakes);
                kicks = forced = wakes = 0;
                start = now;
            }
        }
    }
}

void Scheduler::SyncRecording() {
    FrontCheck check{this, "SyncRecording"};
    if (!recording_threaded) {
        return;
    }
    // g2-arm64 diagnosis: BB_SYNC_STATS=1 prints every 5 s how often and how long recording
    // threads waited here, with what was queued for the Vulkan recording thread on entry.
    static const bool stats = std::getenv("BB_SYNC_STATS") != nullptr;
    size_t entry_chunks = 0, entry_bytes = 0;
    bool entry_sleeping = false;
    if (stats) {
        entry_bytes = record_chunk->Size();
        for (const auto& chunk : full_chunks) {
            entry_bytes += chunk->Size();
        }
        entry_chunks = full_chunks.size() + !record_chunk->Empty();
        if (use_record_queue) {
            // Includes detached chunks still executing on the recorder.
            entry_bytes += record_queue.Bytes();
            entry_chunks += record_queue.Count();
            entry_sleeping = record_queue.Sleeping();
        } else {
            std::scoped_lock lk{recorder_mutex};
            for (const auto& chunk : recorder_queue) entry_bytes += chunk->Size();
            entry_chunks += recorder_queue.size();
            entry_sleeping = recorder_sleeping;
        }
    }
    const auto start = stats ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point{};
    KickRecording(true);
    {
        BbStats::WaitTimer timer{BbStats::sync_recording_ns};
        // g2-arm64: a fault on the recording thread may need the owner meanwhile.
        const BbOwnerWait::Scope owner_waits;
        if (use_record_queue) {
            record_queue.Drain();
        } else {
            std::unique_lock lk{recorder_mutex};
            recorder_idle_cv.wait(lk, [this] { return recorder_queue.empty() && !recorder_busy; });
        }
    }
    if (stats) {
        static std::mutex stats_mutex;
        static u64 syncs, ns, max_ns, chunks, bytes, asleep;
        static std::chrono::steady_clock::time_point window_start;
        std::scoped_lock lk{stats_mutex};
        const auto now = std::chrono::steady_clock::now();
        const u64 waited = std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
        ++syncs;
        ns += waited;
        max_ns = std::max(max_ns, waited);
        chunks += entry_chunks;
        bytes += entry_bytes;
        asleep += entry_sleeping;
        if (window_start.time_since_epoch().count() == 0) {
            window_start = now;
        } else if (now - window_start >= std::chrono::seconds(5)) {
            const double secs = std::chrono::duration<double>(now - window_start).count();
            std::printf("Recording syncs over %.1f s: %.0f/s, %.0f us each (max %.0f), %.1f ms/s; "
                        "on entry %.1f chunks, %.1f KiB queued, recorder asleep %.0f%%\n",
                        secs, syncs / secs, ns / 1e3 / syncs, max_ns / 1e3, ns / 1e6 / secs,
                        double(chunks) / syncs, double(bytes) / 1024 / syncs,
                        100.0 * asleep / syncs);
            syncs = ns = max_ns = chunks = bytes = asleep = 0;
            window_start = now;
        }
    }
}

void Scheduler::RecorderThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("bb:VkRecorder");
    BbOwnerWait::helper_thread = true; // g2-arm64: writes fence labels (RecorderFences)
    if (use_record_queue) {
        if (BbSettings::Get().elden_ring)
            std::printf("ER218 queue=1 handoff216=%d wfe=%d prepPool=%d immediateCopy=%d\n",
                int(Er210::Enabled("BB_ELDEN_HANDOFF216")),int(bb_wfe_enabled()),
                int(Er210::Enabled("BB_ELDEN_PREP_POOL217")),int(Er210::Enabled("BB_ELDEN_COPY218")));
        record_queue.Run([this](RecordChunk& chunk) {
            if (FrontCheck::Wanted() && direct_mode)
                ReportFront("recording thread runs commands", "direct mode (raw command buffer held)");
            chunk.Execute(current_cmdbuf);
        }, [](const std::atomic<std::uint32_t>& event) {
            // Arm the word before rechecking ready. A kick or Close changes
            // this same word. Never spin on machines without WFE.
            static const bool short_wait = Er210::Enabled("BB_ELDEN_HANDOFF216");
            if (!short_wait || !bb_wfe_enabled()) return;
            const BbSpinDeadline until{12};
            while (event.load(std::memory_order_acquire) && !until.Passed())
                bb_wait_word(&event, std::uint32_t{1});
        });
        return;
    }
    while (true) {
        // WFE idles until publication. BB_RECORDER_SPIN_US overrides the handoff period.
        static const u64 spin_us = [] {
            if (const char* env = std::getenv("BB_RECORDER_SPIN_US")) {
                return static_cast<u64>(std::max(0, std::atoi(env)));
            }
            // Keep a short handoff window for bursts, then park between batches.
            if (BbSettings::Get().elden_ring)
                return u64{12};
            return u64{BbThreads::Available() >= 12 || bb_wfe_enabled() ? 200u : 20u};
        }();
        const BbSpinDeadline spin_until{spin_us};
        for (u32 spins = 1; spin_us && queued_chunks.load(std::memory_order_acquire) == 0; ++spins) {
            bb_wait_word(&queued_chunks, size_t{0});
            // Without wfe the clock is read every 256 pauses, not per iteration.
            if ((bb_wfe_enabled() || !(spins & 255)) &&
                (stoken.stop_requested() || spin_until.Passed())) {
                break;
            }
        }
        std::unique_ptr<RecordChunk> chunk;
        {
            std::unique_lock lk{recorder_mutex};
            if (recorder_queue.empty()) {
                recorder_sleeping = true;
                recorder_cv.wait(lk, stoken, [this] { return !recorder_queue.empty(); });
                recorder_sleeping = false;
            }
            if (recorder_queue.empty()) {
                return; // stop requested
            }
            chunk = std::move(recorder_queue.front());
            recorder_queue.pop_front();
            queued_chunks.store(recorder_queue.size(), std::memory_order_release);
            recorder_busy = true;
        }
        // current_cmdbuf only changes after SyncRecording(), which waits for this thread, or
        // on this thread (a deferred submission): Execute reads it for every command.
        if (FrontCheck::Wanted() && direct_mode) {
            ReportFront("recording thread runs commands", "direct mode (raw command buffer held)");
        }
        chunk->Execute(current_cmdbuf);
        {
            std::scoped_lock lk{recorder_mutex};
            free_chunks.push_back(std::move(chunk));
            recorder_busy = false;
            if (recorder_queue.empty()) {
                recorder_idle_cv.notify_all();
            }
        }
    }
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick);
}

void Scheduler::WaitSubmitted() {
    const u64 tick = CurrentTick();
    if (tick > 1) {
        Wait(tick - 1);
    }
}

void Scheduler::Wait(u64 tick) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    BbStats::WaitTimer timer{BbStats::tick_wait_ns};
    // g2-arm64: the submission may still be on the recording thread (BB_DEFERRED_SUBMIT).
    const BbOwnerWait::Scope owner_waits;
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return; // every draw comes here
    }
    std::unique_lock lk(pending_ops_mutex);
    // Avoid timeline semaphore queries when no work waits.
    if (pending_ops.empty()) {
        return;
    }
    if (!work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        if ((++pending_polls & 31) != 0 && !BbToggle::Disabled(BbToggle::PendingPollLimit)) {
            return;
        }
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
        num_pending_ops.fetch_sub(1, std::memory_order_release);
    }
}

void Scheduler::AllocateWorkerCommandBuffers() {
    guest_graphics_bind.Invalidate();
    guest_vertex_layout.Invalidate();
    guest_descriptor_memo.Invalidate();
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };

    current_cmdbuf = command_pool.Commit();
    Check(current_cmdbuf.begin(begin_info));

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

namespace {
// g2-arm64: BB_DEFERRED_SUBMIT=1: a submission from a thread that records through the Vulkan
// recording thread is itself recorded: that thread ends the command buffer, submits it and
// begins the next one. Experimental and disabled by default due to device-loss risk.
bool DeferredSubmitWanted() {
    static const bool wanted = [] {
        const char* env = std::getenv("BB_DEFERRED_SUBMIT");
        return env && env[0] == '1';
    }();
    return wanted;
}
} // namespace

void Scheduler::SubmitExecution(SubmitInfo& info) {
    scene_copies.Flush();
    // g2-arm64: a deferred submission takes submit_mutex on the recording thread: none may be
    // pending while this thread holds it and waits for that thread. Direct recording (or
    // deferral off) means the recording thread has nothing queued.
    FrontCheck check{this, "SubmitExecution"};
    const bool defer = DeferredSubmitWanted() && IsRecordingDeferred();
    if (defer && DeferredSubmitsPending() && queue_work_pending && queue_work_pending()) {
        // The submit callback's sparse binds go to the queue now: earlier deferred
        // submissions reach it first, as before.
        SyncRecording();
    }
    std::scoped_lock lk{submit_mutex};
    // bbport: BB_SUBMIT_THREADS=1 names each thread that submits through this scheduler (once).
#ifdef _WIN32 // g2-arm64: Windows-only diagnostics
    static const bool submit_threads = std::getenv("BB_SUBMIT_THREADS") != nullptr;
    if (submit_threads) {
        static std::mutex seen_mutex;
        static std::vector<std::pair<const Scheduler*, u32>> seen;
        const u32 tid = static_cast<u32>(GetCurrentThreadId());
        std::scoped_lock seen_lk{seen_mutex};
        if (std::ranges::find(seen, std::pair<const Scheduler*, u32>{this, tid}) == seen.end()) {
            seen.emplace_back(this, tid);
            PWSTR description = nullptr;
            char name[64] = "?";
            if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &description)) && description) {
                WideCharToMultiByte(CP_UTF8, 0, description, -1, name, sizeof(name), nullptr, nullptr);
                LocalFree(description);
            }
            std::printf("Scheduler %p: first submission from thread %u '%s'%s\n",
                        static_cast<const void*>(this), tid, name, on_submit ? " (draw scheduler)" : "");
        }
    }
    // bbport: the GPU command thread must not submit while the draw recording thread still has
    // work in this command buffer (its sparse binds would miss this submission). Reported once
    // per caller with a stack (module offsets for llvm-symbolizer).
    if (on_submit && g_draw_pipe_busy && g_draw_pipe_busy()) {
        static std::mutex report_mutex;
        static std::vector<void*> reported;
        void* frames[24]{};
        const u16 count = CaptureStackBackTrace(1, 24, frames, nullptr);
        std::scoped_lock report_lk{report_mutex};
        if (count > 2 && std::ranges::find(reported, frames[1]) == reported.end()) {
            reported.push_back(frames[1]);
            const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            std::printf("Scheduler: GPU thread submits while the draw pipe is busy:");
            for (u16 i = 0; i < count; ++i) {
                std::printf(" %llx", static_cast<unsigned long long>(
                                         reinterpret_cast<uintptr_t>(frames[i]) - base));
            }
            std::printf("\n");
        }
    }
#endif
    const u64 signal_value = work_semaphore.NextTick();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndRendering(BbStats::RenderBreak::Submit);
    if (Trail::Active(*this)) {
        Trail::Note({"submit-end", 0, 0, 0, signal_value, info.num_wait_semas, 0, 0});
        Trail::Boundary(*this, true);
    }
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        // Until the next submission's first timestamp: mostly the GPU waiting for it.
        profiler->Mark(GpuProfiler::IdleKey,
                       [] { return std::string{"(between submissions: GPU idle)"}; });
    }
    if (defer && IsRecordingDeferred()) {
        ++deferred_submits_issued;
        static const bool scoped_copies = [] {
            const auto* env = std::getenv("BB_ELDEN_SCOPED_SUBMIT_COPY");
            return env && *env == '1'; // opt-in pending full device validation
        }();
        const bool scoped = scoped_copies && on_submit && BbSettings::Get().elden_ring;
        auto fence = scoped ? BbCopy::CaptureFence() : BbCopy::Fence{};
        Record([this, info, signal_value, scoped, fence = std::move(fence)](vk::CommandBuffer cmdbuf) mutable {
            SubmitRecorded(cmdbuf, info, signal_value, scoped, fence);
        });
        // Commands recorded from here on go to the next command buffer: its dynamic state
        // starts unset.
        dynamic_state.Invalidate();
        KickRecording(true);
        PopPendingOperations();
        return;
    }
    SyncRecording();
    // Guest memory copies into staging read by this submission (copy threads).
    WaitHostCopies();
    Check(current_cmdbuf.end());
    QueueSubmit(current_cmdbuf, info, signal_value);
    work_semaphore.Refresh();
    AllocateWorkerCommandBuffers();

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::SubmitRecorded(vk::CommandBuffer cmdbuf, SubmitInfo& info, u64 signal_value,
                               bool scoped, const BbCopy::Fence& fence) {
    // Guest memory copies into staging read by this submission: this thread ran its own
    // (RecordHostCopy) before; the copy threads' may still run. A recorder that issued
    // additional work or signals after capture must use the original global wait.
    if (scoped && BbCopy::ActivitySerial() == recorder_copy_serial) {
        BbCopy::WaitFence(fence);
    } else {
        BbCopy::WaitAsync();
    }
    recorder_copy_serial = BbCopy::ActivitySerial();
    Check(cmdbuf.end());
    {
        std::scoped_lock lk{submit_mutex};
        QueueSubmit(cmdbuf, info, signal_value);
    }
    work_semaphore.Refresh();
    current_cmdbuf = command_pool.Commit();
    Check(current_cmdbuf.begin(vk::CommandBufferBeginInfo{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    }));
    deferred_submits_done.fetch_add(1, std::memory_order_release);
}

void Scheduler::QueueSubmit(vk::CommandBuffer cmdbuf, SubmitInfo& info, u64 signal_value) {
    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    // A mapping wait can gate vertex, compute or transfer work, even in slot 1.
    static constexpr std::array<vk::PipelineStageFlags, 4> wait_stage_masks = {
        vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands,
    };
    static_assert(wait_stage_masks.size() == std::tuple_size_v<decltype(SubmitInfo::wait_semas)>);
    if (info.num_wait_semas > 2) {
        static const int logged = std::printf("Vulkan multiwait: %u waits\n", info.num_wait_semas);
        (void)logged;
    }

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1U,
        .pCommandBuffers = &cmdbuf,
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    {
        std::scoped_lock lk{g_recent_mutex};
        auto& record = g_recent[g_recent_count++ % g_recent.size()];
        record = {this, timeline, signal_value, info.num_wait_semas, {}, {},
                  g_checkpoint_seq ? g_checkpoint_seq() : 0, std::chrono::steady_clock::now()};
        for (u32 w = 0; w < info.num_wait_semas && w < 4; ++w) {
            record.wait_semaphore[w] = info.wait_semas[w];
            record.wait_value[w] = info.wait_ticks[w];
        }
    }
    ImGui::Core::TextureManager::Submit();
    static const bool submit_stats = std::getenv("BB_SYNC_STATS") != nullptr; // g2-arm64
    const auto t0 = submit_stats ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    const bool tracked = Trail::Active(*this);
    if (tracked) Trail::attempted.store(signal_value);
    const auto ready_tick = info.fence && info.num_wait_semas == 2 ? info.wait_ticks[1] : 0;
    if (info.fence) Loss::Note("submit-begin", info.fence, 0, ready_tick, signal_value);
    auto submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
    if (info.fence) Loss::Note("submit-end", info.fence, int(submit_result), ready_tick, signal_value);
    if (tracked && submit_result == vk::Result::eSuccess) Trail::accepted.store(signal_value);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        std::printf("Device lost during submit scheduler=%p tick=%llu draw=%u\n",
                    static_cast<void*>(this), static_cast<unsigned long long>(signal_value),
                    unsigned(tracked));
        DeviceLost(instance.GetDevice());
    }
    const auto t1 = submit_stats ? std::chrono::steady_clock::now() : t0;

    if (submit_stats) {
        // Time in vkQueueSubmit, and in getting the next command buffer (it may wait for the
        // GPU to release one).
        static std::mutex stats_mutex; // the schedulers submit from different threads
        static u64 submits, submit_ns, alloc_ns, max_ns;
        static std::chrono::steady_clock::time_point window_start;
        std::scoped_lock stats_lk{stats_mutex};
        const auto t2 = std::chrono::steady_clock::now();
        const auto ns = [](auto d) {
            return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
        };
        ++submits;
        submit_ns += ns(t1 - t0);
        alloc_ns += ns(t2 - t1);
        max_ns = std::max(max_ns, ns(t2 - t0));
        if (window_start.time_since_epoch().count() == 0) {
            window_start = t2;
        } else if (t2 - window_start >= std::chrono::seconds(5)) {
            const double secs = std::chrono::duration<double>(t2 - window_start).count();
            std::printf("Submissions over %.1f s: %.0f/s, vkQueueSubmit %.0f us each, next "
                        "command buffer %.0f us each (max both %.0f us)\n",
                        secs, submits / secs, submit_ns / 1e3 / submits, alloc_ns / 1e3 / submits,
                        max_ns / 1e3);
            submits = submit_ns = alloc_ns = max_ns = 0;
            window_start = t2;
        }
    }
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    // A null command buffer only updates the dirty flags, exactly as recording would.
    CommitWith(instance.IsDepthBoundsSupported(), instance.IsDynamicColorWriteMaskSupported(),
               instance.IsAttachmentFeedbackLoopLayoutSupported(), [&](auto&& command) {
                   if (cmdbuf) {
                       command(cmdbuf);
                   }
               });
}

} // namespace Vulkan
