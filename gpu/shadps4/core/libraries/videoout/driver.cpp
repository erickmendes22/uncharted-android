// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <algorithm>
#include <functional>
#include <cmath>
#include <vector>
#include <chrono>
#include <cstdio>
#include <time.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "common/assert.h"
#include "bbport_frame_pacing.h"
#ifdef __ANDROID__
#include "bbport_adpf.h"
extern "C" void runtime_mobile_action(int);
extern "C" uint64_t runtime_elden_grass_sample(void);
#endif
#include "bbport_toggles.h"
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include <array>
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Vulkan {
extern std::atomic<u64> g_bb_compile_ns;
extern std::atomic<u32> g_bb_compiles;
} // namespace Vulkan

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    const char* separate = std::getenv("BB_PRESENT_THREAD");
    separate_swap = !(separate && separate[0] == '0');
    if (separate_swap) {
        swap_thread = std::jthread([&](std::stop_token token) { SwapThread(token); });
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

void VideoOutDriver::RunPresenter(std::function<void()> work, bool if_idle) {
    if (!separate_swap) {
        work();
        return;
    }
    {
        std::scoped_lock lock{swap_mutex};
        if (if_idle && (swap_busy || !swap_queue.empty())) {
            return; // a redraw of the last frame is pointless while frames are queued
        }
        swap_queue.push_back(std::move(work));
    }
    swap_cv.notify_one();
}

void VideoOutDriver::SwapThread(std::stop_token token) {
    Common::SetCurrentThreadName("bb:Present");
    while (true) {
        std::function<void()> work;
        {
            std::unique_lock lock{swap_mutex};
            swap_busy = false;
            if (!swap_cv.wait(lock, token, [this] { return !swap_queue.empty(); })) {
                return;
            }
            work = std::move(swap_queue.front());
            swap_queue.pop_front();
            swap_busy = true;
        }
        work();
    }
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }
    // g2-arm64: the game's display size (its resolution patch): the scene search and the
    // in-game panel use it.
    BbNoteGameDisplaySize(attribute->width, attribute->height);

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };
        Vulkan::FrameCapture::AddDisplayBuffer(address);

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

void VideoOutDriver::Flip(const Request& req) {
    // Update HDR status before presenting, then present the frame (bbport: on the swap thread).
    RunPresenter([this, frame = req.frame, hdr = req.port->is_hdr] {
        presenter->SetHDR(hdr);
        presenter->Present(frame);
    });
    Vulkan::FrameCapture::OnFlip(req.index >= 0 ? req.port->buffer_slots[req.index].address_left
                                                : 0);

    // bbport: BB_FRAME_STATS=1 prints flip rate and frame time spread every 5 seconds.
    static const bool frame_stats = EmulatorSettingsImpl::Flag("BB_FRAME_STATS", false);
    if (frame_stats) {
        using Clock = std::chrono::steady_clock;
        static Clock::time_point window_start = Clock::now(), last = window_start;
        static u32 frames;
        static double worst_ms;
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        worst_ms = std::max(worst_ms, frame_ms);
        static auto last_stall_report = Clock::time_point{};
        const bool report_stall = frame_ms > 40.0 && now - last_stall_report >= std::chrono::seconds(1);
        if (report_stall) last_stall_report = now;
        static std::vector<double> intervals;
        intervals.push_back(frame_ms);
        last = now;
        // Stall diagnostics: what happened during a long frame.
        static u64 last_gpu_ns, last_images, last_image_bytes, last_buffer_bytes;
        static u64 last_t[6], last_minflt, last_sigf, last_pc, last_pp, last_rc, last_rp;
        const u64 pc = BbStats::protect_calls.load(), pp = BbStats::protect_pages.load(),
                  rc = BbStats::protect_revoke_calls.load(), rp = BbStats::protect_revoke_pages.load();
        const u64 minflt = BbStats::gpu_minor_faults.load(), sigf = BbStats::gpu_signal_faults.load();
        static u64 last_copy_cpu, last_copy_sys, last_copy_flt;
        const u64 copy_cpu = BbStats::t_copy_cpu.load(), copy_sys = BbStats::copy_sys_us.load(),
                  copy_flt = BbStats::copy_minflt.load();
        static u64 last_proc_flt, last_copy_ns, last_copy_bytes, last_rf, last_trf, last_twf;
        const u64 rf = BbStats::read_faults.load(), trf = BbStats::t_read_faults.load(),
                  twf = BbStats::t_write_faults.load();
        if (report_stall && last_gpu_ns != 0) {
            std::printf("       fault handlers: %llu read faults %.1f ms, write faults %.1f ms\n",
                        static_cast<unsigned long long>(rf - last_rf), (trf - last_trf) / 1e6,
                        (twf - last_twf) / 1e6);
        }
        last_rf = rf;
        last_trf = trf;
        last_twf = twf;
        const u64 copy_ns = BbStats::t_copy.load(), copy_bytes = BbStats::copy_bytes.load();
        u64 proc_flt = 0;
#ifndef _WIN32
        if (rusage usage{}; getrusage(RUSAGE_SELF, &usage) == 0) {
            proc_flt = usage.ru_minflt;
        }
#endif
        const u64 t_now[6] = {BbStats::t_resident.load(), BbStats::t_protect.load(),
                              BbStats::t_image_create.load(), BbStats::t_refresh.load(),
                              BbStats::t_staging.load(), BbStats::t_host_wait.load()};
        static u64 last_draws, last_dispatches, last_subs, last_sys, last_user, last_invol, last_vol;
        const u64 draws = BbStats::draws.load(), dispatches = BbStats::dispatches.load(),
                  subs = BbStats::submissions.load(), sys_us = BbStats::gpu_sys_us.load(),
                  user_us = BbStats::gpu_user_us.load(), invol = BbStats::gpu_invol_switches.load(),
                  vol = BbStats::gpu_vol_switches.load();
        u64 gpu_ns = 0;
        if (const int clock = BbStats::gpu_thread_clock.load(); clock != -1) {
            timespec ts{};
            clock_gettime(static_cast<clockid_t>(clock), &ts);
            gpu_ns = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
        }
        const u64 images = BbStats::images_registered.load();
        const u64 image_bytes = BbStats::image_upload_bytes.load();
        const u64 buffer_bytes = BbStats::buffer_upload_bytes.load();
        if (report_stall && last_gpu_ns != 0) {
            std::printf("Stall: %.1f ms frame; GPU thread on CPU %.1f ms; %llu images registered, "
                        "%.1f MB image uploads, %.1f MB buffer uploads\n",
                        frame_ms, (gpu_ns - last_gpu_ns) / 1e6,
                        static_cast<unsigned long long>(images - last_images),
                        (image_bytes - last_image_bytes) / 1e6,
                        (buffer_bytes - last_buffer_bytes) / 1e6);
            std::printf("       %llu draws, %llu dispatches, %llu submissions; GPU thread user %.1f ms, "
                        "kernel %.1f ms, %llu preempted, %llu waits\n",
                        static_cast<unsigned long long>(draws - last_draws),
                        static_cast<unsigned long long>(dispatches - last_dispatches),
                        static_cast<unsigned long long>(subs - last_subs), (user_us - last_user) / 1e3,
                        (sys_us - last_sys) / 1e3, static_cast<unsigned long long>(invol - last_invol),
                        static_cast<unsigned long long>(vol - last_vol));
        }
        if (report_stall && last_gpu_ns != 0) {
            std::printf("       ms in: resident %.1f, protect %.1f, image create %.1f, "
                        "image refresh %.1f, staging %.1f, waiting for host copies %.1f\n",
                        (t_now[0] - last_t[0]) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                        (t_now[2] - last_t[2]) / 1e6, (t_now[3] - last_t[3]) / 1e6,
                        (t_now[4] - last_t[4]) / 1e6, (t_now[5] - last_t[5]) / 1e6);
            std::printf("       GPU thread page faults %llu (process %llu), protection faults %llu; "
                        "protect calls %llu (%llu pages), of which write-revoking %llu (%llu pages)\n",
                        static_cast<unsigned long long>(minflt - last_minflt),
                        static_cast<unsigned long long>(proc_flt - last_proc_flt),
                        static_cast<unsigned long long>(sigf - last_sigf),
                        static_cast<unsigned long long>(pc - last_pc),
                        static_cast<unsigned long long>(pp - last_pp),
                        static_cast<unsigned long long>(rc - last_rc),
                        static_cast<unsigned long long>(rp - last_rp));
        }
        last_pc = pc;
        last_pp = pp;
        last_rc = rc;
        last_rp = rp;
        last_minflt = minflt;
        if (report_stall && last_gpu_ns != 0 && copy_ns > last_copy_ns) {
            std::printf("       guest copies %.1f MB in %.1f thread-ms, %.1f ms on CPU (kernel %.1f ms, "
                        "%llu page faults in large copies) (%.2f GB/s per thread)\n",
                        (copy_bytes - last_copy_bytes) / 1e6, (copy_ns - last_copy_ns) / 1e6,
                        (copy_cpu - last_copy_cpu) / 1e6, (copy_sys - last_copy_sys) / 1e3,
                        static_cast<unsigned long long>(copy_flt - last_copy_flt),
                        double(copy_bytes - last_copy_bytes) / double(copy_ns - last_copy_ns));
        }
        last_copy_ns = copy_ns;
        last_copy_cpu = copy_cpu;
        last_copy_sys = copy_sys;
        last_copy_flt = copy_flt;
        last_copy_bytes = copy_bytes;
        last_proc_flt = proc_flt;
        last_sigf = sigf;
        std::copy(std::begin(t_now), std::end(t_now), std::begin(last_t));
        last_draws = draws;
        last_dispatches = dispatches;
        last_subs = subs;
        last_sys = sys_us;
        last_user = user_us;
        last_invol = invol;
        last_vol = vol;
        last_gpu_ns = gpu_ns;
        last_images = images;
        last_image_bytes = image_bytes;
        last_buffer_bytes = buffer_bytes;
        ++frames;
        const double window = std::chrono::duration<double>(now - window_start).count();
#ifdef __ANDROID__
        if (BbSettings::Get().elden_ring) {
            static constexpr unsigned caps[]{15360,14336,12288,10240,8192,6144,4096};
            static unsigned over[7]{}, samples{}, peak{}, active{}, full{};
            const auto value=runtime_elden_grass_sample();
            if (value) {
                const unsigned limit=unsigned(value>>32), used=unsigned(value);
                if (active!=limit) {
                    std::fill_n(over,7,0u);
                    samples=peak=full=0;
                    active=limit;
                }
                ++samples;
                peak=std::max(peak,used);
                full+=used==limit;
                for (unsigned i=0;i<7;++i) over[i]+=used>caps[i];
            }
            if (window>=5.0) {
                std::printf("ER217 grass limit=%u samples=%u peakUsed=%u full=%u "
                            "above15360/14336/12288/10240/8192/6144/4096=%u/%u/%u/%u/%u/%u/%u\n",
                            active,samples,peak,full,over[0],over[1],over[2],over[3],over[4],over[5],over[6]);
                std::fill_n(over,7,0u);
                samples=peak=full=0;
            }
        }
#endif
        if (window >= 5.0) {
            const u32 compiles = Vulkan::g_bb_compiles.exchange(0);
            const u64 compile_ns = Vulkan::g_bb_compile_ns.exchange(0);
            const u64 direct = Vulkan::Scheduler::direct_recordings.exchange(0);
            const u64 faults = BbStats::tracker_faults.exchange(0);
            // GPU command thread CPU time per draw: comparable between builds even when the scene
            // (and so the frame rate) differs a little.
            static u64 window_draws = 0, window_gpu_us = 0;
            const u64 all_draws = BbStats::draws.load();
            const u64 gpu_us = BbStats::gpu_user_us.load() + BbStats::gpu_sys_us.load();
            const double us_per_draw = all_draws > window_draws
                                           ? double(gpu_us - window_gpu_us) / (all_draws - window_draws)
                                           : 0.0;
            const double draws_per_frame = frames ? double(all_draws - window_draws) / frames : 0.0;
            window_draws = all_draws;
            window_gpu_us = gpu_us;
            const u64 side_downloads = BbStats::gpu_side_downloads.exchange(0);
            std::printf("Frame stats: %.1f FPS, worst frame %.1f ms (vblank %u Hz); "
                        "%u shader/pipeline compiles, %.1f ms; %llu recorder syncs; "
                        "%.0f write faults/s (%.0f/s over dead GPU data, %.0f/s merged, "
                        "%.0f/s read back, %.0f/s on the side queue, %.0f us each), "
                        "%lld hot pages; GPU thread %.2f us/draw, "
                        "%.0f draws/frame, idle %.1f%%; blocked: recorder %.1f%%, host copies "
                        "%.1f%% (%.0f/frame), copy threads %.1f%%, GPU ticks %.1f%%; "
                        "reduced-size draws %.0f/frame of %.0f in the scene\n",
                        frames / window, worst_ms, EmulatorSettings.GetVblankFrequency(), compiles,
                        compile_ns / 1e6, static_cast<unsigned long long>(direct),
                        faults / window, BbStats::dead_gpu_drops.exchange(0) / window,
                        BbStats::gpu_merges.exchange(0) / window,
                        BbStats::gpu_read_backs.exchange(0) / window,
                        side_downloads / window,
                        side_downloads ? BbStats::gpu_side_download_ns.exchange(0) / 1e3 /
                                             side_downloads
                                       : 0.0,
                        static_cast<long long>(BbStats::hot_pages.load()),
                        us_per_draw, draws_per_frame,
                        BbStats::gpu_idle_ns.exchange(0) / (window * 1e7),
                        BbStats::sync_recording_ns.exchange(0) / (window * 1e7),
                        BbStats::host_copies_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(BbStats::host_copy_waits.exchange(0)) / frames : 0.0,
                        BbStats::copy_threads_wait_ns.exchange(0) / (window * 1e7),
                        BbStats::tick_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(BbStats::reduced_draws.exchange(0)) / frames : 0.0,
                        frames ? double(BbStats::scene_draws.exchange(0)) / frames : 0.0);
#ifndef _WIN32
            // Only three clock queries per reporting window, not per draw or
            // fault. Process CPU contains both stages; these rows are not additive.
            static int prev_cpu_clock[3] = {-1, -1, -1};
            static u64 prev_cpu_ns[3]{};
            const int cpu_clocks[] = {static_cast<int>(CLOCK_PROCESS_CPUTIME_ID),
                BbStats::gpu_thread_clock.load(), BbStats::draw_thread_clock.load()};
            const char* cpu_names[] = {"process", "stage A", "stage B"};
            for (unsigned i = 0; i < std::size(cpu_clocks); ++i) {
                timespec ts{};
                if (cpu_clocks[i] == -1 || clock_gettime(static_cast<clockid_t>(cpu_clocks[i]), &ts)) {
                    prev_cpu_clock[i] = -1;
                    continue;
                }
                const u64 ns = u64(ts.tv_sec)*1000000000ull + u64(ts.tv_nsec);
                if (prev_cpu_clock[i] == cpu_clocks[i] && ns >= prev_cpu_ns[i]) {
                    const double delta_ns = double(ns-prev_cpu_ns[i]);
                    std::printf("Elden CPU execution %s: %.3f on-CPU-ms/frame, %.1f%% of one core\n",
                        cpu_names[i], delta_ns/frames/1e6, delta_ns/(window*1e7));
                }
                prev_cpu_clock[i] = cpu_clocks[i];
                prev_cpu_ns[i] = ns;
            }
#endif
            // Elapsed call durations divided by presented frames, including lock
            // waits and preemption. These are not on-CPU or critical-path sums.
            // Nested timers overlap. Cumulative counters remain available to other reporters.
            static u64 previous[21]{};
            const u64 values[21] = {
                BbStats::t_protect.load(), BbStats::t_write_faults.load(), BbStats::t_read_faults.load(),
                BbStats::t_resident.load(), BbStats::t_sparse_alloc.load(), BbStats::t_refresh.load(),
                BbStats::t_bind_resources.load(), BbStats::t_bind_buffers.load(),
                BbStats::t_bind_textures.load(), pc, BbStats::arena_requests.load(),
                BbStats::arena_allocations.load(), BbStats::arena_bound_bytes.load(),
                BbStats::find_image_hits.load(), BbStats::find_image_misses.load(),
                BbStats::scatter_ranges.load(), BbStats::scatter_saved.load(),
                BbStats::scatter_candidates.load(), BbStats::scatter_eligible.load(),
                BbStats::scene_stream_size.load(), BbStats::midframe_flushes.load()
            };
            double delta[21]{};
            for (u32 i=0; i<21; ++i) {
                delta[i] = double(values[i] - previous[i]) / frames;
                previous[i] = values[i];
            }
            std::printf("Elden costs per presented frame (elapsed-ms, nested): protect %.3f (%0.1f calls), write fault %.3f, read fault %.3f, resident %.3f (allocate %.3f), refresh %.3f, bind %.3f (buffers %.3f, textures %.3f)%s\n",
                delta[0]/1e6,delta[9],delta[1]/1e6,delta[2]/1e6,delta[3]/1e6,delta[4]/1e6,
                delta[5]/1e6,delta[6]/1e6,delta[7]/1e6,delta[8]/1e6,
                BbStats::SampleNestedBinds() ? " [buffers/textures estimated 1/16]" : "");
            std::printf("Elden work per presented frame: residency %.2f requests -> %.2f allocs, %.2f KiB bound; image cache %.1f hits / %.1f misses; scatter %.1f ranges, %.1f saved, %.1f candidates / %.1f eligible; scene stream %.1f KiB; midframe flush %.2f\n",
                delta[10],delta[11],delta[12]/1024,delta[13],delta[14],delta[15],delta[16],
                delta[17],delta[18],delta[19]/1024,delta[20]);
            static u64 prev_target_hits=0, prev_target_misses=0;
            const u64 target_hits=BbStats::find_image_target_hits.load(std::memory_order_relaxed),
                target_misses=BbStats::find_image_target_misses.load(std::memory_order_relaxed);
            std::printf("Elden render-target image cache: %.1f hits/frame, %.1f misses/frame\n",
                double(target_hits-prev_target_hits)/frames,
                double(target_misses-prev_target_misses)/frames);
            prev_target_hits=target_hits;prev_target_misses=target_misses;
            static u64 prev_alias_hits=0, prev_target_alias_hits=0;
            const u64 alias_hits=BbStats::find_image_alias_hits.load(std::memory_order_relaxed),
                target_alias_hits=BbStats::find_image_target_alias_hits.load(std::memory_order_relaxed);
            std::printf("Elden exact-alias image reuse: %.1f hits/frame, %.1f render-target hits/frame (subsets of cache hits)\n",
                double(alias_hits-prev_alias_hits)/frames,
                double(target_alias_hits-prev_target_alias_hits)/frames);
            prev_alias_hits=alias_hits;prev_target_alias_hits=target_alias_hits;
            static u64 prev_identity_scope[6]{};
            const u64 identity_scope[] = {
                BbStats::find_image_extended_hits.load(std::memory_order_relaxed),
                BbStats::find_image_extended_texture_hits.load(std::memory_order_relaxed),
                BbStats::find_image_extended_storage_hits.load(std::memory_order_relaxed),
                BbStats::find_image_extended_render_target_hits.load(std::memory_order_relaxed),
                BbStats::find_image_extended_depth_target_hits.load(std::memory_order_relaxed),
                BbStats::find_image_extended_video_out_hits.load(std::memory_order_relaxed)};
            double identity_scope_delta[6]{};
            for (unsigned i = 0; i < 6; ++i) {
                identity_scope_delta[i] = double(identity_scope[i] - prev_identity_scope[i]) / frames;
                prev_identity_scope[i] = identity_scope[i];
            }
            std::printf("Elden exact-image identity: all binding types, volume-key guarded; extended %.1f hits/frame (texture %.1f, storage %.1f, render-target %.1f, depth-target %.1f, video-out %.1f; subsets of cache hits)\n",
                identity_scope_delta[0], identity_scope_delta[1], identity_scope_delta[2],
                identity_scope_delta[3], identity_scope_delta[4], identity_scope_delta[5]);
            static u64 prev_completion[2][4]{};
            const BbStats::CompletionWaitMetrics* completion_metrics[] = {
                &BbStats::host_completion_wait, &BbStats::signal_completion_wait};
            const char* completion_names[] = {"host-copy", "ordered-signal"};
            for (unsigned i=0; i<2; ++i) {
                const auto& metrics=*completion_metrics[i];
                const u64 current[]={metrics.calls.load(std::memory_order_relaxed),
                    metrics.wall_ns.load(std::memory_order_relaxed),
                    metrics.cpu_ns.load(std::memory_order_relaxed),
                    metrics.parks.load(std::memory_order_relaxed)};
                std::printf("Elden completion %s: %.2f waits/frame, %.3f elapsed-ms/frame, %.3f on-CPU-ms/frame, %.2f parks/frame\n",
                    completion_names[i], double(current[0]-prev_completion[i][0])/frames,
                    double(current[1]-prev_completion[i][1])/frames/1e6,
                    double(current[2]-prev_completion[i][2])/frames/1e6,
                    double(current[3]-prev_completion[i][3])/frames);
                std::copy(std::begin(current),std::end(current),std::begin(prev_completion[i]));
            }
            static u64 prev_descriptor[7]{};
            const u64 descriptors[]={BbStats::descriptor_deferred_calls.load(),
                BbStats::descriptor_deferred_writes.load(), BbStats::descriptor_deferred_bytes.load(),
                BbStats::descriptor_deferred_payloads.load(), BbStats::descriptor_direct_calls.load(),
                BbStats::descriptor_set_calls.load(), BbStats::descriptor_pack_fallbacks.load()};
            double descriptor_delta[7]{};
            for(unsigned i=0;i<7;++i) {
                descriptor_delta[i]=double(descriptors[i]-prev_descriptor[i])/frames;
                prev_descriptor[i]=descriptors[i];
            }
            std::printf("Elden descriptor recording: deferred %.1f calls/frame, %.1f writes/frame, %.1f KiB/frame, %.1f payloads/frame; direct %.1f, sets %.1f, pack fallback %.1f calls/frame\n",
                descriptor_delta[0],descriptor_delta[1],descriptor_delta[2]/1024,
                descriptor_delta[3],descriptor_delta[4],descriptor_delta[5],descriptor_delta[6]);
            static u64 prev_depth_none=0,prev_depth_sampled=0;
            const u64 depth_none=BbStats::depth_store_none_passes.load(),
                depth_sampled=BbStats::depth_sampled_readonly_draws.load();
            std::printf("Elden depth read-only: %.1f STORE_NONE passes/frame, %.1f sampled read-only draws/frame\n",
                double(depth_none-prev_depth_none)/frames,double(depth_sampled-prev_depth_sampled)/frames);
            prev_depth_none=depth_none;prev_depth_sampled=depth_sampled;
            static u64 prev_work_reduction[6]{};
            const u64 work_reduction[] = {
                BbStats::shadow_area_passes.load(), BbStats::shadow_area_pixels_saved.load(),
                BbStats::sparse_copy_batches.load(), BbStats::prep_resources_reused.load(),
                BbStats::prep_resources_generated.load(), BbStats::prep_obsolete_suffixes.load()};
            double work_delta[6]{};
            for (u32 i = 0; i < 6; ++i) {
                work_delta[i] = double(work_reduction[i] - prev_work_reduction[i]) / frames;
                prev_work_reduction[i] = work_reduction[i];
            }
            std::printf("Elden work reduction: %.1f restricted shadow passes/frame, %.2f Mpix render-area reduction/frame; %.1f exact sparse copies/frame; prep %.1f reused / %.1f generated stages/frame, %.1f obsolete suffixes/frame\n",
                        work_delta[0], work_delta[1] / 1e6, work_delta[2], work_delta[3],
                        work_delta[4], work_delta[5]);
            static u64 prev_region[5]{};
            const u64 region[] = {BbStats::find_image_region_samples.load(),
                BbStats::find_image_region_entries.load(), BbStats::find_image_region_overlaps.load(),
                BbStats::find_image_region_exact.load(), BbStats::find_image_region_aliased_exact.load()};
            const u64 region_samples = region[0]-prev_region[0];
            const double region_divisor = region_samples ? double(region_samples) : 1.0;
            std::printf("Elden image region lookup (sampled 1/64 misses): %llu samples, %.2f entries/lookup, %.2f unique overlaps/lookup, %.1f%% exact, %.1f%% aliased exact\n",
                static_cast<unsigned long long>(region_samples),
                double(region[1]-prev_region[1])/region_divisor,
                double(region[2]-prev_region[2])/region_divisor,
                100.0*double(region[3]-prev_region[3])/region_divisor,
                100.0*double(region[4]-prev_region[4])/region_divisor);
            std::copy(std::begin(region), std::end(region), std::begin(prev_region));
            static u64 prev_detail[6]{};
            const u64 detail[]={BbStats::t_fault_drain.load(),BbStats::t_fault_buffer.load(),
                BbStats::t_fault_texture.load(),BbStats::fault_windows_combined.load(),
                BbStats::desc_decode_hits.load(),BbStats::desc_decode_misses.load()};
            double diff[6]{};
            for(unsigned i=0;i<6;++i){diff[i]=double(detail[i]-prev_detail[i])/frames;prev_detail[i]=detail[i];}
            std::printf("Elden fault split (elapsed-ms/frame, includes non-fault invalidations): drain %.3f buffer %.3f texture %.3f; combined windows %.1f; T# decode hits %.1f misses %.1f\n",
                diff[0]/1e6,diff[1]/1e6,diff[2]/1e6,diff[3],diff[4],diff[5]);
            static u64 prev_extended_hits = 0, prev_extended_misses = 0;
            const u64 extended_hits = BbStats::desc_decode_extended_hits.load();
            const u64 extended_misses = BbStats::desc_decode_extended_misses.load();
            std::printf("Elden extended T# decode cache: %.1f hits/frame, %.1f misses/frame (subset of total T#)\n",
                double(extended_hits-prev_extended_hits)/frames,
                double(extended_misses-prev_extended_misses)/frames);
            prev_extended_hits = extended_hits;
            prev_extended_misses = extended_misses;
            if (BbStats::TrackerLockStatsEnabled()) {
                static u64 prev_fault_lock[3]{};
                const u64 fault_lock[] = {BbStats::fault_buffer_lock_calls.load(),
                    BbStats::fault_buffer_lock_waits.load(), BbStats::t_fault_buffer_lock_wait.load()};
                std::printf("Elden buffer invalidation lock: %.1f requests/frame, %.1f contended/frame, %.3f elapsed-ms/frame waiting\n",
                    double(fault_lock[0]-prev_fault_lock[0])/frames,
                    double(fault_lock[1]-prev_fault_lock[1])/frames,
                    double(fault_lock[2]-prev_fault_lock[2])/frames/1e6);
                std::copy(std::begin(fault_lock), std::end(fault_lock), std::begin(prev_fault_lock));
            }
            static u64 prev_break[static_cast<unsigned>(BbStats::RenderBreak::Count)]{};
            const char* break_names[]={"state","submit","profile","transfer","barrier","other"};
            std::printf("Render breaks/frame:");
            for(unsigned i=0;i<std::size(prev_break);++i){
                const u64 n=BbStats::render_breaks[i].load();
                std::printf(" %s=%.1f",break_names[i],double(n-prev_break[i])/frames);prev_break[i]=n;
            }
            std::printf("\n");
            std::array<std::pair<u64,u64>,8> top_faults{};
            for(auto& slot:BbStats::fault_samples){
                auto n=slot.count.exchange(0,std::memory_order_relaxed);
                if(n>top_faults.back().first){
                    top_faults.back()={n,slot.page.load(std::memory_order_relaxed)};
                    std::sort(top_faults.begin(),top_faults.end(),std::greater<>{});
                }
            }
            static u64 prev_load_ns[static_cast<unsigned>(BbStats::CpuLoad::Count)]{};
            static u64 prev_load_n[static_cast<unsigned>(BbStats::CpuLoad::Count)]{};
            const char* load_names[]={"compute","depth-only","G-buffer","other graphics"};
            for(unsigned i=0;i<std::size(prev_load_ns);++i){
                const u64 ns=BbStats::load_bind_ns[i].load(), n=BbStats::load_bind_count[i].load();
                std::printf("CPU load %s: %.3f elapsed-ms/frame, %.1f binds/frame\n",load_names[i],
                    double(ns-prev_load_ns[i])/frames/1e6,double(n-prev_load_n[i])/frames);
                prev_load_ns[i]=ns;prev_load_n[i]=n;
            }
            static u64 prev_geometry_n{}, prev_geometry_bytes{};
            const u64 geometry_n = BbStats::geometry_spill_count.load();
            const u64 geometry_bytes = BbStats::geometry_spill_bytes.load();
            std::printf("Elden G-buffer open pass extra stream: %.1f bindings/frame, %.1f KiB/frame\n",
                        double(geometry_n - prev_geometry_n) / frames,
                        double(geometry_bytes - prev_geometry_bytes) / frames / 1024);
            prev_geometry_n = geometry_n;
            prev_geometry_bytes = geometry_bytes;
            static u64 prev_budget_n=0, prev_budget_bytes=0;
            const u64 budget_n=BbStats::scene_stream_budget_denied.load(),
                budget_bytes=BbStats::scene_stream_budget_bytes.load();
            std::printf("Elden G-buffer stream budget: %.1f dirty candidates/frame rejected, %.1f KiB/frame (before GPU/alias checks)\n",
                double(budget_n-prev_budget_n)/frames,double(budget_bytes-prev_budget_bytes)/frames/1024);
            prev_budget_n=budget_n;prev_budget_bytes=budget_bytes;
            static u64 prev_stream_hits=0, prev_stream_bytes=0;
            const u64 stream_hits=BbStats::scene_stream_reused.load(),
                stream_bytes=BbStats::scene_stream_reused_bytes.load();
            std::printf("Elden G-buffer exact stream reuse: %.1f bindings/frame, %.1f KiB/frame\n",
                        double(stream_hits-prev_stream_hits)/frames,
                        double(stream_bytes-prev_stream_bytes)/frames/1024);
            prev_stream_hits=stream_hits;prev_stream_bytes=stream_bytes;
            // Fixed-size diagnostics, once per existing five-second CPU window.
            const auto per_frame = [](const auto& counter, u64& previous) {
                const u64 current = counter.load(std::memory_order_relaxed);
                const double result = double(current - previous) / frames;
                previous = current;
                return result;
            };
            static u64 prev_draw_groups[4]{}, prev_depth_fs[2]{}, prev_vrs_draws{};
            double group_draws[4]{}, depth_fs[2]{};
            for (unsigned i=0;i<4;++i) group_draws[i] = per_frame(BbStats::elden_draw_groups[i], prev_draw_groups[i]);
            for (unsigned i=0;i<2;++i) depth_fs[i] = per_frame(BbStats::elden_depth_fragments_elided[i], prev_depth_fs[i]);
            std::printf("Elden draw coverage/frame: shadow %.1f (FS elided %.1f), other depth %.1f (FS elided %.1f), G-buffer %.1f (VRS %.1f), other color %.1f\n",
                group_draws[0], depth_fs[0], group_draws[1], depth_fs[1], group_draws[2],
                per_frame(BbStats::elden_vrs_draws,prev_vrs_draws), group_draws[3]);
            static u64 prev_hot_draws[4]{}, prev_hot_vrs[4]{};
            const char* hot_hashes[] = {"455f6cb8","9c0e8998","b572822e","8fb80459"};
            std::printf("Elden hot PS draws/frame (VRS/total):");
            for (unsigned i=0;i<4;++i) {
                const auto vrs = per_frame(BbStats::elden_hot_shader_vrs[i],prev_hot_vrs[i]);
                const auto total = per_frame(BbStats::elden_hot_shader_draws[i],prev_hot_draws[i]);
                std::printf(" %s=%.1f/%.1f",hot_hashes[i],vrs,total);
            }
            std::printf("\n");
            static u64 prev_depth_candidates=0, prev_depth_elided=0, prev_graphics_binds_elided=0,
                prev_graphics_attempts=0, prev_graphics_candidates=0;
            std::printf("Elden draw work/frame: direct depth candidates %.1f skipped %.1f; graphics binds attempted %.1f redundant %.1f skipped %.1f\n",
                per_frame(BbStats::elden_depth_test_draw_candidates,prev_depth_candidates),
                per_frame(BbStats::elden_depth_test_draws_skipped,prev_depth_elided),
                per_frame(BbStats::elden_graphics_bind_attempts,prev_graphics_attempts),
                per_frame(BbStats::elden_graphics_bind_candidates,prev_graphics_candidates),
                per_frame(BbStats::elden_graphics_binds_skipped,prev_graphics_binds_elided));
            static u64 prev_bounded{}, prev_reuse{}, prev_clamps{};
            std::printf("Elden vertex/frame: bounded %.1f layout reuse %.1f clamped %.1f\n",
                        per_frame(BbStats::vertex_bounded, prev_bounded),
                        per_frame(BbStats::vertex_layout_reuse, prev_reuse),
                        per_frame(BbStats::vertex_clamps, prev_clamps));
            static u64 prev_bind_samples=0, prev_bind_cpu_ns=0;
            const u64 bind_samples = BbStats::elden_graphics_bind_cpu_samples.load(std::memory_order_relaxed);
            const u64 bind_cpu_ns = BbStats::elden_graphics_bind_cpu_ns.load(std::memory_order_relaxed);
            const auto delta_samples = bind_samples-prev_bind_samples;
            if (delta_samples) {
                std::printf("Elden graphics bind CPU sample: %llu calls (1/64), %.3f us/call inclusive clock overhead\n",
                    static_cast<unsigned long long>(delta_samples), double(bind_cpu_ns-prev_bind_cpu_ns)/delta_samples/1000.0);
            } else {
                std::printf("Elden graphics bind CPU sample: unavailable in this window\n");
            }
            prev_bind_samples=bind_samples;prev_bind_cpu_ns=bind_cpu_ns;
            static u64 prev_depth_blockers[static_cast<unsigned>(BbStats::DepthDrawBlocker::Count)]{};
            const char* depth_blocker_names[]={"fragment/target","redirect/debug","attachment","vertex","metadata","scope/hazard"};
            std::printf("Elden direct depth first blocker/frame:");
            for (unsigned i=0;i<std::size(prev_depth_blockers);++i)
                std::printf(" %s=%.1f",depth_blocker_names[i],per_frame(BbStats::elden_depth_blockers[i],prev_depth_blockers[i]));
            std::printf("\n");
            static u64 prev_texture_sets[7]{},prev_set_samples[2]{},prev_set_ns[2]{};
            double set_us[2]{};
            u64 set_samples[2]{};
            for(unsigned i=0;i<2;++i) {
                const auto n=BbStats::elden_texture_set_sample_count[i].load(std::memory_order_relaxed);
                const auto ns=BbStats::elden_texture_set_sample_ns[i].load(std::memory_order_relaxed);
                set_samples[i]=n-prev_set_samples[i];
                if(set_samples[i])set_us[i]=double(ns-prev_set_ns[i])/set_samples[i]/1000.0;
                prev_set_samples[i]=n;prev_set_ns[i]=ns;
            }
            const auto set_hits=per_frame(BbStats::elden_texture_set_hits,prev_texture_sets[0]);
            const auto set_misses=per_frame(BbStats::elden_texture_set_misses,prev_texture_sets[1]);
            const auto generation_misses=per_frame(BbStats::elden_texture_set_generation_misses,prev_texture_sets[2]);
            const auto reused=per_frame(BbStats::elden_texture_set_images,prev_texture_sets[3]);
            const auto regional_checks=per_frame(BbStats::elden_texture_set_regional_checks,prev_texture_sets[4]);
            const auto regional_hits=per_frame(BbStats::elden_texture_set_regional_hits,prev_texture_sets[5]);
            const auto regional_ms=per_frame(BbStats::t_elden_texture_set_regional,prev_texture_sets[6])/1e6;
            std::printf("Elden exact texture sets/frame: hits %.1f misses %.1f (generation %.1f), image bindings reused %.1f; regional %.1f/%.1f rescued, %.3f ms/frame; hit/miss %.3f/%.3f us (%llu/%llu samples)\n",
                set_hits,set_misses,generation_misses,reused,regional_hits,regional_checks,regional_ms,
                set_us[1],set_us[0],(unsigned long long)set_samples[1],(unsigned long long)set_samples[0]);
            std::printf("Elden sampled fault pages (1/8; collisions %llu):",
                static_cast<unsigned long long>(BbStats::fault_samples_dropped.exchange(0)));
            for(auto [n,page]:top_faults) if(n)
                std::printf(" %#llx:%llu",static_cast<unsigned long long>((page-1)<<12),
                    static_cast<unsigned long long>(n));
            std::printf("\n");
            // Frame pacing: spread of the guest flip intervals (judder that the mean hides).
            if (intervals.size() > 2) {
                std::vector<double> sorted = intervals;
                std::sort(sorted.begin(), sorted.end());
                const double median = sorted[sorted.size() / 2];
                double sum = 0, sq = 0;
                u32 spikes = 0;
                for (const double ms : intervals) {
                    sum += ms;
                    sq += ms * ms;
                    spikes += ms > 1.5 * median;
                }
                const double mean = sum / intervals.size();
                std::printf("Frame pacing: median %.2f ms, stddev %.2f ms, p99 %.2f ms, "
                            "%u frames over 1.5x median\n",
                            median, std::sqrt(std::max(0.0, sq / intervals.size() - mean * mean)),
                            sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)], spikes);
            }
            intervals.clear();
            window_start = now;
            frames = 0;
            worst_ms = 0;
        }
    }

    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // Reset prev flip label
    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;
}

void VideoOutDriver::DrawBlankFrame() {
    RunPresenter([this] {
        const auto empty_frame = presenter->PrepareBlankFrame(true);
        presenter->Present(empty_frame, false, false);
    }, true);
}

void VideoOutDriver::DrawLastFrame() {
    RunPresenter([this] {
        const auto frame = presenter->PrepareLastFrame();
        if (frame != nullptr) {
            presenter->Present(frame, true);
        }
    }, true);
}

namespace {
/// bbport diagnosis: when the guest submitted its last flip, and the gap before it.
std::atomic<s64> last_flip_submit_ns{0}, last_flip_interval_ns{0};
} // namespace

namespace {
std::atomic<u64> eop_flips_reached{0};
std::mutex eop_flip_mutex;
std::condition_variable eop_flip_cv;
} // namespace

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    if (index != -1) {
        const s64 now = std::chrono::steady_clock::now().time_since_epoch().count();
        const s64 last = last_flip_submit_ns.exchange(now, std::memory_order_relaxed);
        const s64 gap = last ? now - last : 0;
        last_flip_interval_ns.store(gap, std::memory_order_relaxed);
        // BB_FLIP_LOG=1: the gaps between the guest's flips (its frame times), every 5 s.
        static const bool flip_log = [] {
            const char* env = std::getenv("BB_FLIP_LOG");
            return env && env[0] == '1';
        }();
        if (flip_log && gap) {
            static std::array<u32, 6> buckets{};
            static s64 window = now;
            const s64 ms = gap / 1'000'000;
            ++buckets[ms < 4 ? 0 : ms < 10 ? 1 : ms < 15 ? 2 : ms < 20 ? 3 : ms < 40 ? 4 : 5];
            if (now - window >= 5'000'000'000) {
                std::printf("Flip gaps: <4 ms %u, 4-10 %u, 10-15 %u, 15-20 %u, 20-40 %u, 40+ %u\n",
                            buckets[0], buckets[1], buckets[2], buckets[3], buckets[4],
                            buckets[5]);
                buckets.fill(0);
                window = now;
            }
        }
    }
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }

    if (index != -1 && BbSettings::Get().spider_man) {
        BbStats::game_flips_requested.fetch_add(1, std::memory_order_relaxed);
        if (!is_eop) {
            BbStats::game_flips_submitted.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
        {
            std::scoped_lock lock{eop_flip_mutex};
            eop_flips_reached.fetch_add(1, std::memory_order_relaxed);
        }
        eop_flip_cv.notify_all();
    }

    return true;
}

u64 EopFlipsReached() {
    return eop_flips_reached.load(std::memory_order_relaxed);
}

void WaitEopFlipsReached(u64 count, u32 timeout_ms) {
    std::unique_lock lock{eop_flip_mutex};
    eop_flip_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [count] {
        return eop_flips_reached.load(std::memory_order_relaxed) >= count;
    });
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
#ifdef __ANDROID__
    BbAdpf::FrameSubmitted();
    static std::once_flag first_game_frame;
    std::call_once(first_game_frame,[]{runtime_mobile_action(2);});
#endif
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
    }

    {
        std::scoped_lock lock{mutex};
        requests.push({
            .frame = frame,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
        });
    }
    request_cv.notify_one();
}

namespace {
std::atomic<s64> movie_frame_ns{0};

bool MovieActive(std::chrono::steady_clock::time_point now) {
    const s64 last = movie_frame_ns.load(std::memory_order_relaxed);
    return last && now.time_since_epoch().count() - last < 300'000'000;
}
} // namespace

void NoteMovieFrame() {
    movie_frame_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                         std::memory_order_relaxed);
}

s64 LastFlipIntervalNs() {
    return last_flip_interval_ns.load(std::memory_order_relaxed);
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    const std::chrono::nanoseconds vblank_period(1000000000 /
                                                 EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    // bbport: frame limit (see EmulatorSettings::GetFrameLimit). A request waits in the queue
    // until its slot; slots advance by one period (no drift).
    // g2-arm64: the limit is a live setting (the in-game panel), read on every tick below.
    auto next_flip = std::chrono::steady_clock::now();
    std::printf("VideoOut: vblank %u Hz, frame limit %u FPS\n",
                EmulatorSettings.GetVblankFrequency(), EmulatorSettings.GetFrameLimit());

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            return request;
        }
        return {};
    };


    // bbport: prerecorded movies (Uncharted's cutscenes) show one video frame per vblank of
    // a 60 Hz display and played too fast at 120 Hz. While a movie is being decoded the guest
    // gets vblanks and flips at 60 Hz; gameplay keeps the configured rate.
    const bool fast_vblank = EmulatorSettings.GetVblankFrequency() > 60;
    constexpr std::chrono::nanoseconds movie_period{1000000000 / 60};
    auto next_movie_vblank = std::chrono::steady_clock::now();

    while (!token.stop_requested()) {
        timer.Start();
        const auto tick_deadline = std::chrono::steady_clock::now() + vblank_period;
        const u32 frame_limit = EmulatorSettings.GetFrameLimit();
        const auto frame_period = frame_limit ? std::chrono::nanoseconds(1000000000 / frame_limit)
                                              : std::chrono::nanoseconds(0);
        // g2-arm64 (from uncharted_Linux d976ca3): the next slot is a period after this one, but
        // no sooner than a period minus 1/16 after the flip made. Slots that only "never lag
        // behind by more than a period" flipped the frame after a late one early (at 30 FPS a
        // 45 ms frame could be followed by a 22 ms one); counting from the flip alone would add
        // the wake-up delay to every frame.
        // g2-arm64: and no later than a period after the flip made. Movies flip at 60 Hz past a
        // lower limit (movie mode above), and each of their flips moved the slot a period on: at
        // 30 FPS a second per second of movie, so after a movie the game could not flip for as
        // long as the movie had played (U1's black screens after its cutscenes, U3 stuck at the
        // end of the 150 s cutscene after its prologue).
        const auto next_slot = [&](std::chrono::steady_clock::time_point slot) {
            const auto now = std::chrono::steady_clock::now();
            return BbFramePacing::Next(slot,now,frame_period);
        };
        // bbport: with a frame limit (uncapped presets) a queued flip is presented as soon as it
        // arrives and its slot allows, between vblanks, instead of on the next vblank tick.
        const bool immediate_flips = frame_limit != 0;

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        const auto now = std::chrono::steady_clock::now();
        const bool movie = fast_vblank && MovieActive(now);
        if (movie) {
            if (now + vblank_period / 2 < next_movie_vblank) {
                timer.End();
                continue;
            }
            next_movie_vblank = std::max(next_movie_vblank + movie_period, now - movie_period);
        }
        const bool flip_slot = movie || !frame_limit || now >= next_flip;
        if (flip_slot && vblank_status.count % (main_port.flip_rate + 1) == 0) {
            const auto request = receive_request();
            if (request && frame_limit) {
                next_flip = next_slot(next_flip);
            }
            if (!request) {
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else {
                Flip(request);
                FRAME_END;
            }
        }

        {
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{main_port.vo_mutex};

            // Trigger flip events for the port
            for (auto event : main_port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }

            // Update vblank status
            vblank_status.count++;
            vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
            vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
            main_port.vblank_cv.notify_all();
        }

        if (!immediate_flips || main_port.flip_rate != 0 || movie) {
            timer.End();
            continue;
        }
        while (!token.stop_requested()) {
            {
                std::unique_lock lk{mutex};
                if (!request_cv.wait_until(lk, tick_deadline,
                                           [&] { return !requests.empty(); })) {
                    break; // next vblank
                }
            }
            if (std::chrono::steady_clock::now() < next_flip) {
                if (next_flip >= tick_deadline) {
                    break;
                }
                std::this_thread::sleep_until(next_flip);
            }
            const auto request = receive_request();
            if (request) {
                next_flip = next_slot(next_flip);
                Flip(request);
                FRAME_END;
            }
        }
        std::this_thread::sleep_until(tick_deadline);
    }
}

} // namespace Libraries::VideoOut
