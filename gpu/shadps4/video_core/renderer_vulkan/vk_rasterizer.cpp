// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "elden_pair.h"
#include "er239.h"
#include "er223_read.h"
#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <map>
#include "core/libraries/videoout/driver.h"
#include <xxhash.h>
#include "video_core/renderer_vulkan/ui_composition.h"
#include "bbport_owner_wait.h"
#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "common/scope_exit.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/elden_copy.h"
#include "video_core/renderer_vulkan/elden_effects.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/renderer_vulkan/elden_image_cache.h"
#include "video_core/renderer_vulkan/image_desc_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/texture_binding_memo.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include <cstdlib>
#include "video_core/renderer_vulkan/elden210.h"
#include "video_core/renderer_vulkan/elden_tail_feed.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "bbport_settings.h"
#include "video_core/renderer_vulkan/elden_shadow_probe.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/elden_vertex_streams.h"
#include <vulkan/vulkan_format_traits.hpp>
#include <vector>
#include <algorithm>
#include <dlfcn.h>
#include <mutex>
#include <unordered_map>
#include "bbport_tsc.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_threads.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/image_barrier_state.h"
#include "video_core/texture_cache/image_lookup.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

// bbport diagnosis: BB_CONST_CHECK=<shader hash>: the constants of that shader's draws as they
// were packed for recording (user data, the flattened resource table read through it, constant
// ring copies), compared again before the next fence the guest can see: changes are printed.
namespace {
struct ConstSnapshot {
    std::vector<u32> user_data, flat;
    Shader::SrtWalker walker;
    std::vector<std::pair<VAddr, std::vector<u8>>> rings;
};
std::mutex const_mutex;
std::vector<ConstSnapshot> const_pending;
u64 const_checked = 0, const_changed = 0, const_printed = 0;
u32 ConstCheckHash() {
    static const u32 hash = [] {
        const char* env = std::getenv("BB_CONST_CHECK");
        return env ? static_cast<u32>(std::strtoull(env, nullptr, 16)) : 0u;
    }();
    return hash;
}
} // namespace

extern bool (*g_draw_pipe_busy)();
extern bool g_gpu_checkpoints;
extern bool g_gpu_checkpoints_nv;
extern bool g_gpu_sync;
extern bool g_gpu_marker;
extern VkQueue g_crash_queue;
extern void (*g_gpu_checkpoint_report)();
extern u64 (*g_checkpoint_seq)();
} // namespace Vulkan
namespace VideoCore {
void EnableFaultHistory();
void PrintFaultHistory(VAddr address, u64 size);
} // namespace VideoCore
namespace Vulkan {
static bool TrackEldenInputs();

// bbport diagnosis: BB_GPU_CHECKPOINTS=1 — a checkpoint (VK_NV_device_diagnostic_checkpoints)
// before every draw and dispatch; a GPU crash prints the last one each pipeline stage reached,
// with the commands after it (the one the GPU was running when it hung or faulted).
namespace {
struct CheckpointRecord {
    u64 seq;
    const char* kind;
    u64 hashes[2];
    u32 counts[3];
    VAddr args;
    struct Range {
        VAddr address;
        u32 size;
        bool written;
    } buffers[8];
    u32 num_buffers;
};
// The buffers of the command being recorded (Rasterizer::bound_buffers as guest ranges).
thread_local CheckpointRecord::Range checkpoint_buffers[8];
thread_local u32 num_checkpoint_buffers = 0;
constexpr u64 CheckpointRingSize = 1u << 16;
std::unique_ptr<CheckpointRecord[]> checkpoint_ring;
std::atomic<u64> checkpoint_seq{0};
vk::Buffer trail_handle;

const void* NoteCheckpoint(const char* kind, u64 hash0, u64 hash1, u32 a, u32 b, u32 c,
                           VAddr args, u64 depth = 0, u64 depth_size = 0,
                           u64 index = 0, u64 index_bytes = 0, u32 depth_extent = 0,
                           u32 depth_ops = 0, const ComputeTrace::Sample* sample = nullptr,
                           const Trail::DepthCase* depth_case = nullptr) {
    if (auto* s = Trail::owner.load(std::memory_order_acquire)) {
        Trail::Note({kind, hash0, hash1, args, s->CurrentTick(), a, b, c, depth, depth_size, index, index_bytes, depth_extent, depth_ops}, sample, depth_case);
    }
    if (!g_gpu_checkpoints) {
        return nullptr;
    }
    const u64 seq = checkpoint_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    auto& record = checkpoint_ring[seq % CheckpointRingSize];
    record = {seq, kind, {hash0, hash1}, {a, b, c}, args};
    record.num_buffers = num_checkpoint_buffers;
    std::copy_n(checkpoint_buffers, num_checkpoint_buffers, record.buffers);
    if (!g_gpu_checkpoints_nv) {
        return nullptr; // sync mode: no setCheckpointNV marker
    }
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(seq));
}

// g2-arm64: BB_GPU_CHECKPOINTS=sync — the command just recorded is submitted and waited for, so
// a device loss happens in the wait for it and the report names it (and the work before it
// since the previous draw or dispatch: copies, clears, uploads).
// BB_GPU_CHECKPOINTS=marker — instead, the GPU writes the number of each draw or dispatch it
// has completed (with everything before it) to host memory; the render pass ends around it.
std::atomic<u64> synced_seq{0};
std::unique_ptr<VideoCore::Buffer> marker_buffer;
} // namespace

// g2-arm64: the marker buffer for other GPU work (null unless BB_GPU_CHECKPOINTS=marker):
// word 0 holds the last draw or dispatch completed, word 1 the last tiling dispatch.
vk::Buffer GpuMarkerBuffer() {
    return marker_buffer ? marker_buffer->Handle() : vk::Buffer{};
}
u64 LatestCheckpoint() {
    return checkpoint_seq.load(std::memory_order_relaxed);
}

// Never split a render pass, wait on the CPU, or invalidate descriptor state
// to write a diagnostic point. Only the draw scheduler owns this sequence.
void Trail::Boundary(Scheduler& s, bool force) {
    if (!Active(s) || s.IsRendering() || !mapped) return;
    Id seq;
    {
        std::lock_guard lock{gate};
        seq = journal.Seal(force, stride);
    }
    if (!seq) return;
    s.RecordGuest([buffer = trail_handle, seq](vk::CommandBuffer cmd) {
        const vk::DeviceSize offset = (seq % Slots) * sizeof(Id);
        if (amd) {
            VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdWriteBufferMarkerAMD(
                cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, buffer, offset, seq);
        } else {
            // Execution dependency only. The transfer writes its own slot.
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, {});
            cmd.fillBuffer(buffer, offset, sizeof(Id), seq);
        }
    });
}

namespace {
void SyncCheckpoint(Scheduler& scheduler) {
    if (Trail::Active(scheduler) && !scheduler.IsRendering()) Trail::Boundary(scheduler);
    if (g_gpu_marker) {
        const u32 seq = static_cast<u32>(checkpoint_seq.load(std::memory_order_relaxed));
        const vk::Buffer buffer = marker_buffer->Handle();
        scheduler.EndRendering();
        scheduler.Record([buffer, seq](vk::CommandBuffer cmdbuf) {
            const vk::MemoryBarrier2 barrier = {
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                       .pMemoryBarriers = &barrier});
            cmdbuf.fillBuffer(buffer, 0, sizeof(u32), seq);
        });
    }
    // BB_GPU_SYNC_FROM=N (with BB_GPU_CHECKPOINTS=marker): waits only from checkpoint N on.
    static const u64 sync_from = [] {
        const char* env = std::getenv("BB_GPU_SYNC_FROM");
        return env ? std::strtoull(env, nullptr, 10) : 0;
    }();
    const u64 seq = checkpoint_seq.load(std::memory_order_relaxed);
    if (!g_gpu_sync && !(sync_from && seq >= sync_from)) {
        return;
    }
    scheduler.Finish();
    if (sync_from) {
        std::printf("GPU sync: #%llu done\n", static_cast<unsigned long long>(seq));
    }
    synced_seq.store(seq, std::memory_order_relaxed);
    if (seq % 500 == 0) {
        std::printf("GPU sync: #%llu done\n", static_cast<unsigned long long>(seq));
    }
}

void PrintCheckpoint(u64 seq) {
    const auto& r = checkpoint_ring[seq % CheckpointRingSize];
    if (r.seq != seq) {
        std::printf("GPU crash:   #%llu (overwritten)\n", static_cast<unsigned long long>(seq));
        return;
    }
    std::printf("GPU crash:   #%llu %s %016llx %016llx counts %u %u %u",
                static_cast<unsigned long long>(seq), r.kind,
                static_cast<unsigned long long>(r.hashes[0]),
                static_cast<unsigned long long>(r.hashes[1]), r.counts[0], r.counts[1],
                r.counts[2]);
    if (r.args) {
        const auto* words = reinterpret_cast<const u32*>(r.args);
        std::printf(" args 0x%llx = %08x %08x %08x %08x %08x (guest copy)",
                    static_cast<unsigned long long>(r.args), words[0], words[1], words[2],
                    words[3], words[4]);
    }
    std::printf("\n");
    for (u32 i = 0; i < r.num_buffers; ++i) {
        const auto& b = r.buffers[i];
        std::printf("GPU crash:     buffer 0x%llx size 0x%x%s\n",
                    static_cast<unsigned long long>(b.address), b.size,
                    b.written ? " (written)" : "");
        VideoCore::PrintFaultHistory(b.address, b.size);
    }
    if (r.args) {
        VideoCore::PrintFaultHistory(r.args, 64);
    }
}

void ReportCheckpoints() {
    if (g_gpu_marker) {
        marker_buffer->Invalidate(0, 2 * sizeof(u32));
        u32 done, tiling;
        std::memcpy(&done, marker_buffer->mapped_data.data(), sizeof(done));
        std::memcpy(&tiling, marker_buffer->mapped_data.data() + 4, sizeof(tiling));
        const u64 latest = checkpoint_seq.load();
        std::printf("GPU crash: marker checkpoints: the GPU completed #%u, latest recorded #%llu; "
                    "tiling dispatches completed through %u\n",
                    done, static_cast<unsigned long long>(latest), tiling);
        for (u64 s = done > 2 ? done - 2 : 1; s <= latest && s <= u64{done} + 12; ++s) {
            PrintCheckpoint(s);
        }
        return;
    }
    if (g_gpu_sync) {
        const u64 synced = synced_seq.load(), latest = checkpoint_seq.load();
        std::printf("GPU crash: sync checkpoints: completed through #%llu, latest recorded #%llu\n",
                    static_cast<unsigned long long>(synced),
                    static_cast<unsigned long long>(latest));
        for (u64 s = synced > 2 ? synced - 2 : 1; s <= latest && s <= synced + 8; ++s) {
            PrintCheckpoint(s);
        }
        return;
    }
    if (!g_gpu_checkpoints_nv) {
        // ring: the submissions in the stall report name the latest checkpoint each holds.
        const u64 latest = checkpoint_seq.load();
        std::printf("GPU crash: ring checkpoints, latest recorded #%llu:\n",
                    static_cast<unsigned long long>(latest));
        for (u64 s = latest > 150 ? latest - 149 : 1; s <= latest; ++s) {
            PrintCheckpoint(s);
        }
        return;
    }
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV;
    if (!g_crash_queue || !get) {
        return;
    }
    u32 count = 0;
    get(g_crash_queue, &count, nullptr);
    std::vector<VkCheckpointDataNV> data(count, {VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
    get(g_crash_queue, &count, data.data());
    const u64 latest = checkpoint_seq.load();
    std::printf("GPU crash: %u checkpoints reached; the latest recorded is #%llu\n", count,
                static_cast<unsigned long long>(latest));
    for (u32 i = 0; i < count; ++i) {
        const u64 seq = reinterpret_cast<uintptr_t>(data[i].pCheckpointMarker);
        std::printf("GPU crash: stage 0x%x reached #%llu:\n", data[i].stage,
                    static_cast<unsigned long long>(seq));
        for (u64 s = seq; s && s <= seq + 3 && s <= latest; ++s) {
            PrintCheckpoint(s);
        }
    }
}
} // namespace

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    // Before the rasterizer is bound: Liverpool enqueues buffers only once it sees it.
    draw_prep = std::make_unique<DrawPreparation>(pipeline_cache);
    scene_targets = std::make_unique<SceneTargets>(instance, scheduler, runtime, texture_cache);
    // Object motion first: it fixes the buffer addresses the motion shader variants embed.
    object_motion = std::make_unique<ObjectMotion>(instance, scheduler);
    camera_motion = std::make_unique<CameraMotion>(instance, scheduler, texture_cache, runtime);
    camera_motion->SetObjectMotion(object_motion.get());
    upscaler = std::make_unique<TemporalUpscaler>(instance, scheduler, texture_cache, runtime,
                                                  *camera_motion, *scene_targets);
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    GpuProfiler::Init(instance, scheduler);
    if (BbSettings::Get().elden_ring)
        std::puts("Elden shadows: full D16 atlas, all casters");
    const char* trail = std::getenv("BB_ELDEN_GPU_TRAIL");
    if (BbSettings::Get().elden_ring && !std::getenv("BB_GPU_CHECKPOINTS") &&
        (trail && (*trail == '1' || *trail == '2'))) {
        trail_buffer = std::make_unique<VideoCore::Buffer>(
            instance, 0, Trail::Bytes, VideoCore::MemoryType::HostCached, "Elden progress");
        Trail::amd = Trail::amd && VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdWriteBufferMarkerAMD;
        Trail::stride = Trail::amd ? 1 : 8;
        if (trail && *trail == '2') Trail::stride = 1;
        if (trail_buffer->is_coherent && trail_buffer->mapped_data.size() >= Trail::Bytes) {
            trail_handle = trail_buffer->Handle();
            std::memset(trail_buffer->mapped_data.data(), 0, Trail::Bytes);
            Trail::mapped = trail_buffer->mapped_data.data();
        }
        std::printf("ER84 trace=%s stride=%u natural boundaries only\n",
                    !Trail::mapped ? "CPU" : Trail::amd ? "AMD" : "transfer", Trail::stride);
        Trail::owner.store(&scheduler, std::memory_order_release);
    } else if (BbSettings::Get().elden_ring) {
        std::printf("ER84 trail off, loss events enabled, acquire retirement enabled\n");
    }
    if (g_gpu_checkpoints) {
        checkpoint_ring = std::make_unique<CheckpointRecord[]>(CheckpointRingSize);
        g_gpu_checkpoint_report = &ReportCheckpoints;
        g_checkpoint_seq = [] { return checkpoint_seq.load(std::memory_order_relaxed); };
        if (g_gpu_marker) {
            marker_buffer = std::make_unique<VideoCore::Buffer>(
                instance, 0, 256, VideoCore::MemoryType::HostCached, "GPU checkpoint marker");
            std::memset(marker_buffer->mapped_data.data(), 0, 2 * sizeof(u32));
            marker_buffer->Flush(0, 2 * sizeof(u32));
        }
        VideoCore::EnableFaultHistory();
    }
    if (DrawPipeWanted()) {
        constant_ring = std::make_unique<ConstantRing>(instance, scheduler);
        draw_pipe = std::make_unique<DrawPipe>(&RunDrawPacket, this);
        if (!BbSettings::Get().elden_ring) InitSkinBatch();
    }
    // bbport: this thread joins the texture binding helper before it changes image state.
    runtime.SetImageAccessHook(&JoinBindHelper, this);
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        if (skin_batch) FlushSkinBatchForSubmit(); // g2-arm64
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
    scheduler.SetQueueWorkCheck([this] { return buffer_cache.HasPendingArenaBinds(); });
    static Rasterizer* busy_check;
    busy_check = this;
    g_draw_pipe_busy = [] { return busy_check->OnStageA() && !busy_check->DrawPipeIdle(); };
    // g2-arm64: the thread owning the caches (bbport_owner_wait.h): stage B inside a packet, or
    // stage A with the draw pipe empty.
    BbOwnerWait::owns_caches = [] {
        return DrawPipe::OnStageB() || (busy_check->OnStageA() && busy_check->DrawPipeIdle());
    };
}

Rasterizer::~Rasterizer() {
    if (Trail::Active(scheduler)) {
        Trail::owner.store(nullptr, std::memory_order_release);
        Trail::mapped = nullptr;
    }
}

inline const AmdGpu::Regs& Rasterizer::Regs() const {
    return DrawPipe::OnStageB() && stage_regs ? *stage_regs : liverpool->regs;
}

inline AmdGpu::CbDbExtent Rasterizer::CbExtent(u32 index) const {
    return DrawPipe::OnStageB() && stage_regs ? pipe_cb_extent[index]
                                              : liverpool->last_cb_extent[index];
}

inline const AmdGpu::ComputeProgram& Rasterizer::CsRegs() const {
    return DrawPipe::OnStageB() && stage_cs ? *stage_cs : liverpool->GetCsRegs();
}

inline AmdGpu::CbDbExtent Rasterizer::DbExtent() const {
    return DrawPipe::OnStageB() && stage_regs ? pipe_db_extent : liverpool->last_db_extent;
}

namespace {
/// magic_enum::enum_contains, from a table: it scans every enumerator (per texture per draw).
bool IsKnownFormat(AmdGpu::DataFormat data_fmt, AmdGpu::NumberFormat num_fmt) {
    static const auto tables = [] {
        std::pair<std::array<bool, 256>, std::array<bool, 256>> t{};
        for (const auto value : magic_enum::enum_values<AmdGpu::DataFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.first[static_cast<u32>(value)] = true;
            }
        }
        for (const auto value : magic_enum::enum_values<AmdGpu::NumberFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.second[static_cast<u32>(value)] = true;
            }
        }
        return t;
    }();
    const u32 d = static_cast<u32>(data_fmt), n = static_cast<u32>(num_fmt);
    return d < 256 && n < 256 && tables.first[d] && tables.second[n];
}
} // namespace

bool Rasterizer::FilterDraw() {
    const auto& regs = Regs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(std::unique_lock<std::mutex>& batch, VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    static const bool target_reuse = [] {
        const char* env = std::getenv("BB_ELDEN_TARGET_REUSE");
        return !env || *env != '0';
    }();
    if (BbSettings::Get().elden_ring) {
        if (!target_reuse || BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
            BbToggle::Disabled(BbToggle::FindImageCache)) {
            if (batch.owns_lock()) batch.unlock();
            make_desc();
            return texture_cache.FindImage(desc);
        }
        static const bool grouped=Er210::Enabled("BB_ELDEN_TARGET_GROUP");
        // Match every constructor input, including extents, depth control and HTILE.
        // Restore the unmodified descriptor: overlap resolution may change view ranges.
        size_t pos = 0;
        const auto matches = [&](const auto& part) {
            const auto at = pos;
            pos += sizeof(part);
            return std::memcmp(last.key.data() + at, &part, sizeof(part)) == 0;
        };
        if (last.key_size == (sizeof(Parts) + ...) && (matches(parts) && ...)) {
            desc = last.original;
            if (last.proof.exact_candidate) {
                if (const auto id = texture_cache.ReuseTarget(last.proof, desc, grouped ? &batch : nullptr)) return id;
            }
        } else {
            if (batch.owns_lock()) batch.unlock();
            make_desc();
            last.original = desc;
            last.key_size = 0;
            const auto save = [&](const auto& part) {
                std::memcpy(last.key.data() + last.key_size, &part, sizeof(part));
                last.key_size += sizeof(part);
            };
            (save(parts), ...);
        }
        if (batch.owns_lock()) batch.unlock();
        return texture_cache.FindImage(desc, false, &last.proof);
    }
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && last.generation == generation && last.key_size == key_size &&
        std::memcmp(last.key.data(), key.data(), key_size) == 0) {
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    const auto remember = [&](VideoCore::ImageId image_id) {
        last.key = key;
        last.key_size = key_size;
        last.generation = generation;
        last.image_id = image_id;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    auto& memo = target_memo[hash % target_memo.size()];
    if (memo.generation == generation && memo.key_size == key_size &&
        std::memcmp(memo.key.data(), key.data(), key_size) == 0 && memo_enabled) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id);
        return memo.image_id;
    }
    make_desc();
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.desc = desc;
        remember(image_id);
    } else {
        last.generation = ~0ULL;
    }
    return image_id;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    std::unique_lock<std::mutex> batch;
    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = CbExtent(cb);
        const u32 tag = 1;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            batch, desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
            col_buf, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = DbExtent();
        auto& [image_id, desc] = db_desc;
        const u32 tag = 2;
        image_id = bound_images.emplace_back(FindTargetMemoized(
            batch, desc, last_targets[AmdGpu::NUM_COLOR_BUFFERS],
            [&] {
                std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            },
            tag, regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address, hint));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.first = {};
    }
    if (batch.owns_lock()) batch.unlock();
    // bbport: the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera).
    gbuffer_draw = camera_motion->Enabled() && std::popcount(key.mrt_mask) >= 5 && db_desc.first;
    if (gbuffer_draw) {
        camera_motion->OnGBufferPass(db_desc.first);
    } else if (camera_motion->VelocityMode() && db_desc.first && !camera_motion->Depth()) {
        // Uncharted: no G-buffer of 5 targets. The frame's first pass at the display size that
        // is depth-only (U1's prepass) or draws RGBA16F color (U2's first scene pass) holds the
        // scene depth.
        const auto& depth = texture_cache.GetImage(db_desc.first);
        // g2-arm64: the display size is the game's own (its resolution patch: 1280x720 on the
        // G2), not 1920x1080 - below 1080p the search never found the scene and the upscaler
        // stayed off (the FPS counter's "FSR 3.1" was only the setting).
        bool scene_pass = !cb_descs[0].first;
        if (cb_descs[0].first) {
            const auto& color = texture_cache.GetImage(cb_descs[0].first);
            scene_pass = color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
                         color.info.size.width == depth.info.size.width && color.info.size.height == depth.info.size.height;
        }
        if (scene_pass && upscaler->MatchesSceneTarget(depth.info.size.width,depth.info.size.height) &&
            (depth.info.pixel_format == vk::Format::eD32SfloatS8Uint || depth.info.pixel_format == vk::Format::eD32Sfloat)) {
            camera_motion->OnGBufferPass(db_desc.first);
        }
    }
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    // bbport: scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen passes): transparents and
            // effects start. Blended layers writing depth (decals, wet/blood ground) are
            // surfaces and stay in the history.
            if (regs.blend_control[0].enable && !regs.color_buffers[0].info.blend_bypass &&
                !regs.depth_control.depth_write_enable &&
                (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
                upscaler->OnBlendedSceneDraw();
            } else if (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) {
                // A full-screen pass over the scene (the fog composite): the transparents are in.
                upscaler->OnSceneComposite();
            }
        }
    }
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// bbport: two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch };
struct TaskPacket {
    PacketKind kind;
    u32 size;
    Rasterizer::OrderedTask task;
    bool passes_skin_batch; // g2-arm64
};
struct DrawPacket {
    PacketKind kind;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent;
    AmdGpu::CbDbExtent db_extent;
    u64 ring_end; ///< constant ring position after this packet's copies
};
struct PacketStage {
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 prepared_flat; // one-based stage number, zero means inline
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = std::getenv("BB_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    if (g_gpu_sync) {
        return false; // SyncCheckpoint waits on the thread that records the draw
    }
    const char* env = std::getenv("BB_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Reserve enough threads for stage B to spin while draws flow.
    return BbThreads::Available() >= 8;
}

u64 Rasterizer::PendingSubmissions() {
    Semaphore* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    const u64 next = semaphore->CurrentTick(); // the tick the next submission will signal
    const u64 done = semaphore->KnownGpuTick();
    return next > done + 1 ? next - 1 - done : 0;
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !BbToggle::Disabled(BbToggle::DrawPipeline);
}

bool Rasterizer::OnStageA() const {
#ifdef _WIN32
    // bbport (Windows): libc++ compares std::thread::id through winpthreads' pthread_equal,
    // which asks the kernel (GetThreadId) for both threads: two system calls per check, many
    // per draw. The numeric thread id comes from the TEB.
    return static_cast<u32>(gettid()) == liverpool->GetGpuCommandProcessorThreadId();
#else
    return std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
#endif
}

namespace {
/// Stage A: cycles waited per drain site (BB_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats) {
        draw_pipe->Drain(reason);
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
    }
}

bool Rasterizer::IsGpuSideThread() const {
    return OnStageA() || DrawPipe::OnStageB();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size) {
    if (draw_pipe) {
        NotePendingGpuWrite(address, size, draw_pipe->packets);
    }
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size, u64 packet_serial) {
    if (!size) {
        return;
    }
    pending_miss.Invalidate();
    // Draws write the same buffers over and over: an entry for the range only moves on.
    const VAddr end = address + size;
    for (auto& write : pending_writes) {
        if (address <= write.end && write.begin <= end) {
            write.begin = std::min(write.begin, address);
            write.end = std::max(write.end, end);
            write.packet_serial = packet_serial;
            pending_min = std::min(pending_min, address);
            pending_max = std::max(pending_max, end);
            return;
        }
    }
    pending_writes.push_back({address, end, packet_serial});
    pending_min = std::min(pending_min, address);
    pending_max = std::max(pending_max, end);
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (pending_writes.empty() || address >= pending_max || address + size <= pending_min) {
        return false;
    }
    // Now and then drop entries whose writes the recording thread has done: the bounds shrink.
    if ((++pending_checks & 63) == 0) {
        std::erase_if(pending_writes, [&](const PendingWrite& write) {
            return draw_pipe->PacketCompleted(write.packet_serial);
        });
        pending_min = ~VAddr{0};
        pending_max = 0;
        for (const auto& write : pending_writes) {
            pending_min = std::min(pending_min, write.begin);
            pending_max = std::max(pending_max, write.end);
        }
    }
    static const bool memo = Er210::Enabled("BB_ELDEN_PENDING223") && BbSettings::Get().elden_ring;
    const bool eligible = memo && pending_writes.size() >= 8 && EldenCandidate::Enabled();
    auto& slot = pending_miss.Slot(address, size);
    if (eligible) {
        ++pending_probes;
        if (pending_miss.Hit(slot, address, size)) {
            ++pending_hits;
            return false;
        }
    }
    const VAddr end = address + size;
    for (const auto& write : pending_writes) {
        if (address < write.end && write.begin < end &&
            !draw_pipe->PacketCompleted(write.packet_serial)) {
            return true;
        }
    }
    if (eligible) slot = {address, size, pending_miss.serial};
    return false;
}

bool Rasterizer::CanSnapshotScatterControl(VAddr address, u64 size) {
    return !PendingWriteOverlaps(address, size) &&
           !buffer_cache.IsRegionGpuModified(address, size);
}

// g2-arm64: bytes stage A copies per packet (BB_FRAME_STATS; stage A only).
namespace {
struct StageACopies {
    u64 packets, regs, user_data, ring_flat, ring_stream, reused, reused_bytes;
    u64 flat_stages, shared_stages, shared_bytes, tasks, task_bytes;
} g_stage_a_copies{};

// BB_STREAM_DEDUPE reuses matching stream bytes within the current ring epoch.
struct StreamDedupe {
    struct Entry {
        VAddr address;
        u64 hash;
        u64 position; ///< ring position of the copy
        u64 offset;   ///< ring offset of the copy
        u64 size;
    };
    std::array<Entry, 8192> table{};
    bool epochs = false; ///< the ring keeps epochs

    Entry& Slot(VAddr address, u64 size) {
        const u64 key = (address ^ (size << 40)) * 0x9E3779B97F4A7C15ull;
        return table[key >> (64 - 13)];
    }
};
StreamDedupe g_stream_dedupe;

// Enabled by default. BB_STREAM_DEDUPE_CHECK=1 verifies matches against guest memory.
bool StreamDedupeEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_STREAM_DEDUPE");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

// BB_STREAM_STATS=1: stream-path copies that repeat an address already copied in the same frame
// (BbStats::gpu_frames), with the same bytes or not, and those equal to the address's previous
// copy whatever its frame (stage A only).
void NoteStreamCopy(VAddr address, const u8* copy, u64 size) {
    struct Last {
        u64 frame, hash, size;
    };
    static std::unordered_map<VAddr, Last> last;
    static u64 copies, bytes, frame_address, frame_address_bytes, frame_data, frame_data_bytes,
        any_data, any_data_bytes, first_frame;
    static std::array<u64, 5> sizes{};
    static auto window = std::chrono::steady_clock::now();
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    const u64 hash = XXH3_64bits(copy, size);
    ++copies;
    bytes += size;
    ++sizes[size <= 256 ? 0 : size <= 1024 ? 1 : size <= 4096 ? 2 : size <= 8192 ? 3 : 4];
    const auto [it, inserted] = last.try_emplace(address, Last{frame, hash, size});
    if (!inserted) {
        const bool same_data = it->second.hash == hash && it->second.size == size;
        if (it->second.frame == frame && it->second.size == size) {
            ++frame_address;
            frame_address_bytes += size;
            if (same_data) {
                ++frame_data;
                frame_data_bytes += size;
            }
        }
        if (same_data) {
            ++any_data;
            any_data_bytes += size;
        }
        it->second = {frame, hash, size};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5)) {
        return;
    }
    const double frames = std::max(1.0, double(frame - first_frame));
    const auto per = [frames](u64 value) { return double(value) / frames; };
    const auto mb = [frames](u64 value) { return double(value) / frames / 1048576.0; };
    std::printf("Stream copies per frame: %.0f (%.2f MB); same address earlier in the frame %.0f "
                "(%.2f MB), with the same bytes %.0f (%.2f MB); same bytes as the address's last "
                "copy %.0f (%.2f MB); sizes <=256 %.0f, <=1K %.0f, <=4K %.0f, <=8K %.0f, <=16K "
                "%.0f; %zu addresses\n",
                per(copies), mb(bytes), per(frame_address), mb(frame_address_bytes),
                per(frame_data), mb(frame_data_bytes), per(any_data), mb(any_data_bytes),
                per(sizes[0]), per(sizes[1]), per(sizes[2]), per(sizes[3]), per(sizes[4]),
                last.size());
    copies = bytes = frame_address = frame_address_bytes = frame_data = frame_data_bytes =
        any_data = any_data_bytes = 0;
    sizes = {};
    first_frame = frame;
    window = now;
    if (last.size() > (1u << 16)) {
        last.clear();
    }
}
} // namespace

// g2-arm64: the collection's blur (vs 4f38cbc0: 13 taps at +-1 and +-2 steps, the step (du, dv)
// in its buffer 1) steps by texels of its target. The bloom's targets and those of the menus'
// depth of field are fractions of the render size, which the resolution patch makes smaller:
// below 1080p the same texel steps blur 1.5x (720p) to 3x (360p) the screen distance of the
// PS4's 1080p (issue #7). Their step is scaled by height / 1080; the square chains (256x256
// down to 16x16) do not follow the render size and keep theirs.
// BB_BLUR_SCALE=0: as before.
float Rasterizer::PostBlurScale(const Shader::Info& stage) const {
    if (u32(stage.pgm_hash) != 0x4f38cbc0u) {
        return 0.0f;
    }
    static const bool off = [] {
        const char* env = std::getenv("BB_BLUR_SCALE");
        return env && env[0] == '0';
    }();
    const s64 display_w = BbSettings::Get().game_display_width.load();
    const s64 display_h = BbSettings::Get().game_display_height.load();
    const auto target = CbExtent(0);
    if (off || display_h <= 0 || display_h >= 1080 || !target.Valid()) {
        return 0.0f;
    }
    // The render size's proportions, within a row of rounding (40x22 of 960x540).
    if (std::abs(s64(target.width) * display_h - s64(target.height) * display_w) > display_w) {
        return 0.0f;
    }
    static bool said = false;
    if (!said) {
        said = true;
        std::printf("Post blur: steps of vs 4f38cbc0 scaled by %.3f (render %lldx%lld)\n",
                    double(display_h) / 1080.0, static_cast<long long>(display_w),
                    static_cast<long long>(display_h));
    }
    return float(display_h) / 1080.0f;
}

// g2-arm64: the gameplay depth of field (aiming, cutscenes) is a separable blur of a target half
// the render size: cs 8b10b4cb (rows) and cs 1c3672c5 (columns) take the taps 0..6 texels away,
// weighted max(0, c_k - (1 - CoC)) by the profile c_0..c_6 in dwords 32..38 of their buffer 0
// (1.0 ... 0.105 in U2). The 6 texels are fixed in the shaders, so below 1080p the blur reaches
// twice (540p) the PS4's screen distance (issue #7); the profile is compressed instead:
// c'_k = c(k * 1080 / height), linear between taps, 0 from tap 7 on. BB_BLUR_SCALE=0: as before.
float Rasterizer::DofBlurScale(const Shader::Info& stage) const {
    const u32 hash = u32(stage.pgm_hash);
    if (hash != 0x8b10b4cbu && hash != 0x1c3672c5u) {
        return 0.0f;
    }
    static const bool off = [] {
        const char* env = std::getenv("BB_BLUR_SCALE");
        return env && env[0] == '0';
    }();
    const int display_h = BbSettings::Get().game_display_height.load();
    if (off || display_h <= 0 || display_h >= 1080) {
        return 0.0f;
    }
    static bool said = false;
    if (!said) {
        said = true;
        std::printf("Depth of field: blur profile compressed by %.3f (render height %d)\n",
                    double(display_h) / 1080.0, display_h);
    }
    return float(display_h) / 1080.0f;
}

static bool EldenGbufferOptimizationEnabled() {
    static const bool enabled = [] {
        const auto* env = std::getenv("BB_ELDEN_GBUFFER");
        return !env || env[0] != '0';
    }();
    return enabled;
}

static bool IsEldenGbufferDraw(const GraphicsPipeline* pipeline) {
    if (!BbSettings::Get().elden_ring || !EldenGbufferOptimizationEnabled()) {
        return false;
    }
    if (pipeline->IsEldenGbuffer()) {
        return true;
    }
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    return ps && EldenEffects::IsGbufferDraw(
                     pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash, ps->pgm_hash);
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out) {
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    const float blur_scale = PostBlurScale(stage);
    const float dof_scale = DofBlurScale(stage);
    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size,
                          bool dedupe = true) {
        StreamDedupe::Entry* entry = nullptr;
        u64 hash = 0;
        if (!source && dedupe && StreamDedupeEnabled() && memory->IsHostMapped(address, size)) {
            entry = &g_stream_dedupe.Slot(address, size);
            // Constants are read-only until epoch retirement. Compare the live
            // snapshot directly, including the tail. A cold slot needs no hash.
            static const bool compare = [] {
                const char* env = std::getenv("BB_ELDEN_RING_COMPARE");
                return !env || *env != '0';
            }();
            const bool exact = compare && BbSettings::Get().elden_ring && constant_ring->CanCompare();
            const auto* src = reinterpret_cast<const void*>(address);
            if (!exact) hash = XXH3_64bits(src, size);
            if (entry->address == address && entry->size == size &&
                entry->position >= constant_ring->EpochStart() &&
                (exact ? std::memcmp(constant_ring->Data(entry->offset), src, size) == 0
                       : entry->hash == hash)) {
                if (BbStats::Enabled()) {
                    ++g_stage_a_copies.reused;
                    g_stage_a_copies.reused_bytes += size;
                }
                // BB_STREAM_DEDUPE_CHECK=1: the copy bound again still holds those bytes.
                static const bool check = std::getenv("BB_STREAM_DEDUPE_CHECK") != nullptr;
                if (check) {
                    static u64 checked = 0, differ = 0;
                    ++checked;
                    if (std::memcmp(constant_ring->Data(entry->offset),
                                    reinterpret_cast<const void*>(address), size) != 0 &&
                        differ++ < 16) {
                        std::printf("Stream dedupe check: copy of %#llx (%llu bytes) at ring "
                                    "offset %#llx differs from guest memory\n",
                                    static_cast<unsigned long long>(address),
                                    static_cast<unsigned long long>(size),
                                    static_cast<unsigned long long>(entry->offset));
                    }
                    if ((checked & 0xfffff) == 0) {
                        std::printf("Stream dedupe check: %llu reuses checked, %llu differ\n",
                                    static_cast<unsigned long long>(checked),
                                    static_cast<unsigned long long>(differ));
                    }
                }
                out.push_back({index, static_cast<u32>(size), entry->offset, address});
                return;
            }
        }
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return;
        }
        u8* dst = constant_ring->Data(*offset);
        if (source) {
            std::memcpy(dst, source, size);
            if (BbStats::Enabled()) g_stage_a_copies.ring_flat += size;
        } else {
            if (entry) {
                std::memcpy(dst, reinterpret_cast<const void*>(address), size); // mapped
                *entry = {address, hash, constant_ring->LastAllocation(), *offset, size};
            } else {
                memory->CopySparseMemory(address, dst, size);
            }
            if (BbStats::Enabled()) g_stage_a_copies.ring_stream += size;
            static const bool stream_stats = std::getenv("BB_STREAM_STATS") != nullptr;
            if (stream_stats) {
                NoteStreamCopy(address, dst, size);
            }
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address});
    };
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !stage.flattened_ud_buf.empty()) {
                copy(index, stage.flattened_ud_buf.data(), 0,
                     stage.flattened_ud_buf.size() * sizeof(u32));
            }
            continue;
        }
        const auto vsharp = prepared_stage ? prepared_stage->buffer_sharps[index]
                                           : desc.GetSharp(stage);
        const VAddr address = vsharp.base_address;
        if (address == 0 || vsharp.GetSize() == 0) {
            continue;
        }
        const u64 size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (desc.is_written) {
            NotePendingGpuWrite(address, size, draw_pipe->packets + 1);
            continue;
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread).
        if (!size || size > VideoCore::BufferCache::STREAM_THRESHOLD) {
            continue;
        }
        if (PendingWriteOverlaps(address, size) || buffer_cache.IsRegionGpuModified(address, size)) {
            continue;
        }
        if (dof_scale != 0.0f && index == 0 && size >= 39 * sizeof(u32)) {
            // g2-arm64: the depth of field profile, in a copy of its own.
            copy(index, nullptr, address, size, false);
            if (!out.empty() && out.back().index == index) {
                auto* c = reinterpret_cast<float*>(constant_ring->Data(out.back().offset)) + 32;
                std::array<float, 8> profile{};
                std::copy_n(c, 7, profile.begin());
                for (u32 k = 1; k < 7; ++k) {
                    const float x = float(k) / dof_scale;
                    const u32 i = u32(x);
                    c[k] = i >= 7 ? 0.0f
                                  : profile[i] + (profile[i + 1] - profile[i]) * (x - float(i));
                }
                constant_ring->Flush(out.back().offset + 32 * sizeof(u32), 7 * sizeof(u32));
            }
            continue;
        }
        if (blur_scale != 0.0f && index == 1 && size >= 2 * sizeof(float)) {
            // g2-arm64: the blur's step, in a copy of its own (a shared one would be scaled
            // again by the next draw that binds it).
            copy(index, nullptr, address, size, false);
            if (!out.empty() && out.back().index == index) {
                auto* step = reinterpret_cast<float*>(constant_ring->Data(out.back().offset));
                step[0] *= blur_scale;
                step[1] *= blur_scale;
                constant_ring->Flush(out.back().offset, 2 * sizeof(float));
            }
            continue;
        }
        copy(index, nullptr, address, size);
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const AmdGpu::ComputeProgram* cs,
                          const IndirectDraw* indirect) {
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register copy starts as this one.
        pipe_regs = liverpool->regs;
        draw_state_memo.dirty = true;
        dirty.Clear();
        pipe_synced = true;
    }
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
    static const bool bit_scan = std::getenv("BB_REGS_BITSCAN") != nullptr; // A/B: as before
    if (bit_scan) {
        for (u32 block = 0; block < dirty.blocks.size(); ++block) {
            if (dirty.blocks.test(block)) {
                blocks[num_blocks++] = static_cast<u16>(block);
            }
        }
    } else {
        dirty.blocks.ForEach([&](u32 block) { blocks[num_blocks++] = static_cast<u16>(block); });
    }
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    // Constants: copied here into the ring, the recording thread only binds them.
    thread_local std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                            Shader::MaxStageTypes>
        rings;
    // TryPreparedPipeline already matched every word of these immutable
    // arrays. RetireSubmission keeps the same prepared draw alive through
    // consumption, even when the worker has gone on to another submission.
    static const bool borrow = Er210::Enabled("BB_ELDEN_FLAT216");
    const bool share = borrow && used_prepared && !cs && !indirect &&
                       BbSettings::Get().elden_ring && !FrameCapture::Active();
    std::array<u32, Shader::MaxStageTypes> flat_indices{};
    u32 inline_bytes = 0;
    u32 num_stages = 0;
    u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
               num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    if (constant_ring && StreamDedupeEnabled()) {
        if (!constant_ring->EpochsEnabled()) {
            if (g_stream_dedupe.epochs) g_stream_dedupe.table.fill({});
            constant_ring->EnableEpochs();
            g_stream_dedupe.epochs = true;
        }
        constant_ring->NextEpochIfFull();
    }
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            ring.clear();
            if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                CollectRingBindings(*stage, used_prepared, ring);
            }
            auto& flat_index = flat_indices[num_stages++];
            if (share && !stage->flattened_ud_buf.empty()) {
                for (u32 i = 0; i < used_prepared->num_stages; ++i) {
                    const auto& ps = used_prepared->stages[i];
                    if (&ps.program->info == stage && ps.pgm_base == stage->pgm_base &&
                        ps.flat && ps.flat_size == stage->flattened_ud_buf.size()) {
                        flat_index = i + 1;
                        break;
                    }
                }
            }
            const u32 bytes = u32(stage->user_data.size() +
                                  (flat_index ? 0 : stage->flattened_ud_buf.size())) * sizeof(u32);
            inline_bytes += bytes;
            if (BbStats::Enabled()) {
                g_stage_a_copies.flat_stages += !stage->flattened_ud_buf.empty();
                if (flat_index) {
                    ++g_stage_a_copies.shared_stages;
                    g_stage_a_copies.shared_bytes += stage->flattened_ud_buf.size() * sizeof(u32);
                }
            }
            size += sizeof(PacketStage) + AlignPacket(bytes) +
                    u32(ring.size() * sizeof(RingBinding));
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
    }
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    if (verify) {
        size += sizeof(AmdGpu::Regs);
    }

    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify;
    packet.cb_extent = liverpool->last_cb_extent;
    packet.db_extent = liverpool->last_db_extent;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    for (u32 i = 0; i < num_blocks; ++i) {
        std::memcpy(out,
                    liverpool->regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto flat_index = flat_indices[stage_index];
        const auto& ring = rings[stage_index++];
        auto& header = *reinterpret_cast<PacketStage*>(out);
        header = {stage,
                  stage->pgm_base,
                  static_cast<u32>(stage->user_data.size()),
                  static_cast<u32>(stage->flattened_ud_buf.size()),
                  static_cast<u32>(ring.size()),
                  flat_index};
        out += sizeof(PacketStage);
        std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
        out += ring.size() * sizeof(RingBinding);
        std::memcpy(out, stage->user_data.data(), stage->user_data.size_bytes());
        if (!flat_index && !stage->flattened_ud_buf.empty()) {
            std::memcpy(out + stage->user_data.size_bytes(), stage->flattened_ud_buf.data(),
                        stage->flattened_ud_buf.size() * sizeof(u32));
        }
        if (ConstCheckHash() && u32(stage->pgm_hash) == ConstCheckHash()) {
            ConstSnapshot snapshot{
                {stage->user_data.begin(), stage->user_data.end()},
                stage->flattened_ud_buf,
                stage->srt_info.walker_func,
                {}};
            for (const auto& binding : ring) {
                if (binding.address && binding.size &&
                    memory->IsValidGpuMapping(binding.address, binding.size)) {
                    const auto* bytes = reinterpret_cast<const u8*>(binding.address);
                    snapshot.rings.emplace_back(binding.address,
                                                std::vector<u8>(bytes, bytes + binding.size));
                }
            }
            std::scoped_lock lk{const_mutex};
            const_pending.push_back(std::move(snapshot));
        }
        out += AlignPacket(u32(stage->user_data.size() + (flat_index ? 0 : stage->flattened_ud_buf.size())) *
                           sizeof(u32));
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(AmdGpu::ComputeProgram));
        out += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(AmdGpu::Regs));
        out += sizeof(AmdGpu::Regs);
    }
    dirty.Clear();
    draw_pipe->Commit(static_cast<u32>(out - start));
    if (BbStats::Enabled()) {
        g_stage_a_copies.packets += static_cast<u64>(out - start);
        g_stage_a_copies.regs += num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
        g_stage_a_copies.user_data += inline_bytes;
        PrintPipeStats();
    }

}

void Rasterizer::RetireSubmission() {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle,
                            bool passes_skin_batch) {
    if (!UseDrawPipe() || BbToggle::Disabled(toggle)) {
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, size, task, passes_skin_batch};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    draw_pipe->Commit(total);
    if (BbStats::Enabled()) {
        ++g_stage_a_copies.tasks;
        g_stage_a_copies.task_bytes += total;
    }
    return true;
}

namespace {
// BB_SLOW_PACKETS groups slow recording tasks by function or pipeline.
struct SlowPackets {
    struct Entry {
        u64 count = 0, ticks = 0, max_ticks = 0;
        u32 kind = 0;
        const void* what = nullptr;
    };
    std::mutex mutex;
    std::unordered_map<u64, Entry> entries;
    u64 all_count = 0, all_ticks = 0, window_start = 0;
};

SlowPackets& GetSlowPackets() {
    static SlowPackets slow;
    return slow;
}

bool SlowPacketsOn() {
    static const bool on = std::getenv("BB_SLOW_PACKETS") != nullptr;
    return on;
}

u64 TicksPerUs() {
    static const u64 ticks = [] {
        const u64 t0 = bb_rdtsc();
        const auto c0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(2)) {
        }
        return std::max<u64>((bb_rdtsc() - t0) / 2000, 1);
    }();
    return ticks;
}

void NoteSlowPacket(u32 kind, const void* what, u64 ticks) {
    auto& slow = GetSlowPackets();
    std::scoped_lock lk{slow.mutex};
    ++slow.all_count;
    slow.all_ticks += ticks;
    const u64 per_us = TicksPerUs();
    if (ticks >= 200 * per_us) {
        auto& entry = slow.entries[reinterpret_cast<u64>(what) ^ (u64(kind) << 56)];
        ++entry.count;
        entry.ticks += ticks;
        entry.max_ticks = std::max(entry.max_ticks, ticks);
        entry.kind = kind;
        entry.what = what;
    }
    const u64 now = bb_rdtsc();
    if (slow.window_start == 0) {
        slow.window_start = now;
        return;
    }
    if (now - slow.window_start < 5'000'000 * per_us) {
        return;
    }
    const double secs = double(now - slow.window_start) / per_us / 1e6;
    std::vector<std::pair<u64, SlowPackets::Entry>> top(slow.entries.begin(), slow.entries.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
    std::printf("Slow packets over %.1f s: %.0f packets/s, %.1f ms/s on the recording thread; "
                "over 200 us:\n",
                secs, slow.all_count / secs, slow.all_ticks / 1e3 / per_us / secs);
    static constexpr const char* kinds[] = {"draw", "task", "dispatch", "special", "indirect",
                                            "indirect dispatch"};
    for (size_t i = 0; i < top.size() && i < 10; ++i) {
        const auto& e = top[i].second;
        std::string what;
        if (e.kind == 1) { // a task: its function, as an offset for llvm-symbolizer
            Dl_info info{};
            const u64 base = dladdr(e.what, &info) && info.dli_fbase
                                 ? reinterpret_cast<u64>(info.dli_fbase)
                                 : 0;
            what = fmt::format("task +{:#x}", reinterpret_cast<u64>(e.what) - base);
        } else if (e.what) {
            const auto* pipeline = static_cast<const Pipeline*>(e.what);
            for (const auto* stage : pipeline->GetStages()) {
                if (stage) {
                    what += fmt::format(" {:016x}", stage->pgm_hash);
                }
            }
        }
        std::printf("  %-17s %6.1f/s %7.0f us each (max %6.0f) %6.1f ms/s %s\n",
                    kinds[std::min<u32>(e.kind, 5)], e.count / secs,
                    double(e.ticks) / per_us / e.count, double(e.max_ticks) / per_us,
                    e.ticks / 1e3 / per_us / secs, what.c_str());
    }
    slow.entries.clear();
    slow.all_count = slow.all_ticks = 0;
    slow.window_start = now;
}

struct SlowPacketTimer {
    u32 kind;
    const void* what;
    u64 start;
    ~SlowPacketTimer() {
        if (start) {
            NoteSlowPacket(kind, what, bb_rdtsc() - start);
        }
    }
};
} // namespace

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    auto& self = *static_cast<Rasterizer*>(context);
    const auto packet_kind = *reinterpret_cast<const PacketKind*>(data);
    const SlowPacketTimer slow_timer{
        u32(packet_kind),
        packet_kind == PacketKind::Task
            ? reinterpret_cast<const void*>(reinterpret_cast<const TaskPacket*>(data)->task)
            : static_cast<const void*>(reinterpret_cast<const DrawPacket*>(data)->pipeline),
        SlowPacketsOn() ? bb_rdtsc() : 0};
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        if (self.skin_batch && !task.passes_skin_batch) {
            self.FlushSkinBatch(0, reinterpret_cast<u64>(task.task)); // g2-arm64: batch first
        }
        task.task(self, data + sizeof(TaskPacket));
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    const u8* in = data + sizeof(DrawPacket);
    const auto* blocks = reinterpret_cast<const u16*>(in);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    auto& regs = self.pipe_regs;
    self.draw_state_memo.dirty |= packet.regs_reset;
    if (packet.regs_reset) {
        regs.SetDefaults();
    }
    for (u32 i = 0; i < packet.num_blocks; ++i) {
        self.draw_state_memo.dirty |= DrawStateMemo::inputs[blocks[i]];
        std::memcpy(regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords, in,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        in += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    Shader::Info::ud_snapshot_thread.SetCurrent();
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        self.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const auto* words = reinterpret_cast<const u32*>(in);
        const u32* flat = stage.prepared_flat
                            ? packet.prepared->stages[stage.prepared_flat - 1].flat
                            : words + stage.ud_size;
        Shader::Info::ud_snapshots[i] = {stage.info, words, stage.ud_size, flat,
                                         stage.flat_size, stage.pgm_base};
        in += AlignPacket((stage.ud_size + (stage.prepared_flat ? 0 : stage.flat_size)) * sizeof(u32));
    }
    Shader::Info::num_ud_snapshots = packet.num_stages;
    self.num_ring_stages = packet.num_stages;
    const AmdGpu::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const AmdGpu::ComputeProgram*>(in);
        in += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::ud_snapshots[i];
            const auto& srt = snapshot.info->srt_info;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if (!srt.walker_func || snapshot.flat_size == 0 || snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            // Pointers in the tables may be stale by now: a fault only skips the check.
            sigjmp_buf recover;
            if (sigsetjmp(recover, 0)) {
                runtime_fault_recover = nullptr;
                continue;
            }
            runtime_fault_recover = &recover;
            Shader::RunSrtWalker(srt.walker_func, snapshot.user_data, flat.data());
            runtime_fault_recover = nullptr;
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const AmdGpu::Regs*>(in);
        in += sizeof(AmdGpu::Regs);
        static u32 reports = 0;
        for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * AmdGpu::RegDirty::BlockWords;
            if (std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32)) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    if (self.skin_batch && (!cs || indirect)) {
        // g2-arm64: direct dispatches decide in DispatchRecord.
        self.FlushSkinBatch(0, packet.kind == PacketKind::Special ? 1 : 2);
    }
    self.stage_regs = &regs;
    self.pipe_cb_extent = packet.cb_extent;
    self.pipe_db_extent = packet.db_extent;
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        self.FilterDraw();
    } else if (cs) {
        self.stage_cs = cs;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        self.stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                        packet.is_indexed, packet.index_offset);
    }
    Shader::Info::num_ud_snapshots = 0;
    self.num_ring_stages = 0;
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
    // Only between complete packets, after stamping ring allocations. Never drain
    // stage B from itself. Only a fully stored scope may be split on starvation.
    static const bool feed = [] {
        const auto* env = std::getenv("BB_ELDEN_EARLY_SUBMIT");
        const auto* forced = std::getenv("BB_MIDFRAME_FLUSH");
        return (!env || *env != '0') && (!forced || !std::atoi(forced));
    }();
    // One extra feed, only on a naturally closed scope and an empty GPU queue.
    // Never split another rendering pass or bypass the normal submission path.
    static const bool refeed = [] {
        const auto* env = std::getenv("BB_ELDEN_SECOND_CLOSED_FEED");
        return !env || *env != '0';
    }();
    if (feed && BbSettings::Get().elden_ring && self.elden_submitted &&
        self.elden_advance && refeed && !self.elden_refed) {
        if (packet.kind == PacketKind::Draw &&
            static_cast<const GraphicsPipeline*>(packet.pipeline)->IsEldenGbuffer())
            ++self.elden_geometry;
        if (EldenCpu::ProbeSecond(self.elden_geometry, self.elden_first_feed,
                                  self.elden_second_probe, !self.scheduler.IsRendering(),
                                  true, self.elden_refed) && !FrameCapture::Active()) {
            self.elden_second_probe = self.elden_geometry + 64;
            if (EldenCpu::FeedSecond(self.PendingSubmissions())) {
                self.elden_refed = true;
                if (BbStats::Enabled()) self.feed_second.fetch_add(1, std::memory_order_relaxed);
                self.scheduler.Flush();
                BbStats::midframe_flushes.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (feed && BbSettings::Get().elden_ring && !self.elden_submitted) {
        if (packet.kind == PacketKind::Draw &&
            static_cast<const GraphicsPipeline*>(packet.pipeline)->IsEldenGbuffer())
            ++self.elden_geometry;
        static const bool old_window = [] {
            const char* env = std::getenv("BB_ELDEN_QUEUE_WINDOW");
            return env && *env == '0';
        }();
        static const bool feed_stored = [] {
            const auto* env = std::getenv("BB_ELDEN_FEED_STORED");
            return !env || *env != '0';
        }();
        const bool open = self.scheduler.IsRendering();
        // Extra probes at closed scopes never postpone a regular probe.
        const bool regular = EldenPerf::ProbeQueue(self.elden_geometry, self.elden_next_probe,
                                                    old_window);
        static const bool empty_feed=EldenCandidate::Standalone("BB_ELDEN_EMPTY239");
        const bool safe_early = empty_feed && self.elden_advance && !open &&
            self.elden_geometry<96 && !self.skin_batch && !self.attachment_feedback_loop &&
            !self.fault_process_pending && !self.scheduler.versions.count &&
            !self.runtime.HasImageBarriers() && !self.draw_pipe->ProducerDraining();
        const bool delayed = safe_early && packet.kind==PacketKind::Dispatch &&
            self.scheduler.ProbeDelivery();
        const bool delivery = safe_early || (self.elden_advance && !open && EldenCandidate::Graphics());
        const bool probe_early = delayed || (delivery && self.elden_geometry >= self.delivery_probe &&
                                 self.elden_geometry < 384);
        const bool advance = self.elden_advance && !open &&
            self.elden_geometry >= self.elden_closed_probe && self.elden_geometry <= 608;
        static const bool tail_enabled = [] {
            const auto* opt = std::getenv("BB_ELDEN_TAIL211");
            return opt && *opt == '1';
        }();
        const bool tail = tail_enabled && self.elden_advance && !old_window &&
            self.elden_geometry >= 704 && Er211::TailProbe(self.elden_geometry,
                self.elden_closed_probe, open, self.attachment_feedback_loop,
                self.draw_pipe->ProducerDraining());
        if ((regular || advance || tail || probe_early) && !FrameCapture::Active()) {
            if (probe_early) self.delivery_probe = self.elden_geometry + 32;
            if (tail) self.elden_closed_probe = self.elden_geometry + 64;
            if (open && (!feed_stored || old_window ||
                !EldenDraw::CanFeed(self.elden_geometry, 0, self.scheduler.StoredGeometry(),
                    packet.kind == PacketKind::Draw &&
                    static_cast<const GraphicsPipeline*>(packet.pipeline)->IsEldenGbuffer(),
                    self.attachment_feedback_loop))) return;
            if (regular) self.elden_next_probe = self.elden_geometry + (old_window ? 128 : 64);
            if (advance) self.elden_closed_probe = self.elden_geometry < 192 ? 192 : self.elden_geometry + 64;
            // One outstanding submission can still keep the device busy.
            // A second submission here also forces any pending host copies.
            static const bool legacy = [] {
                const char* env = std::getenv("BB_ELDEN_EARLY_SUBMIT");
                return env && *env == '1';
            }();
            static const bool paced = [] {
                const auto* env = std::getenv("BB_ELDEN_FEED_GEOMETRY");
                return !env || *env != '0';
            }();
            const auto pending = self.PendingSubmissions();
            const bool drain = self.draw_pipe->ProducerDraining();
            // One split at most, only after a complete stored draw on an empty queue.
            if (open && pending != 0) return;
            const bool early = advance && EldenShadow::EarlyFeed(self.elden_geometry, pending, open, drain);
            const bool late = tail && !drain && Er211::TailFeed(self.elden_geometry, pending);
            const bool earlier = delivery && (empty_feed
                ? Er239::Feed(self.elden_geometry,pending,open,drain,self.elden_submitted,delayed)
                : EldenDelivery::Advance(self.elden_geometry,pending,open,drain,self.elden_submitted));
            if (earlier) self.delivery_advanced.fetch_add(1,std::memory_order_relaxed);
            if (!earlier && !(regular || advance || tail)) return;
            if (!earlier && !early && !late && !(paced && !legacy && !old_window
                    ? (self.elden_advance && !open ? EldenDraw::FeedClosed(self.elden_geometry, pending, drain)
                               : EldenPerf::FeedGeometry(self.elden_geometry, pending))
                    : EldenPerf::FeedEmptyQueue(pending, legacy))) return;
            if (early) ++self.elden_early_feeds;
            self.elden_submitted = true;
            self.elden_first_feed = self.elden_geometry;
            if (BbStats::Enabled()) {
                self.feed_total.fetch_add(1, std::memory_order_relaxed);
                self.feed_draws.fetch_add(self.elden_geometry, std::memory_order_relaxed);
                if (drain) self.feed_draining.fetch_add(1, std::memory_order_relaxed);
                if (open) self.feed_open.fetch_add(1, std::memory_order_relaxed);
            }
            self.scheduler.Flush();
            if (open) {
                // Resuming dynamic rendering loads the attachments stored by
                // the preceding submission, even if their layouts are unchanged.
                self.scheduler.Record([](vk::CommandBuffer cmd) {
                    const vk::MemoryBarrier2 stored{
                        .srcStageMask = vk::PipelineStageFlagBits2::eAllGraphics,
                        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                         vk::AccessFlagBits2::eMemoryWrite,
                    };
                    const vk::DependencyInfo dep{
                        .memoryBarrierCount = 1, .pMemoryBarriers = &stored,
                    };
                    cmd.pipelineBarrier2(dep);
                });
            }
            BbStats::midframe_flushes.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void Rasterizer::PrintPipeStats() {
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0,
               last_drain_sleeps = 0;
    static u64 last_tsc = bb_rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = bb_rdtsc();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited (%.0f/s slept), "
                "stage A waited %.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                (draw_pipe->drain_sleeps - last_drain_sleeps) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    if (BbSettings::Get().elden_ring) {
        scheduler.ReportDelivery(delivery_advanced.exchange(0), seconds);
        std::printf("ER223 pending probes=%llu hits=%llu seconds=%.3f\n",
                    (unsigned long long)pending_probes, (unsigned long long)pending_hits, seconds);
        pending_probes = pending_hits = 0;
        std::printf("Elden full shadows: %u early feeds over %.2f s\n",
                    elden_early_feeds.exchange(0), seconds);
        const auto feeds = feed_total.exchange(0);
        const auto draws = feed_draws.exchange(0);
        std::printf("Elden geometry over %.1f s: %u submissions, %u draining, %u open, %.1f draws at feed\n",
                    seconds, feeds, feed_draining.exchange(0), feed_open.exchange(0),
                    feeds ? double(draws) / feeds : 0.);
        std::printf("Elden closed refeed over %.1f s: %u submissions\n",
                    seconds, feed_second.exchange(0));
    }
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            magic_enum::enum_name(AmdGpu::PM4ItOpcode(r)).data(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    const auto mbs = [seconds](u64& bytes) {
        const double value = double(bytes) / seconds / 1048576.0;
        bytes = 0;
        return value;
    };
    std::printf("\n  stage A copies MB/s: packets %.1f (registers %.1f, user data and flat buffers "
                "%.1f), constant ring flat buffers %.1f, stream buffers %.1f; reused stream "
                "copies %.0f/s (%.1f MB/s)",
                mbs(g_stage_a_copies.packets), mbs(g_stage_a_copies.regs),
                mbs(g_stage_a_copies.user_data), mbs(g_stage_a_copies.ring_flat),
                mbs(g_stage_a_copies.ring_stream), double(g_stage_a_copies.reused) / seconds,
                mbs(g_stage_a_copies.reused_bytes));
    g_stage_a_copies.reused = 0;
    if (BbSettings::Get().elden_ring) {
        auto& a = g_stage_a_copies;
        std::printf("\nER216 flat stages=%llu shared=%llu bytes=%llu tasks=%llu taskBytes=%llu seconds=%.3f",
                    (unsigned long long)a.flat_stages, (unsigned long long)a.shared_stages,
                    (unsigned long long)a.shared_bytes, (unsigned long long)a.tasks,
                    (unsigned long long)a.task_bytes, seconds);
        a.flat_stages = a.shared_stages = a.shared_bytes = a.tasks = a.task_bytes = 0;
    }
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n");
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_drain_sleeps = draw_pipe->drain_sleeps;
    last_busy = busy;
}

bool Rasterizer::FilterDrawPasses() const {
    // FilterDraw's checks without its side effects: false when it would skip the draw or run
    // a pass of its own (fast clear elimination, resolve, depth/stencil copy).
    const auto& regs = Regs();
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const PreparedDraw* prepared) {
    RENDERER_TRACE;
    // Preserve the complete Ready-acceptance window, including pipeline selection. Filtered
    // draws also consume their ordinal, without canceling a payload before the decision.
    SCOPE_EXIT {
        if (draw_prep) {
            draw_prep->ConsumeCurrentDraw();
        }
    };
    BbStats::draws.fetch_add(1, std::memory_order_relaxed);

    // bbport: with the draw pipeline this thread only selects the pipeline and hands the draw
    // to the recording thread (DrawRecord there); draws FilterDraw handles itself run here.
    const bool pipelined = UseDrawPipe();
    if (pipelined && !FilterDrawPasses() &&
        !BbToggle::Disabled(BbToggle::PipelinedMemoryWrites)) {
        PostDraw(nullptr, nullptr, false, 0);
        return;
    }
    if (!pipelined || !FilterDrawPasses()) {
        DrainDrawPipe(DrawPipe::ReasonDraw);
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline({}, prepared);
    const PreparedDraw* used_prepared = pipeline_cache.UsedPrepared();
    if (prepared) {
        // Count actual acceptance after all program/user-data/layout guards.
        // Ready + matching registers can still fall back to regular selection.
        draw_prep->Count(used_prepared != nullptr);
    }
    if (!pipeline) {
        return;
    }
    if (pipelined && FilterDrawPasses()) {
        PostDraw(pipeline, used_prepared, is_indexed, index_offset);
        return;
    }
    DrawRecord(pipeline, used_prepared, is_indexed, index_offset);
}

// bbport diagnosis: BB_STALE_CHECK=<hex low>:<hex high> ("1": U3's deformed vertex area
// 0x1100000000-0x1101000000). Each compute dispatch writing there records its output slot; the
// guest's flip starts a new frame. Draws whose vertex inputs there lie in no slot written since
// the last flip are printed (recording thread only: dispatches, draws and the flip run there in
// stream order).
namespace {
struct StaleTracker {
    VAddr low = 0, high = 0;
    struct Slot {
        VAddr start, end;
        u32 stride, cs_hash;
        VAddr input; ///< the dispatch's first input buffer (the mesh it deforms)
    };
    /// Draws: their first buffer outside the area (a fixed per-mesh stream) -> the input mesh of
    /// the slot they read, as first seen. A different pairing later is printed.
    std::unordered_map<VAddr, VAddr> pairing;
    u64 pair_changes = 0;
    std::vector<Slot> slots; ///< this frame's output slots
    u64 frames = 0, checked = 0, stale = 0, printed = 0;
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
};
StaleTracker& Stale() {
    static StaleTracker tracker = [] {
        StaleTracker t;
        if (const char* env = std::getenv("BB_STALE_CHECK")) {
            if (env[0] == '1' && env[1] == 0) {
                t.low = 0x1100000000ull;
                t.high = 0x1101000000ull;
            } else {
                char* end;
                t.low = std::strtoull(env, &end, 16);
                t.high = *end == ':' ? std::strtoull(end + 1, nullptr, 16) : 0;
            }
        }
        return t;
    }();
    return tracker;
}
bool StaleCheckEnabled() {
    return Stale().high != 0;
}
/// One dispatch's output: the lowest written buffer and its size (the interleaved streams of a
/// slot start at +0, +0xc, +0x14).
void NoteComputeSlot(VAddr start, u64 size, u32 stride, u32 cs_hash, VAddr input) {
    auto& t = Stale();
    if (start >= t.high || start + size <= t.low) {
        return;
    }
    t.slots.push_back({start, start + size, stride, cs_hash, input});
}
void CheckStaleRead(VAddr address, u64 size, u32 vs_hash) {
    auto& t = Stale();
    if (address >= t.high || address + size <= t.low) {
        return;
    }
    ++t.checked;
    const bool found = std::ranges::any_of(t.slots, [address](const auto& slot) {
        return address >= slot.start && address < slot.end;
    });
    if (!found) {
        ++t.stale;
        if (t.printed++ < 300) {
            std::printf("Stale check: vs %08x reads %#llx (%llu bytes), in no output slot of frame "
                        "%llu (%zu slots)\n",
                        vs_hash, static_cast<unsigned long long>(address),
                        static_cast<unsigned long long>(size),
                        static_cast<unsigned long long>(t.frames), t.slots.size());
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - t.window >= std::chrono::seconds(5)) {
        std::printf("Stale check: %llu of %llu vertex reads in no slot of the current frame (5 s, "
                    "%llu frames)\n",
                    static_cast<unsigned long long>(t.stale),
                    static_cast<unsigned long long>(t.checked),
                    static_cast<unsigned long long>(t.frames));
        t.checked = t.stale = 0;
        t.window = now;
    }
}
} // namespace


void Rasterizer::CheckConstants() {
    if (!ConstCheckHash()) {
        return;
    }
    std::scoped_lock lk{const_mutex};
    for (const auto& snapshot : const_pending) {
        ++const_checked;
        std::vector<u32> flat(snapshot.flat.size());
        std::memcpy(flat.data(), snapshot.user_data.data(),
                    std::min(flat.size(), snapshot.user_data.size()) * sizeof(u32));
        if (snapshot.walker) {
            Shader::RunSrtWalker(snapshot.walker, snapshot.user_data.data(), flat.data());
        }
        std::string changes;
        for (size_t i = 0; i < flat.size(); ++i) {
            if (flat[i] != snapshot.flat[i] && changes.size() < 300) {
                changes += fmt::format(" flat[{}] {:08x}->{:08x}", i, snapshot.flat[i], flat[i]);
            }
        }
        for (const auto& [address, bytes] : snapshot.rings) {
            if (memory->IsValidGpuMapping(address, bytes.size()) &&
                std::memcmp(reinterpret_cast<const void*>(address), bytes.data(), bytes.size())) {
                changes += fmt::format(" ring {:#x} ({} bytes)", address, bytes.size());
            }
        }
        if (!changes.empty()) {
            ++const_changed;
            if (const_printed++ < 300) {
                std::printf("Const check: shader %08x constants changed before the fence:%s\n",
                            ConstCheckHash(), changes.c_str());
            }
        }
    }
    const_pending.clear();
    static auto window = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - window >= std::chrono::seconds(5)) {
        window = std::chrono::steady_clock::now();
        std::printf("Const check: %llu draws checked, %llu with changed constants\n",
                    static_cast<unsigned long long>(const_checked),
                    static_cast<unsigned long long>(const_changed));
    }
}

// bbport diagnosis: BB_FORCE_UPLOAD_VS=<vertex shader hash>[:index|:buffers]: that shader's
// draws upload their index data and/or read-only buffers from guest memory again (as
// BB_FORCE_VB_UPLOAD does for every draw).
static u32 ForceUploadVs(bool index) {
    static const std::pair<u32, int> setting = [] {
        const char* env = std::getenv("BB_FORCE_UPLOAD_VS");
        if (!env) {
            return std::pair<u32, int>{0, 0};
        }
        char* end;
        const u32 hash = static_cast<u32>(std::strtoull(env, &end, 16));
        const int kind = !std::strcmp(end, ":index") ? 1 : !std::strcmp(end, ":buffers") ? 2 : 3;
        return std::pair<u32, int>{hash, kind};
    }();
    return (setting.second & (index ? 1 : 2)) ? setting.first : 0;
}

// bbport: BB_SKIP_SHADERS=<hash>,...: draws and dispatches of these pixel/compute shaders
// are not recorded (diagnostic: which pass of a frame causes a visual problem).
static bool SkipShader(u64 hash) {
    static const std::vector<u64> skipped = [] {
        std::vector<u64> list;
        if (const char* env = std::getenv("BB_SKIP_SHADERS")) {
            for (const char* p = env; *p;) {
                char* end;
                const u64 value = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                list.push_back(value);
                p = *end == ',' ? end + 1 : end;
            }
        }
        return list;
    }();
    return hash && std::find(skipped.begin(), skipped.end(), hash) != skipped.end();
}

bool Rasterizer::HandleEldenEffects(const GraphicsPipeline* pipeline) {
    if (!BbSettings::Get().elden_ring) {
        return false;
    }
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!ps) {
        return false;
    }
    const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
    using enum EldenEffects::DrawAction;
    const auto action = EldenEffects::Action(vs, ps->pgm_hash);
    if (action == None) {
        return false;
    }
    if (action == SkipVolumeComposite || action == SkipNoiseFog) {
        static bool reported_volume = false;
        static bool reported_noise = false;
        bool& reported = action == SkipVolumeComposite ? reported_volume : reported_noise;
        if (!reported) {
            reported = true;
            std::printf("Elden Ring: suppressed %s draw VS %08x PS %08x\n",
                        action == SkipVolumeComposite ? "volumetric composite" : "noise fog",
                        u32(vs), u32(ps->pgm_hash));
        }
        if (action == SkipVolumeComposite) return true;
    }

    // A skipped noise draw cannot leave the previous contents of a reused quarter
    // surface for the next upsample. Preserve the skip on every unsupported target.
    const bool noise = action == SkipNoiseFog;
    const auto& regs = Regs();
    if ((pipeline->GetGraphicsKey().mrt_mask & 0xff) != 1 ||
        !regs.color_buffers[0].Address() || upscaler->Enabled()) {
        return noise;
    }
    VideoCore::TextureCache::ImageDesc target{regs.color_buffers[0], CbExtent(0)};
    if (target.info.num_samples != 1 || target.info.resources != VideoCore::SubresourceExtent{} ||
        target.view_info.range != VideoCore::SubresourceRange{}) {
        return noise;
    }
    if (noise && !EldenEffects::NoiseQuarter(target.info.size.width, target.info.size.height)) {
        return true;
    }
    const bool clear_fog = noise || action == ClearFogIntermediate || action == ResolveNoiseFog;
    if (action == ResolveNoiseFog) {
        // The upsample has only two depth inputs and the 320x180 or 640x360 fog texture.
        // The next transparent draw starts from unit transmittance in the half-size target.
        // The full-size draw blended only the already-disabled fog into the lit scene.
        if (ps->images.size() != 3) {
            return false;
        }
        const auto input = ps->images[2].GetSharp(*ps);
        if (!input.Address() || input.GetType() != AmdGpu::ImageType::Color2D ||
            !IsKnownFormat(input.GetDataFmt(), input.GetNumberFmt()) ||
            LiverpoolToVK::SurfaceFormat(input.GetDataFmt(), input.GetNumberFmt()) !=
                vk::Format::eR16G16B16A16Sfloat ||
            (u32(input.width) + 1) * 2 != target.info.size.width ||
            (u32(input.height) + 1) * 2 != target.info.size.height) {
            return false;
        }
        if (target.info.pixel_format == vk::Format::eB10G11R11UfloatPack32) {
            return true;
        }
    }
    const auto format = clear_fog ? vk::Format::eR16G16B16A16Sfloat
                                  : vk::Format::eB10G11R11UfloatPack32;
    if (target.info.pixel_format != format) {
        return noise;
    }
    const auto is_full_surface = [&](const VideoCore::Image& image) {
        return image.info.pixel_format == format && image.info.size == target.info.size &&
               image.info.num_samples == 1 &&
               image.info.resources == VideoCore::SubresourceExtent{} &&
               image.info.type == AmdGpu::ImageType::Color2D;
    };

    VideoCore::ImageId source_id{};
    if (!clear_fog) {
        if (ps->images.size() <= EldenEffects::CurrentHdrSlot) {
            return false;
        }
        const auto& scene = ps->images[EldenEffects::CurrentHdrSlot];
        const auto sharp = scene.GetSharp(*ps);
        if (scene.is_written || scene.is_depth || scene.table_count || !sharp.Address() ||
            sharp.Address() == target.info.guest_address ||
            sharp.GetType() != AmdGpu::ImageType::Color2D) {
            return false;
        }
        VideoCore::TextureCache::ImageDesc source{sharp, scene};
        if (source.info.pixel_format != format || source.info.size != target.info.size ||
            source.info.num_samples != 1 ||
            source.info.resources != VideoCore::SubresourceExtent{} ||
            source.view_info.range != VideoCore::SubresourceRange{}) {
            return false;
        }
        // Keep the game's temporal resolve for fine geometry and alpha-tested fabric as soon
        // as its ping-pong history is live. Seed it from current HDR on startup or recreation.
        if (ps->images.size() > EldenEffects::HistoryHdrSlot) {
            const auto& history_resource = ps->images[EldenEffects::HistoryHdrSlot];
            const auto history_sharp = history_resource.GetSharp(*ps);
            if (!history_resource.is_written && !history_resource.is_depth &&
                !history_resource.table_count && history_sharp.Address() &&
                history_sharp.Address() != sharp.Address() &&
                history_sharp.Address() != target.info.guest_address &&
                history_sharp.GetType() == AmdGpu::ImageType::Color2D) {
                VideoCore::TextureCache::ImageDesc history{history_sharp, history_resource};
                if (history.info.pixel_format == format && history.info.size == target.info.size &&
                    history.view_info.range == VideoCore::SubresourceRange{}) {
                    const auto history_id = texture_cache.FindImage(history, true);
                    const auto& resident = texture_cache.GetImage(history_id);
                    if (resident.info.guest_address == history.info.guest_address &&
                        is_full_surface(resident) && resident.SafeToDownload()) {
                        static bool reported_temporal = false;
                        if (!reported_temporal) {
                            reported_temporal = true;
                            std::printf("Elden Ring: temporal resolve PS %08x has valid HDR history\n",
                                        u32(ps->pgm_hash));
                        }
                        return false;
                    }
                }
            }
        }
        source_id = texture_cache.FindImage(source, true);
        texture_cache.UpdateImage(source_id);
    }

    const auto target_id = texture_cache.FindImage(target, true);
    if (source_id == target_id) {
        return noise;
    }
    auto& dst = texture_cache.GetImage(target_id);
    if (!is_full_surface(dst) || dst.info.guest_address != target.info.guest_address) {
        return noise;
    }
    auto* src = source_id ? &texture_cache.GetImage(source_id) : nullptr;
    if (src && (!is_full_surface(*src) || !src->SafeToDownload())) {
        return noise;
    }
    texture_cache.UpdateImage(target_id);
    // The original draw is a full-target write. Keep the target and ordering that the next
    // render passes expect. Fog alpha is transmittance (one lets scene color through).
    if (clear_fog) {
        vk::ClearValue neutral{};
        neutral.color = vk::ClearColorValue(std::array{0.f, 0.f, 0.f, 1.f});
        runtime.ClearImage(&dst, target.view_info.range, neutral);
    } else {
        runtime.CopyImage(src, &dst);
    }
    dst.usage.render_target = 1u;
    texture_cache.TouchMeta(regs.color_buffers[0].CmaskAddress(), 0, false);
    if (FrameCapture::Active()) {
        const VideoCore::ImageInfo* color = &dst.info;
        FrameCapture::BeginPass(&color, 1, nullptr);
        if (src) {
            FrameCapture::Sampled(src->info, false);
        }
        FrameCapture::Draw(vs, ps->pgm_hash, 3, 1);
        FrameCapture::Note(clear_fog ? "neutral noise fog intermediate" : "current HDR without history");
    }
    static bool reported_fog_clear = false, reported_noise_clear = false, reported_resolve = false;
    static bool reported_hdr_copy = false;
    bool& reported = noise ? reported_noise_clear : action == ResolveNoiseFog ? reported_resolve :
                     clear_fog ? reported_fog_clear : reported_hdr_copy;
    if (!reported) {
        reported = true;
        std::printf("Elden Ring: %s PS %08x (%ux%u)\n",
                    clear_fog ? "cleared noise fog intermediate for" : "copied current HDR for",
                    u32(ps->pgm_hash), dst.info.size.width, dst.info.size.height);
    }
    return true;
}

// A/B only. Never remove attachment writes, clears, memory side effects or a transition.
bool Rasterizer::TryElideEldenDepthTestDraw(const GraphicsPipeline* pipeline) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_DEPTH_TEST_DRAW_AB");
        return env && env[0] == '1';
    }();
    static const bool profile = [] {
        const char* env = std::getenv("BB_ELDEN_DRAW_WORK_PROFILE");
        return env && env[0] == '1';
    }();
    if ((!enabled && !profile) || !BbSettings::Get().elden_ring ||
        pipeline->GetGraphicsKey().num_color_attachments != 0) return false;
    const bool stats = BbStats::Enabled();
    const auto reject = [&](BbStats::DepthDrawBlocker reason) {
        if (stats) BbStats::elden_depth_blockers[static_cast<unsigned>(reason)].fetch_add(
            1, std::memory_order_relaxed);
        return false;
    };
    if (!pipeline->OmitsEldenFragment() || !db_desc.first)
        return reject(BbStats::DepthDrawBlocker::FragmentOrTarget);
    if (
        upscaler->Enabled() || camera_motion->Enabled() ||
        camera_motion->VelocityMode() || scene_targets->Reduced() ||
        FrameCapture::Active() || g_gpu_checkpoints || EmulatorSettings.IsPatchShaders()) {
        return reject(BbStats::DepthDrawBlocker::RedirectOrDebug);
    }
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    const auto& dc = regs.depth_control;
    const auto& dr = regs.depth_render_control;
    const auto& ro = regs.depth_render_override;
    const bool read_only_depth = regs.depth_buffer.DepthValid() && dc.depth_enable &&
        !dc.depth_write_enable && !dc.stencil_enable &&
        regs.depth_view.slice_start == regs.depth_view.slice_max;
    const bool no_attachment_effects = key.num_color_attachments == 0 && !key.motion_vectors &&
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable &&
        !dr.depth_clear_enable && !dr.stencil_clear_enable && !dr.depth_copy &&
        !dr.stencil_copy && !dr.resummarize_enable && !dr.decompress_enable &&
        !dr.copy_centroid && !dr.copy_sample && !ro.force_z_dirty &&
        !ro.force_stencil_dirty && !ro.noop_cull_disable;
    if (!read_only_depth || !no_attachment_effects)
        return reject(BbStats::DepthDrawBlocker::AttachmentEffects);

    const auto stages = pipeline->GetStages();
    const auto* vs = stages[u32(Shader::SwStage::Vertex)];
    if (!vs || Shader::Backend::SPIRV::IsForcedShader(vs->pgm_hash))
        return reject(BbStats::DepthDrawBlocker::VertexEffects);
    // The fragment elision bit comes from the compiled specialization. For the
    // vertex stage require no memory effects using serialized resource metadata.
    // Tessellation/geometry and diagnostic shader replacements are excluded.
    const bool pure_vertex = std::ranges::all_of(stages, [&](const Shader::Info* stage) {
        if (!stage || stage->sw_stage == Shader::SwStage::Fragment) return true;
        return stage == vs && !stage->uses_dma && !stage->translation_failed &&
            std::ranges::none_of(stage->buffers, &Shader::BufferResource::is_written) &&
            std::ranges::none_of(stage->images, &Shader::ImageResource::is_written);
    });
    if (!pure_vertex) return reject(BbStats::DepthDrawBlocker::VertexEffects);

    const auto& depth = texture_cache.GetImage(db_desc.first);
    const auto htile = regs.depth_htile_data_base.GetAddress();
    const bool known_clean_metadata = (!htile || bool(texture_cache.IsMeta(htile))) &&
        !texture_cache.IsMetaCleared(htile, regs.depth_view.slice_start);
    const bool continuing_rendering = begin_memo.valid &&
        scheduler.IsRenderingWithAttachments(begin_memo.state) &&
        begin_memo.state.num_color_attachments == 0 &&
        begin_memo.state.depth_stencil_attachment.has_depth &&
        !begin_memo.state.depth_stencil_attachment.has_stencil &&
        begin_memo.state.depth_store_op == vk::AttachmentStoreOp::eNone &&
        !begin_memo.state.depth_stencil_attachment.depth_clear &&
        !begin_memo.state.depth_stencil_attachment.stencil_clear &&
        !depth.binding.is_bound && !depth.binding.needs_rebind && !depth.binding.force_general &&
        !needs_barrier && !needs_image_barrier && !runtime.HasImageBarriers() &&
        !fault_process_pending && MakeBeginSignature(pipeline) == begin_memo.signature;
    const EldenWork::DepthTestDrawProof proof{true, read_only_depth, no_attachment_effects,
        pure_vertex, continuing_rendering, known_clean_metadata, true};
    if (!known_clean_metadata) return reject(BbStats::DepthDrawBlocker::Metadata);
    if (!proof.CanElide()) return reject(BbStats::DepthDrawBlocker::ScopeOrHazard);
    if (BbStats::enabled) {
        BbStats::elden_depth_test_draw_candidates.fetch_add(1, std::memory_order_relaxed);
        if (enabled) {
            BbStats::elden_depth_test_draws_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return enabled;
}

void Rasterizer::CountEldenDrawWork(const GraphicsPipeline* pipeline) {
    if (!BbStats::Enabled() || !BbSettings::Get().elden_ring) return;
    unsigned group = 3; // other color
    if (pipeline->GetGraphicsKey().num_color_attachments == 0) {
        group = 1; // other depth
        if (db_desc.first) {
            const auto& info = texture_cache.GetImage(db_desc.first).info;
            if (info.size.width == 4096 && info.size.height == 4096 &&
                info.pixel_format == vk::Format::eD16Unorm) group = 0; // shadow atlas
        }
        if (pipeline->OmitsEldenFragment()) {
            BbStats::elden_depth_fragments_elided[group].fetch_add(1, std::memory_order_relaxed);
        }
    } else if (pipeline->IsEldenGbuffer()) {
        group = 2;
        if (pipeline->UsesEldenVrs()) BbStats::elden_vrs_draws.fetch_add(1, std::memory_order_relaxed);
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (ps) {
            unsigned index = 4;
            switch (u32(ps->pgm_hash)) {
            case 0x455f6cb8: index = 0; break;
            case 0x9c0e8998: index = 1; break;
            case 0xb572822e: index = 2; break;
            case 0x8fb80459: index = 3; break;
            default: break;
            }
            if (index < 4) {
                BbStats::elden_hot_shader_draws[index].fetch_add(1, std::memory_order_relaxed);
                if (pipeline->UsesEldenVrs())
                    BbStats::elden_hot_shader_vrs[index].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    Er210::stats.Draw(pipeline->TriedHotShader(),pipeline->UsesHotShader(),group<2?0:group-1);
    ++BbStats::LocalBinds().groups[group];
}

// Sample the emitted Vulkan call on the recording thread, not the guest draw
// preparation thread. Thread CPU clock overhead is included; do not treat it
// as an exact per-call latency. No logging or extra clock calls on 63/64 binds.
static void BindEldenGraphicsProfiled(vk::CommandBuffer cmdbuf, vk::Pipeline handle) {
    static thread_local unsigned sequence = 0;
    const bool sample = BbStats::Enabled() && BbSettings::Get().elden_ring &&
        (++sequence & 63u) == 0;
    if (!sample) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        return;
    }
    const auto start = BbStats::CompletionWaitTimer::ThreadCpuNs();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
    const auto end = BbStats::CompletionWaitTimer::ThreadCpuNs();
    if (start && end >= start) {
        BbStats::elden_graphics_bind_cpu_samples.fetch_add(1, std::memory_order_relaxed);
        BbStats::elden_graphics_bind_cpu_ns.fetch_add(end-start, std::memory_order_relaxed);
        // Estimate the sampling floor on this same recorder and core, apart
        // from stage B. One back-to-back control per 16 timed calls.
        static thread_local unsigned samples,controls;
        static thread_local u64 raw,overhead;
        static thread_local auto then=std::chrono::steady_clock::now();
        raw+=end-start;
        if ((++samples & 15u)==0) {
            const auto a=BbStats::CompletionWaitTimer::ThreadCpuNs();
            const auto b=BbStats::CompletionWaitTimer::ThreadCpuNs();
            if (a && b>=a) { overhead+=b-a; ++controls; }
            const auto now=std::chrono::steady_clock::now();
            if (controls && now-then>=std::chrono::seconds(5)) {
                std::printf("Elden210 recorder binds=%u raw=%.1f ns controls=%u clock=%.1f ns\n",
                    samples,double(raw)/samples,controls,double(overhead)/controls);
                then=now;
                samples=controls=0;
                raw=overhead=0;
            }
        }
    }
}

bool Rasterizer::ShouldBindEldenGraphics(vk::Pipeline handle) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ELDEN_GRAPHICS_BIND_AB");
        return env && env[0] == '1';
    }();
    const bool eligible = BbSettings::Get().elden_ring &&
        !upscaler->Enabled() && !scene_targets->Reduced() &&
        !FrameCapture::Active() && !g_gpu_checkpoints;
    const bool candidate = !scheduler.ShouldBindGuestGraphics(handle, eligible);
    const bool skip = enabled && candidate && !Er210::GeometryReplay();
    if (BbStats::Enabled() && BbSettings::Get().elden_ring) {
        auto& stats = BbStats::LocalBinds();
        ++stats.attempts;
        stats.candidates += candidate;
        stats.skips += skip;
    }
    return !skip;
}

void Rasterizer::DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset) {
    if (auto* profiler = GpuProfiler::Get()) profiler->CountDraw(pipeline->IsEldenGbuffer());
    SCOPE_EXIT { if (instance_trace.output) instance_trace = {}; };
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    if (const auto* skip_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        skip_ps && SkipShader(skip_ps->pgm_hash)) {
        return;
    }
    if (SkipShader(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash)) {
        return; // bbport: BB_SKIP_SHADERS also matches vertex shaders
    }
    if (HandleEldenEffects(pipeline)) {
        return;
    }
    const auto& regs = Regs();
    // bbport: the pass copying a finished frame to a display buffer; the previous draw's
    // target is that frame.
    const auto* display_ps=pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (camera_motion->Enabled() && regs.color_buffers[0] &&
        FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address()) &&
        (!camera_motion->VelocityMode() || upscaler->IsDisplayBoundary(display_ps?display_ps->pgm_hash:0))) {
        // Read the actual sampled source of Uncharted's final display copy. Never
        // infer the temporal input from whichever RGBA8 post target was seen last.
        VideoCore::ImageId temporal_source{};
        if(display_ps && camera_motion->VelocityMode() && BbSettings::Get().upscaler!=BbSettings::UpscalerOff) {
            const PreparedStage* prepared_display=nullptr;
            for(u32 i=0;used_prepared && i<used_prepared->num_stages;++i) {
                const auto& stage=used_prepared->stages[i];
                if(&stage.program->info==display_ps && stage.num_images==display_ps->images.size())prepared_display=&stage;
            }
            unsigned candidates=0;
            for(u32 i=0;i<display_ps->images.size();++i) {
                const auto& resource=display_ps->images[i];
                if(resource.is_written || resource.table_count)continue;
                const auto sharp=prepared_display?prepared_display->image_sharps[i]:resource.GetSharp(*display_ps);
                if(!sharp.Address() || !memory->IsValidGpuMapping(sharp.Address(),0) ||
                   !IsKnownFormat(sharp.GetDataFmt(),sharp.GetNumberFmt()))continue;
                auto source_desc=CachedImageDescEntry(sharp,resource).desc;
                const auto id=texture_cache.FindImage(source_desc);
                const auto& image=texture_cache.GetImage(id);
                if((image.info.pixel_format==vk::Format::eR8G8B8A8Unorm || image.info.pixel_format==vk::Format::eR8G8B8A8Srgb) &&
                   upscaler->MatchesSceneTarget(image.info.size.width,image.info.size.height) &&
                   !FrameCapture::IsDisplayBuffer(image.info.guest_address)) {
                    ++candidates;temporal_source=id;
                }
            }
            if(candidates!=1)temporal_source={};
            if(temporal_source)texture_cache.UpdateImage(temporal_source);
        }
        upscaler->BeforeDisplay(display_ps?display_ps->pgm_hash:0,temporal_source);
        scene_started = false;
        camera_motion->OnDisplayPass(cb_descs[0].first);
        if (upscaler->OnFrameStart()) {
            object_motion->InvalidateHistory();
            camera_motion->InvalidateHistory();
        }
        camera_motion->SetJitter(upscaler->Jitter());
        object_motion->OnFrameStart();
        NoteFrameStart();
        static const char* scene_debug = std::getenv("BB_SCENE_DEBUG");
        scene_debug_frame = scene_debug && std::remove(scene_debug) == 0;
        scene_targets->debug = scene_debug_frame;
    }
    bind_prepared = used_prepared;
    motion_draw = pipeline->GetGraphicsKey().motion_vectors;
    motion_geometry = 0;

    PrepareRenderState(pipeline);
    CountEldenDrawWork(pipeline);
    if (TryElideEldenDepthTestDraw(pipeline)) {
        bind_prepared = nullptr;
        ResetBindings(false);
        DebugState.IncDrawCall();
        scheduler.KickRecording();
        return;
    }
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    const PreparedDraw* draw_prepared = bind_prepared;
    // bbport: vertex and index buffers are resolved while the helper binds textures (their
    // commands are recorded after BeginRendering, as before).
    draw_inputs = {pipeline, draw_prepared, index_offset, is_indexed, true, false};
    current_vs_hash = u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    Trail::collect_resources = Trail::Active(scheduler) && regs.num_indices == 4 &&
                               pipeline->GetGraphicsKey().num_color_attachments == 0;
    if (Trail::collect_resources) {
        Trail::direct_resources.count = 0;
        Trail::direct_resources.nulls = 0;
    }
    const auto adjacent_before = runtime.ShaderAdjacentQueries();
    const bool bound = BindResources(pipeline);
    Trail::collect_resources = false;
    bind_prepared = nullptr; // indirect draws and dispatches bind without prepared sharps
    const bool inputs_resolved = draw_inputs.resolved;
    draw_inputs.pending = false;
    if (!bound) {
        return;
    }
    auto state = BeginRendering(pipeline); // g2-arm64: BB_CLEAR_PS may change it

    if (!inputs_resolved) {
        ResolveVertexBuffers(pipeline, draw_prepared);
        if (is_indexed) {
            ResolveIndexBuffer(index_offset);
        }
    }
    EmitVertexBuffers();
    if (is_indexed) {
        EmitIndexBuffer();
    }

    // One opportunity per draw. A state change may still close the pass.
    if (BbStats::Enabled() && BbSettings::Get().elden_ring) {
        Er210::stats.ProbeDraw(scheduler.IsRendering(),
            needs_barrier || needs_image_barrier || runtime.HasImageBarriers(),
            runtime.ShaderAdjacentQueries() != adjacent_before, pipeline->IsEldenGbuffer());
    }
    if (needs_barrier || needs_image_barrier || runtime.HasImageBarriers()) {
        runtime.FlushBarriers(needs_barrier || fault_process_pending);
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    // bbport diagnosis: BB_VERTEX_CHECK=N, every Nth frame: vertex shader buffers (elements of
    // 12 to 64 bytes) whose elements start with impossible positions (NaN, infinity, beyond 1e5)
    // or with many exact zero triples, in guest memory as the draw is recorded.
    static const u64 vertex_check = [] {
        const char* env = std::getenv("BB_VERTEX_CHECK");
        return env ? std::max<u64>(1, std::strtoull(env, nullptr, 10)) : 0ull;
    }();
    if (StaleCheckEnabled()) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        auto& t = Stale();
        // The mesh: its index data (the draw's first index), the same every frame.
        const auto& index_regs = Regs();
        const VAddr fixed =
            is_indexed ? index_regs.index_base_address.Address<VAddr>() +
                             u64(index_offset) *
                                 (index_regs.index_buffer_type.index_type ==
                                          AmdGpu::IndexType::Index16 ? 2u : 4u)
                       : 0;
        VAddr slot_input = 0, slot_start = 0;
        for (const auto& resource : vs.buffers) {
            if (!resource.IsSpecial() && !resource.is_written) {
                const auto sharp = resource.GetSharp(vs);
                CheckStaleRead(sharp.base_address, sharp.GetSize(), u32(vs.pgm_hash));
                const VAddr address = sharp.base_address;
                if (address >= t.low && address < t.high) {
                    for (const auto& slot : t.slots) {
                        if (address >= slot.start && address < slot.end) {
                            slot_input = slot.input;
                            slot_start = slot.start;
                        }
                    }
                }
            }
        }
        if (fixed && slot_input) {
            const auto [it, inserted] = t.pairing.try_emplace(fixed, slot_input);
            if (!inserted && it->second != slot_input && t.pair_changes++ < 300) {
                std::printf("Pairing check: frame %llu vs %08x mesh stream %#llx reads slot %#llx "
                            "deformed from %#llx, before from %#llx\n",
                            static_cast<unsigned long long>(t.frames), u32(vs.pgm_hash),
                            static_cast<unsigned long long>(fixed),
                            static_cast<unsigned long long>(slot_start),
                            static_cast<unsigned long long>(slot_input),
                            static_cast<unsigned long long>(it->second));
            }
        }
    }
    if (vertex_check && BbStats::gpu_frames.load(std::memory_order_relaxed) % vertex_check == 0) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        for (u32 b = 0; b < vs.buffers.size(); ++b) {
            const auto& resource = vs.buffers[b];
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 stride = buffer.GetStride();
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || stride < 12 || stride > 64 || stride % 4 || size < stride) {
                continue;
            }
            const VAddr address = buffer.base_address;
            if (!memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size ||
                buffer_cache.IsRegionGpuModified(address, size)) {
                continue;
            }
            const u32 elements = std::min<u32>(size / stride, 65536);
            u32 bad = 0, zero = 0, first_bad = 0;
            for (u32 e = 0; e < elements; ++e) {
                const auto* f = reinterpret_cast<const float*>(address + u64(e) * stride);
                const bool insane = !(std::fabs(f[0]) < 1e5f && std::fabs(f[1]) < 1e5f &&
                                      std::fabs(f[2]) < 1e5f);
                first_bad = bad ? first_bad : e;
                bad += insane;
                zero += f[0] == 0.0f && f[1] == 0.0f && f[2] == 0.0f;
            }
            static std::atomic<u32> reports{0};
            if ((bad || (zero > 8 && zero * 8 > elements)) && reports.fetch_add(1) < 400) {
                std::printf("Vertex check: frame %llu vs %08x buffer %u at %#llx stride %u, %u "
                            "elements: %u insane (first %u), %u zero\n",
                            static_cast<unsigned long long>(BbStats::gpu_frames.load()),
                            u32(vs.pgm_hash), b, static_cast<unsigned long long>(address),
                            stride, elements, bad, bad ? first_bad : 0, zero);
            }
        }
    }
    // bbport diagnosis: BB_BONE_CHECK=1 reports vertex shader bone palettes (stride-16 buffers)
    // holding values no bone matrix has (NaN, infinity, beyond 1e5) as the draw is recorded.
    static const bool bone_check = std::getenv("BB_BONE_CHECK") != nullptr;
    if (bone_check) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        for (u32 b = 0; b < vs.buffers.size(); ++b) {
            const auto& resource = vs.buffers[b];
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || (buffer.GetStride() != 16 && buffer.GetStride() != 0) ||
                size < 48 * 4 || size > 16384 ||
                size % 48) {
                continue;
            }
            const VAddr address = buffer.base_address;
            if (!memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size) {
                continue;
            }
            const auto* f = reinterpret_cast<const float*>(address);
            u32 bad = 0, first = 0, zero_bones = 0, bones = size / 48;
            for (u32 i = 0; i < size / 4; ++i) {
                if (!(std::fabs(f[i]) < 1e5f)) {
                    first = bad++ ? first : i;
                }
            }
            for (u32 bone = 0; bone < bones; ++bone) {
                bool zero = true;
                for (u32 i = 0; i < 12 && zero; ++i) zero = f[bone * 12 + i] == 0.0f;
                zero_bones += zero;
            }
            static std::atomic<u32> reports{0};
            if ((bad || zero_bones) && reports.fetch_add(1) < 400) {
                std::printf("Bone check: vs %08x buffer %u at %#llx size %u: %u bad floats, first "
                            "at %u (%g), %u of %u bones zero, gpu modified %d\n",
                            u32(vs.pgm_hash), b, static_cast<unsigned long long>(address), size,
                            bad, first, f[first], zero_bones, bones,
                            int(buffer_cache.IsRegionGpuModified(address, size)));
            }
        }
    }
    if (motion_draw && motion_geometry) {
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [base_vertex, first_instance] =
            GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
        const u32 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr index_address = is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
        // Without a character-size skeleton the draw is gated on its bone palette changing
        // since last frame (model constants follow the camera, the palette does not). The
        // check comes first: most gated draws are static world pieces with long index lists.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        bool gated = !all_motion;
        u64 palette = 0;
        for (const auto& resource : vs.buffers) {
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || buffer.GetStride() != 16) continue;
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                gated = false;
                break;
            }
            const VAddr address = buffer.base_address;
            if (role == Motion::BufferRole::SmallSkeleton &&
                memory->IsValidGpuMapping(address, 0) &&
                memory->ClampRangeSize(address, size) == size) {
                palette = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                               palette);
            }
        }
        push_data.motion_param = 0;
        if (!gated || object_motion->Moving({.shader = vs.pgm_hash,
                                             .geometry = motion_geometry,
                                             .indices = index_address,
                                             .index_count = regs.num_indices,
                                             .instances = regs.num_instances.NumInstances(),
                                             .first_instance = first_instance},
                                            palette)) {
            Motion::VertexRange range{base_vertex, regs.num_indices};
            u64 topology = 0;
            if (is_indexed) {
                range = {};
                const u64 bytes = u64(regs.num_indices) * index_size;
                if (index_address && memory->IsValidGpuMapping(index_address, 0) &&
                    memory->ClampRangeSize(index_address, bytes) == bytes) {
                    const bool restart = regs.enable_primitive_restart != 0;
                    const u32 count = regs.num_indices;
                    const auto scanned = object_motion->IndexRange(
                        {index_address, count, index_size, s32(base_vertex), restart}, [&] {
                            const auto* data = reinterpret_cast<const void*>(index_address);
                            const auto scan_range =
                                index_size == 2
                                    ? Motion::IndexedRange(
                                          std::span(static_cast<const u16*>(data), count),
                                          s32(base_vertex), restart)
                                    : Motion::IndexedRange(
                                          std::span(static_cast<const u32*>(data), count),
                                          s32(base_vertex), restart);
                            return Motion::IndexRangeCache::Result{scan_range,
                                                                   XXH3_64bits(data, bytes)};
                        });
                    range = scanned.range;
                    topology = scanned.topology;
                }
            }
            push_data.motion_param = object_motion->PrepareDraw({
                .shader = vs.pgm_hash,
                .geometry = motion_geometry,
                .indices = index_address,
                .topology = topology,
                .index_count = regs.num_indices,
                .instances = regs.num_instances.NumInstances(),
                .first_instance = first_instance,
                .vertices = range,
            });
        }
    }
    pipeline->BindResources(set_writes, push_data, &scalar_writes);
    // bbport: jitter geometry drawn with the scene depth, not full-screen passes (a shifted
    // full-screen quad leaves an edge column unwritten).
    draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    // g2-arm64 experiment: BB_CLEAR_PS=<hash>: the render pass of that pixel shader's draws
    // clears its first color attachment instead of loading it.
    static const u32 clear_ps = [] {
        const char* env = std::getenv("BB_CLEAR_PS");
        return env ? u32(std::strtoul(env, nullptr, 16)) : 0u;
    }();
    if (clear_ps && state.num_color_attachments > 0) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (ps && u32(ps->pgm_hash) == clear_ps) {
            state.color_attachments[0].is_clear = 1;
            state.color_attachments[0].clear_value = {};
        }
    }
    // g2-arm64 experiment: BB_REDIRECT_PS=<hash>: that pixel shader's draws render into a
    // scratch 1920x1080 RGBA8 image of their own instead of their first color target.
    static const u32 redirect_ps = [] {
        const char* env = std::getenv("BB_REDIRECT_PS");
        return env ? u32(std::strtoul(env, nullptr, 16)) : 0u;
    }();
    if (redirect_ps && state.num_color_attachments > 0) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (ps && u32(ps->pgm_hash) == redirect_ps) {
            static VideoCore::UniqueImage scratch{instance.GetDevice(), instance.GetAllocator()};
            static vk::UniqueImageView scratch_view;
            if (!scratch_view) {
                scratch.Create(vk::ImageCreateInfo{
                    .imageType = vk::ImageType::e2D,
                    .format = vk::Format::eR8G8B8A8Unorm,
                    .extent = {1920, 1080, 1},
                    .mipLevels = 1,
                    .arrayLayers = 1,
                    .samples = vk::SampleCountFlagBits::e1,
                    .tiling = vk::ImageTiling::eOptimal,
                    .usage = vk::ImageUsageFlagBits::eColorAttachment |
                             vk::ImageUsageFlagBits::eTransferDst,
                    .initialLayout = vk::ImageLayout::eUndefined,
                });
                scratch_view = Check(instance.GetDevice().createImageViewUnique(vk::ImageViewCreateInfo{
                    .image = scratch.image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk::Format::eR8G8B8A8Unorm,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                }));
                scheduler.EndRendering();
                scheduler.Record([image = vk::Image{scratch.image}](vk::CommandBuffer cmdbuf) {
                    const vk::ImageMemoryBarrier2 barrier = {
                        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                        .oldLayout = vk::ImageLayout::eUndefined,
                        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                        .image = image,
                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                    };
                    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                               .pImageMemoryBarriers = &barrier});
                });
            }
            state.color_attachments[0].image_view = *scratch_view;
            state.color_attachments[0].image_layout = vk::ImageLayout::eColorAttachmentOptimal;
            state.width = 1920;
            state.height = 1080;
        }
    }
    // Read the pixel shader tracing filter once.
    static const char* const trace = std::getenv("BB_TRACE_SHADER");
    if (trace) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        static std::atomic<u32> traced_rp{0};
        if (ps && u32(ps->pgm_hash) == u32(std::strtoul(trace, nullptr, 16)) &&
            traced_rp++ < 6) {
            std::printf("Trace %08x render pass %ux%u layers %u colors %u%s\n", u32(ps->pgm_hash),
                        state.width, state.height, state.num_layers, state.num_color_attachments,
                        scheduler.WillBeginRendering(state) ? " (new)" : " (continued)");
            {
                const auto& d = scheduler.GetDynamicState();
                std::printf("Trace %08x dynamic depth %d/%d op %d bounds %d %.2f-%.2f bias %d "
                            "stencil %d ref %u/%u wmask %x/%x cmask %x/%x restart %d discard %d "
                            "cull %u front %d cwm %x line %.1f feedback %d\n",
                            u32(ps->pgm_hash), d.depth_test_enabled, d.depth_write_enabled,
                            int(d.depth_compare_op), d.depth_bounds_test_enabled,
                            d.depth_bounds_min, d.depth_bounds_max, d.depth_bias_enabled,
                            d.stencil_test_enabled, d.stencil_front_reference,
                            d.stencil_back_reference, d.stencil_front_write_mask,
                            d.stencil_back_write_mask, d.stencil_front_compare_mask,
                            d.stencil_back_compare_mask, d.primitive_restart_enable,
                            d.rasterizer_discard_enable, u32(d.cull_mode), int(d.front_face),
                            d.color_write_masks.empty() ? 0u : u32(d.color_write_masks[0]),
                            d.line_width, d.feedback_loop_enabled);
            }
            for (const auto& w : set_writes) {
                std::printf("Trace %08x   write binding %u type %s count %u", u32(ps->pgm_hash),
                            w.dstBinding, vk::to_string(w.descriptorType).c_str(),
                            w.descriptorCount);
                if (w.pBufferInfo) {
                    std::printf(" buffer %p offset 0x%llx range 0x%llx",
                                static_cast<void*>(static_cast<VkBuffer>(w.pBufferInfo->buffer)),
                                static_cast<unsigned long long>(w.pBufferInfo->offset),
                                static_cast<unsigned long long>(w.pBufferInfo->range));
                }
                if (w.pImageInfo) {
                    std::printf(" view %p sampler %p layout %s",
                                static_cast<void*>(static_cast<VkImageView>(w.pImageInfo->imageView)),
                                static_cast<void*>(static_cast<VkSampler>(w.pImageInfo->sampler)),
                                vk::to_string(w.pImageInfo->imageLayout).c_str());
                }
                std::printf("\n");
            }
            const auto& key = pipeline->GetGraphicsKey();
            const auto* bytes = reinterpret_cast<const u8*>(&key);
            std::printf("Trace %08x key", u32(ps->pgm_hash));
            for (size_t b = sizeof(key.stage_hashes); b < sizeof(key); ++b) {
                std::printf("%s%02x", (b - sizeof(key.stage_hashes)) % 16 ? "" : " ", bytes[b]);
            }
            std::printf("\n");
            for (u32 c = 0; c < state.num_color_attachments; ++c) {
                const auto& a = state.color_attachments[c];
                std::printf("Trace %08x   color %u view %p layout %s clear %u", u32(ps->pgm_hash),
                            c, static_cast<void*>(static_cast<VkImageView>(a.image_view)),
                            vk::to_string(a.image_layout).c_str(), a.is_clear);
                if (cb_descs[c].first) {
                    const auto& image = texture_cache.GetImage(cb_descs[c].first);
                    std::printf(" image %ux%u %s guest 0x%llx", image.info.size.width,
                                image.info.size.height,
                                vk::to_string(image.info.pixel_format).c_str(),
                                static_cast<unsigned long long>(image.info.guest_address));
                }
                std::printf("\n");
            }
            const auto& ds = scheduler.GetDynamicState();
            if (!ds.viewports.empty()) {
                const auto& v = ds.viewports[0];
                std::printf("Trace %08x   viewport %.1f,%.1f %.1fx%.1f scissor %d,%d %ux%u\n",
                            u32(ps->pgm_hash), v.x, v.y, v.width, v.height,
                            ds.scissors.empty() ? 0 : ds.scissors[0].offset.x,
                            ds.scissors.empty() ? 0 : ds.scissors[0].offset.y,
                            ds.scissors.empty() ? 0u : ds.scissors[0].extent.width,
                            ds.scissors.empty() ? 0u : ds.scissors[0].extent.height);
            }
        }
    }
    BeginGuestRendering(pipeline, state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    u32 num_indices = regs.num_indices;
    // g2-arm64 experiment (BB_RECT_TRIM=1): rect lists are patches of 3 control points; the
    // vertices past the last whole patch are dropped here instead of by the driver.
    static const bool rect_trim = std::getenv("BB_RECT_TRIM") != nullptr;
    if (rect_trim && !is_indexed && regs.primitive_type == AmdGpu::PrimitiveType::RectList) {
        num_indices -= num_indices % 3;
    }
    const u32 num_instances = regs.num_instances.NumInstances();
    const u32 first_vertex = vertex_offset;
    const u32 first_instance = instance_offset;
    const void* checkpoint = nullptr;
    if (g_gpu_checkpoints || Trail::Active(scheduler)) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const auto* depth = db_desc.first && pipeline->GetGraphicsKey().num_color_attachments == 0
                                ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        const bool d16 = depth && depth->pixel_format == vk::Format::eD16Unorm;
        const bool atlas = d16 && depth->size.width == 4096 && depth->size.height == 4096;
        const u32 extent = d16 ? (u32(state.width) << 16) | state.height : 0;
        const u32 ops = u32(state.depth_stencil_attachment.depth_clear) |
                        (u32(state.depth_store_op == vk::AttachmentStoreOp::eStore) << 1);
        const u64 stride_bytes = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2 : 4;
        const u64 indices = atlas && is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * stride_bytes : 0;
        static thread_local Trail::DepthCase detail;
        const bool inspect = d16 && !atlas && (!ps || !ps->pgm_hash) && num_indices == 4 &&
                             regs.num_indices == 4 && Trail::Active(scheduler);
        if (inspect) {
            const auto& ds = scheduler.GetDynamicState();
            const auto rect = ds.scissors.empty() ? vk::Rect2D{} : ds.scissors.front();
            detail.image = depth->guest_address;
            detail.bytes = depth->guest_size;
            detail.layers = state.num_layers;
            detail.x = rect.offset.x;
            detail.y = rect.offset.y;
            detail.w = rect.extent.width;
            detail.h = rect.extent.height;
            detail.first = first_vertex;
            detail.flags = u32(is_indexed) | (u32(ds.depth_test_enabled) << 1) |
                           (u32(ds.depth_write_enabled) << 2) | (u32(ds.depth_compare_op) << 3) |
                           (u32(ds.depth_bias_enabled) << 6) | (u32(ds.scissors.size()) << 8);
            detail.epoch = runtime.TraceAccessEpoch();
            detail.mesh = Trail::inputs;
            detail.descriptors = Trail::direct_resources;
        }
        checkpoint = NoteCheckpoint(atlas ? "atlas-direct" : "draw", vs_info.pgm_hash,
                                    ps ? ps->pgm_hash : 0, num_indices, num_instances, 0, 0,
                                    atlas ? depth->guest_address : 0, atlas ? depth->guest_size : 0,
                                    indices, atlas && is_indexed ? num_indices * stride_bytes : 0, extent, ops,
                                    atlas && Trail::collecting_inputs ? &Trail::inputs : nullptr,
                                    inspect ? &detail : nullptr);
    }
    // g2-arm64 experiment: BB_NO_FRAGMENTS_PS=<hash>: draws with that pixel shader get an empty
    // scissor (the geometry stages run, no fragment does).
    static const u32 no_fragments_ps = [] {
        const char* env = std::getenv("BB_NO_FRAGMENTS_PS");
        return env ? u32(std::strtoul(env, nullptr, 16)) : 0u;
    }();
    // BB_NO_DRAW_PS=<hash>: everything of the draw is recorded but the draw command itself.
    static const u32 no_draw_ps = [] {
        const char* env = std::getenv("BB_NO_DRAW_PS");
        return env ? u32(std::strtoul(env, nullptr, 16)) : 0u;
    }();
    const auto* draw_ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const bool no_fragments = no_fragments_ps && draw_ps && u32(draw_ps->pgm_hash) == no_fragments_ps;
    const bool no_draw = no_draw_ps && draw_ps && u32(draw_ps->pgm_hash) == no_draw_ps;
    const u32 masked_views = no_fragments ?
        static_cast<u32>(scheduler.GetDynamicState().viewports.size()) : 0u;
    const vk::Pipeline handle = pipeline->Handle();
    const bool bind_graphics = ShouldBindEldenGraphics(handle);
    scheduler.RecordGuest([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        if (bind_graphics) {
            BindEldenGraphicsProfiled(cmdbuf, handle);
        }
        if (masked_views) {
            EldenShadow::MaskViewports<vk::Rect2D, AmdGpu::NUM_VIEWPORTS>(cmdbuf, masked_views);
        }
        if (no_draw) {
            return;
        }
        if (is_indexed) {
            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex), first_instance);
        } else {
            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
        }
    });
    if (!no_draw) PublishDrawReads();
    else draw_reads.clear();
    if (no_fragments) {
        scheduler.GetDynamicState().dirty_state.scissors = true;
    }
    SyncCheckpoint(scheduler);
    if (upscaler->Enabled() && cb_descs[0].first) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        upscaler->OnDrawRecorded(ps ? ps->pgm_hash : 0, cb_descs[0].first);
    }
    // bbport: the camera of the game's velocity pass (BB_VELOCITY_PS, Uncharted): its constant
    // buffer, as this draw reads it, for the upscaler's and frame generation's motion vectors.
    if (camera_motion->VelocityMode()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        if (ps && camera_motion->IsVelocityShader(ps->pgm_hash) && !ps->buffers.empty() &&
            !ps->buffers[0].IsSpecial()) {
            const PreparedStage* prepared_stage = nullptr;
            for (u32 i = 0; draw_prepared && i < draw_prepared->num_stages; ++i) {
                const auto& candidate = draw_prepared->stages[i];
                if (&candidate.program->info == ps && candidate.num_buffers == ps->buffers.size()) {
                    prepared_stage = &candidate;
                }
            }
            const auto sharp = prepared_stage ? prepared_stage->buffer_sharps[0]
                                              : ps->buffers[0].GetSharp(*ps);
            const u32 bytes = sharp.GetSize();
            if (sharp.base_address && bytes >= 64 * sizeof(float) &&
                memory->IsValidGpuMapping(sharp.base_address, bytes)) {
                camera_motion->OnVelocityConstants(
                    reinterpret_cast<const float*>(sharp.base_address), bytes / sizeof(float));
            }
        }
    }
    if (FrameCapture::Active()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        FrameCapture::Draw(vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices, num_instances);
        if (const auto& bc = regs.blend_control[0]; bc.enable && regs.color_buffers[0]) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  blend ps %08x idx %u: src %u dst %u func %u z %u%u",
                          u32(ps ? ps->pgm_hash : 0), num_indices, u32(bc.color_src_factor),
                          u32(bc.color_dst_factor), u32(bc.color_func),
                          u32(regs.depth_control.depth_enable),
                          u32(regs.depth_control.depth_write_enable));
            FrameCapture::Note(note);
        }
    }
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    // bbport: like direct draws, handed to the recording thread after the pipeline selection
    // (else the GPU thread waited here for a whole frame of queued draws).
    const bool pipelined = UseDrawPipe() && FilterDrawPasses() &&
                           !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        return;
    }
    const IndirectDraw indirect = {arg_address + offset, count_address, stride, max_count};
    if (pipelined) {
        PostDraw(pipeline, nullptr, is_indexed, 0, nullptr, &indirect);
        return;
    }
    DrawIndirectRecord(pipeline, is_indexed, indirect);
}

void Rasterizer::DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                                    const IndirectDraw& indirect) {
    SCOPE_EXIT { if (instance_trace.output) instance_trace = {}; };
    if (scheduler.versions.count) scheduler.EndRendering(BbStats::RenderBreak::Barrier);
    if (instance_trace.output) {
        instance_trace.indirect = true;
        instance_trace.args = instance_trace.Hits(indirect.args,u64(indirect.stride)*indirect.max_count) ||
                              (indirect.count && instance_trace.Hits(indirect.count,4));
    }
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    if (HandleEldenEffects(pipeline)) {
        return;
    }
    const VAddr count_address = indirect.count;
    const u32 stride = indirect.stride;
    const u32 max_count = indirect.max_count;

    // Indirect arguments may be GPU-written: leave these draws on camera fallback.
    motion_draw = false;
    motion_geometry = 0;
    PrepareRenderState(pipeline);
    CountEldenDrawWork(pipeline);
    if (upscaler->Enabled() && std::popcount(pipeline->GetGraphicsKey().mrt_mask) == 1) {
        const auto& viewport = Regs().viewports[0];
        upscaler->OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                         cb_descs[0].first, db_desc.first,
                         UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2));
    }
    const auto adjacent_before = runtime.ShaderAdjacentQueries();
    if (!BindResources(pipeline)) {
        return;
    }
    auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(indirect.args, stride * max_count, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
    }

    // One opportunity per draw. A state change may still close the pass.
    if (BbStats::Enabled() && BbSettings::Get().elden_ring) {
        Er210::stats.ProbeDraw(scheduler.IsRendering(),
            needs_barrier || needs_image_barrier || runtime.HasImageBarriers(),
            runtime.ShaderAdjacentQueries() != adjacent_before, pipeline->IsEldenGbuffer());
    }
    if (needs_barrier || needs_image_barrier || runtime.HasImageBarriers()) {
        runtime.FlushBarriers(needs_barrier || fault_process_pending);
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    push_data.xscale *= target_scale[0];
    push_data.xoffset *= target_scale[0];
    push_data.yscale *= target_scale[1];
    push_data.yoffset *= target_scale[1];
    pipeline->BindResources(set_writes, push_data, &scalar_writes);
    draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth()) {
        draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed);
    BeginGuestRendering(pipeline, state);

    ASSERT(stride == (is_indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand)));
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const vk::Buffer counts = count_address != 0 ? count_buffer->Handle() : vk::Buffer{};
    const u64 counts_offset = count_address != 0 ? count_offset : 0;
    const void* checkpoint = nullptr;
    if (g_gpu_checkpoints || Trail::Active(scheduler)) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const auto* depth = db_desc.first && pipeline->GetGraphicsKey().num_color_attachments == 0
                                ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        const bool d16 = depth && depth->pixel_format == vk::Format::eD16Unorm;
        const bool atlas = d16 && depth->size.width == 4096 && depth->size.height == 4096;
        const u32 extent = d16 ? (u32(state.width) << 16) | state.height : 0;
        const u32 ops = u32(state.depth_stencil_attachment.depth_clear) |
                        (u32(state.depth_store_op == vk::AttachmentStoreOp::eStore) << 1);
        const char* kind = atlas ? (is_indexed ? "atlas-indexed" : "atlas-indirect")
                                 : (is_indexed ? "indexed indirect draw" : "indirect draw");
        checkpoint = NoteCheckpoint(kind,
                                    pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                                    ps ? ps->pgm_hash : 0, max_count, stride,
                                    count_address != 0, indirect.args, atlas ? depth->guest_address : 0,
                                    atlas ? depth->guest_size : 0, 0, 0, extent, ops,
                                    atlas && Trail::collecting_inputs ? &Trail::inputs : nullptr);
    }
    const vk::Pipeline handle = pipeline->Handle();
    const bool bind_graphics = ShouldBindEldenGraphics(handle);
    scheduler.RecordGuest([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        if (bind_graphics) {
            BindEldenGraphicsProfiled(cmdbuf, handle);
        }
        if (is_indexed) {
            if (counts) {
                cmdbuf.drawIndexedIndirectCount(args, args_offset, counts, counts_offset, max_count,
                                                stride);
            } else {
                cmdbuf.drawIndexedIndirect(args, args_offset, max_count, stride);
            }
        } else if (counts) {
            cmdbuf.drawIndirectCount(args, args_offset, counts, counts_offset, max_count, stride);
        } else {
            cmdbuf.drawIndirect(args, args_offset, max_count, stride);
        }
    });
    // Retain the indirect reads after any pre-draw flush. A later upload
    // or shader write must wait for command fetch, including its count word.
    if (BbSettings::Get().elden_ring) {
        constexpr auto stage = vk::PipelineStageFlagBits2::eDrawIndirect;
        runtime.InputRead(buffer, base, u64(stride) * max_count, stage);
        if (count_address != 0) runtime.InputRead(count_buffer, count_offset, 4, stage);
    }
    PublishDrawReads();
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
    SyncCheckpoint(scheduler);
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    BbStats::dispatches.fetch_add(1, std::memory_order_relaxed);
    // bbport: like draws, handed to the draw recording thread after the pipeline selection.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedDispatch);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline(true);
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
        // The copy shader can advertise a multi-gigabyte destination even for a few
        // groups. Stage A would register that whole pending write before the bound
        // is calculated, poisoning later ring eligibility. Resolve it in command
        // order with the real parameter data, not an optimistic queued snapshot.
        if (BbSettings::Get().elden_ring && cs.pgm_hash == EldenCopy::ShaderHash) {
            if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing) &&
                !upscaler->Enabled() && !g_gpu_checkpoints && !SkipShader(cs.pgm_hash) &&
                TryQueueEldenScatterCopy(cs, CsRegs(), *this)) {
                return;
            }
            DrainDrawPipe();
            DispatchRecord(pipeline);
            return;
        }
        if (!IsGuestMemoryShaderHLE(cs.pgm_hash) ||
            PipelineGuestMemoryShaderHLE(cs, CsRegs(), *this)) {
            PostDraw(pipeline, nullptr, false, 0, &CsRegs());
            return;
        }
    }
    DrainDrawPipe();
    DispatchRecord(pipeline);
}

void Rasterizer::DispatchRecord(const ComputePipeline* pipeline) {
    if (auto* profiler = GpuProfiler::Get()) profiler->CountDispatch();
    instance_trace = {};
    // g2-arm64: the skinning batch: other dispatches record it first, its own join it.
    const bool skin_job = skin_batch && IsSkinBatchShader(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    if (skin_batch && !skin_job) {
        FlushSkinBatch(0, pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    }
    FrameCapture::Poll();
    gbuffer_draw = false;

    scheduler.PopPendingOperations();

    const auto& cs_program = CsRegs();

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (SkipShader(cs.pgm_hash)) {
        return;
    }
    const bool d322 = cs.pgm_hash == 0xd32275e0ULL && BbSettings::Get().elden_ring;
    const bool shape45 = d322 && cs_program.dim_x == 45 && cs_program.dim_y == 1 &&
                         cs_program.dim_z == 1;
    static const bool trace_delivery=EldenCandidate::Standalone("BB_ELDEN_EMPTY239");
    if (d322 && !shape45 && (BbStats::Enabled() || trace_delivery)) scheduler.TraceProducer();
    // After the resource binding: its transfers (image uploads, downloads) mark themselves.
    const auto mark = [&] {
        if (auto* profiler = GpuProfiler::Get()) {
            // One key per shape for this shader. The first dispatch is usually
            // NOT the size of the repeated 45-group work between passes.
            if (d322) {
                profiler->Mark(shape45 ? 0xe2160000d32275e0ULL : 0xe2160001d32275e0ULL, [&] {
                    return shape45 ? "dispatch cs 00000000d32275e0 (45x1x1 groups)" :
                                   "dispatch cs 00000000d32275e0 (other shapes)";
                });
                return;
            }
            profiler->Mark(cs.pgm_hash ^ 0xD15Aull, [&] {
                return fmt::format("dispatch cs {:016x} ({}x{}x{} groups)", cs.pgm_hash,
                                   cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
            });
        }
    };
    if (upscaler->Enabled()) {
        upscaler->OnDispatch(cs.pgm_hash);
    }
    if (ExecuteShaderHLE(cs, Regs(), cs_program, *this)) {
        return;
    }
    // bbport diagnosis: BB_TRACE_CS=<hash>: that compute shader's buffers (first 200 dispatches),
    // with the buffer cache's view of them before binding.
    static const u64 trace_cs = [] {
        const char* env = std::getenv("BB_TRACE_CS");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (trace_cs && u32(cs.pgm_hash) == u32(trace_cs)) {
        static std::atomic<u32> traced{0};
        if (traced.load() == 0) {
            std::printf("Trace cs %08x: workgroup %ux%ux%u, LDS %u bytes, subgroup %u; lane id %d, "
                        "shuffle %d, ballot %d, quad %d, readconst %d, dma %d\n",
                        u32(cs.pgm_hash), cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                        cs_program.num_thread_z.full, cs_program.SharedMemSize(),
                        instance.SubgroupSize(), int(cs.uses_lane_id), int(cs.uses_group_shuffle),
                        int(cs.uses_group_ballot), int(cs.uses_group_quad), int(cs.has_readconst),
                        int(cs.uses_dma));
        }
        if (traced.fetch_add(1) < 200) {
            for (u32 i = 0; i < cs.buffers.size(); ++i) {
                const auto& desc = cs.buffers[i];
                if (desc.IsSpecial()) continue;
                const auto sharp = desc.GetSharp(cs);
                std::printf("Trace cs %08x buffer %u: %#llx size %u stride %u written %d gpu %d "
                            "cpu %d\n",
                            u32(cs.pgm_hash), i,
                            static_cast<unsigned long long>(sharp.base_address),
                            u32(sharp.GetSize()), u32(sharp.GetStride()), int(desc.is_written),
                            int(buffer_cache.IsRegionGpuModified(sharp.base_address,
                                                                 sharp.GetSize())),
                            int(buffer_cache.IsRegionCpuModified(sharp.base_address,
                                                                 sharp.GetSize())));
            }
        }
    }

    const bool capture_buffers = Trail::Active(scheduler);
    if (capture_buffers) ComputeTrace::current = {};
    bool skin_bound = false;
    if (skin_job && AddSkinJob(pipeline, cs_program, skin_bound)) {
        return;
    }
    if (!skin_bound && !BindResources(pipeline, true)) {
        return;
    }
    if (StaleCheckEnabled()) {
        VAddr slot = ~VAddr{0};
        u64 slot_size = 0;
        u32 slot_stride = 0;
        for (const auto& desc : cs.buffers) {
            if (!desc.IsSpecial() && desc.is_written) {
                const auto sharp = desc.GetSharp(cs);
                if (sharp.base_address < slot) {
                    slot = sharp.base_address;
                    slot_size = sharp.GetSize();
                    slot_stride = sharp.GetStride();
                }
            }
        }
        if (slot_size) {
            VAddr input = 0;
            for (const auto& desc : cs.buffers) {
                if (!desc.IsSpecial() && !desc.is_written) {
                    input = desc.GetSharp(cs).base_address;
                    break;
                }
            }
            NoteComputeSlot(slot, slot_size, slot_stride, u32(cs.pgm_hash), input);
        }
    }
    // bbport diagnosis: BB_CS_BONE_CHECK=<cs hash>: that compute shader's small read-only
    // buffers of 3x4 matrices (multiples of 48 bytes up to 64 KiB) with values no transform has
    // (NaN, infinity, beyond 1e5) or all-zero matrices, in guest memory at the dispatch.
    static const u64 cs_bone_check = [] {
        const char* env = std::getenv("BB_CS_BONE_CHECK");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (cs_bone_check && u32(cs.pgm_hash) == u32(cs_bone_check)) {
        static u64 checked = 0, reports = 0;
        for (u32 b = 0; b < cs.buffers.size(); ++b) {
            const auto& desc = cs.buffers[b];
            if (desc.IsSpecial() || desc.is_written) continue;
            const auto sharp = desc.GetSharp(cs);
            const u32 size = sharp.GetSize();
            const VAddr address = sharp.base_address;
            if (size < 48 || size > 65536 || size % 48 || !memory->IsValidGpuMapping(address, 0) ||
                memory->ClampRangeSize(address, size) != size) {
                continue;
            }
            ++checked;
            const auto* f = reinterpret_cast<const float*>(address);
            u32 bad = 0, zero_matrices = 0;
            for (u32 i = 0; i < size / 4; ++i) {
                bad += !(std::fabs(f[i]) < 1e5f);
            }
            for (u32 m = 0; m < size / 48; ++m) {
                bool zero = true;
                for (u32 i = 0; i < 12 && zero; ++i) zero = f[m * 12 + i] == 0.0f;
                zero_matrices += zero;
            }
            if ((bad || zero_matrices) && reports++ < 300) {
                std::string where;
                for (u32 m = 0, listed = 0; m < size / 48 && listed < 6; ++m) {
                    for (u32 i = 0; i < 12; ++i) {
                        if (!(std::fabs(f[m * 12 + i]) < 1e5f)) {
                            where += fmt::format(" m{}[{}]={:g}", m, i, f[m * 12 + i]);
                            ++listed;
                            break;
                        }
                    }
                }
                std::printf("CS bone check: frame %llu buffer %u at %#llx (%u bytes): %u bad floats, "
                            "%u of %u matrices zero, gpu modified %d (%llu checked):%s\n",
                            static_cast<unsigned long long>(BbStats::gpu_frames.load()), b,
                            static_cast<unsigned long long>(address), size, bad, zero_matrices,
                            size / 48, int(buffer_cache.IsRegionGpuModified(address, size)),
                            static_cast<unsigned long long>(checked), where.c_str());
            }
            // With BB_STALE_CHECK (flip-delimited frames): each instance's matrices against the
            // previous frame (instance = mesh, the first input buffer, and its ordinal in the
            // frame). One matrix jumping while the others barely move is printed.
            if (!StaleCheckEnabled() || cs.buffers.empty()) {
                continue;
            }
            static std::unordered_map<u64, std::vector<float>> previous;
            static std::unordered_map<VAddr, u32> ordinals;
            static u64 ordinals_frame = ~0ull, jumps = 0;
            const u64 frame = Stale().frames;
            if (frame != ordinals_frame) {
                ordinals.clear();
                ordinals_frame = frame;
            }
            const VAddr mesh = cs.buffers[0].GetSharp(cs).base_address;
            const u64 key = (mesh << 8) ^ ordinals[mesh]++;
            auto& last = previous[key];
            const u32 matrices = size / 48;
            if (last.size() == size / 4) {
                float largest = 0.0f, typical = 0.0f;
                u32 largest_at = 0;
                for (u32 m = 0; m < matrices; ++m) {
                    float diff = 0.0f;
                    for (u32 i = 0; i < 12; ++i) {
                        diff = std::max(diff, std::fabs(f[m * 12 + i] - last[m * 12 + i]));
                    }
                    if (diff > largest) {
                        largest = diff;
                        largest_at = m;
                    }
                    typical += diff / matrices;
                }
                if (largest > 1.0f && largest > 8.0f * typical && jumps++ < 300) {
                    std::printf("CS bone jump: frame %llu mesh %#llx instance %u matrix %u of %u "
                                "moved %.2f (others %.3f on average) at %#llx\n",
                                static_cast<unsigned long long>(frame),
                                static_cast<unsigned long long>(mesh), ordinals[mesh] - 1,
                                largest_at, matrices, largest, typical,
                                static_cast<unsigned long long>(address));
                }
            }
            last.assign(f, f + size / 4);
        }
    }

    // g2-arm64 diagnosis: BB_CS_BARRIER_STATS=1 counts, per compute shader, the dispatches that
    // needed a barrier before them; BB_CS_NO_BARRIER=<hash,...> skips that barrier for these
    // shaders when it is a memory barrier only (an experiment: unsafe if they really depend).
    static const bool barrier_stats = std::getenv("BB_CS_BARRIER_STATS") != nullptr;
    static const std::vector<u64> no_barrier = [] {
        std::vector<u64> hashes;
        if (const char* env = std::getenv("BB_CS_NO_BARRIER")) {
            for (const char* q = env; *q;) {
                char* end;
                hashes.push_back(std::strtoull(q, &end, 16));
                q = *end == ',' ? end + 1 : end;
                if (end == q && *q) {
                    break;
                }
            }
        }
        return hashes;
    }();
    if (barrier_stats) {
        static std::mutex stats_mutex;
        static std::unordered_map<u64, std::pair<u64, u64>> stats;
        static u64 total = 0;
        std::scoped_lock lock{stats_mutex};
        auto& entry = stats[cs.pgm_hash];
        ++entry.first;
        entry.second += needs_barrier || needs_image_barrier;
        if (++total % 20000 == 0) {
            std::vector<std::pair<u64, std::pair<u64, u64>>> top(stats.begin(), stats.end());
            std::sort(top.begin(), top.end(),
                      [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
            std::printf("CS barriers over %llu dispatches:", static_cast<unsigned long long>(total));
            for (size_t i = 0; i < top.size() && i < 8; ++i) {
                std::printf(" %08llx %llu/%llu", static_cast<unsigned long long>(top[i].first),
                            static_cast<unsigned long long>(top[i].second.second),
                            static_cast<unsigned long long>(top[i].second.first));
            }
            std::printf("\n");
            stats.clear();
        }
    }
    // Startup exhausts the generic trace long before gameplay. Count every
    // shape separately, without extra memory probes or guest addresses.
    struct CopyShapeStats {
        u64 all{}, target{}, source{}, destination{}, both{}, dependency{}, image{}, scoped{};
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    };
    static thread_local CopyShapeStats shape_stats;
    const bool profile_shape = d322 && BbStats::Enabled();
    const bool try_version = shape45 && (EldenCandidate::Graphics() ||
        (EldenCandidate::Instance239() && !Er210::GeometryReplay()));
    bool version_shape = false;
    const bool trace_open = profile_shape && scheduler.IsRendering();
    bool compatible_pair = false;
    if (shape45 && cs.buffers.size() == 2 && !cs.buffers[0].IsSpecial() &&
        !cs.buffers[1].IsSpecial() && cs.buffers[0].is_written != cs.buffers[1].is_written) {
        const unsigned dst = cs.buffers[0].is_written ? 0u : 1u;
        const auto src_buf = cs.buffers[1-dst].GetSharp(cs);
        const auto dst_buf = cs.buffers[dst].GetSharp(cs);
        const bool src_ok = src_buf.GetSize() == 11520 && src_buf.GetStride() == 4;
        const bool dst_ok = dst_buf.GetSize() == 11520 && dst_buf.GetStride() == 4;
        compatible_pair = src_ok && dst_ok && src_buf.base_address && dst_buf.base_address &&
            (src_buf.base_address + 11520 <= dst_buf.base_address ||
             dst_buf.base_address + 11520 <= src_buf.base_address);
        if ((try_version || (profile_shape && EldenCandidate::Enabled())) && compatible_pair) {
            const auto ud = cs.UserData();
            const auto linear = [](u32 word) {
                const auto fmt = word & 0xc087f007u;
                return fmt == 0x24004u || fmt == 0x25004u;
            };
            const bool typed = dst == 1 && cs.buffers[0].is_formatted && cs.buffers[1].is_formatted &&
                ud.size() >= 8 && linear(ud[3]) && linear(ud[7]) && !((ud[3]^ud[7]) & 0x7f000u) &&
                !src_buf.swizzle_enable && !dst_buf.swizzle_enable && !src_buf.cache_swizzle &&
                !dst_buf.cache_swizzle && !src_buf.add_tid_enable && !dst_buf.add_tid_enable &&
                !std::memcmp(&src_buf,ud.data(),16) && !std::memcmp(&dst_buf,ud.data()+4,16);
            const bool separate = buffer_infos.size()==2 && buffer_infos[0].buffer!=buffer_infos[1].buffer &&
                buffer_infos[0].range==11520 && buffer_infos[1].range==11520 &&
                !push_data.buf_offsets[0] && !push_data.buf_offsets[1];
            const bool snapshot = separate && (buffer_infos[0].buffer==buffer_cache.GetStreamBuffer().Handle() ||
                (constant_ring && buffer_infos[0].buffer==constant_ring->Handle()));
            instance_trace.output = dst_buf.base_address;
            instance_trace.open = trace_open;
            instance_trace.tick = scheduler.CurrentTick();
            const auto shape=EldenInstance::Shape{
                src_buf.base_address, dst_buf.base_address, src_buf.GetSize(), dst_buf.GetSize(),
                cs_program.dim_x, cs_program.dim_y, cs_program.dim_z, cs_program.num_thread_x.full,
                push_data.ud_regs[0], typed, snapshot, separate};
            instance_trace.eligible_shape = shape.Valid() &&
                cs_program.num_thread_y.full==1 && cs_program.num_thread_z.full==1 &&
                !cs_program.start_x && !cs_program.start_y && !cs_program.start_z &&
                !needs_image_barrier && !runtime.HasImageBarriers() && !fault_process_pending && !cs.uses_dma &&
                !cs.translation_failed && cs.images.empty();
            version_shape = instance_trace.eligible_shape && EldenInstance::Accept(
                shape, true, scheduler.IsRendering(), needs_barrier,
                bound_buffers.size()==1 && bound_buffers.front().is_written,
                separate && scheduler.versions.Same(buffer_infos[1],scheduler.CurrentTick()));
        }
        if (profile_shape) {
            shape_stats.source += src_ok;
            shape_stats.destination += dst_ok;
            shape_stats.both += compatible_pair;
        }
    }
    if (try_version) {
        auto& pending = scheduler.versions;
        ++pending.tested;
        const auto eligible = [&] {
            if (!version_shape || pending.count>=pending.entries.size() ||
                !scheduler.IsRecordingDeferred() || !TrackEldenInputs() ||
                !pipeline->HasPushDescriptors() || !bound_images.empty() || trace_cs ||
                !scheduler.IsRendering() || !cs.samplers.empty() || set_writes.size()!=2 ||
                FrameCapture::Active() || Trail::Active(scheduler) || g_gpu_checkpoints ||
                EmulatorSettings.IsPatchShaders() || Shader::Backend::SPIRV::IsForcedShader(cs.pgm_hash) ||
                (cs.cs_split_safe && PipelineCache::CsSplitRequest(cs.pgm_hash,cs_program)!=1))
                return false;
            static const bool debug = std::getenv("BB_FULL_BARRIER") || std::getenv("BB_CS_NO_BARRIER") ||
                                      std::getenv("BB_FORCE_VB_UPLOAD") || std::getenv("BB_TRACE_VB");
            if (debug || cs_program.settings.num_user_regs!=8 || !(cs_program.settings.tgid_enable&1))
                return false;
            for (unsigned i=0;i<2;i++) {
                const auto& w=set_writes[i];
                if (w.descriptorType!=vk::DescriptorType::eStorageBuffer || w.dstBinding!=i ||
                    w.dstArrayElement || w.descriptorCount!=1 || w.pNext || !w.pBufferInfo ||
                    *w.pBufferInfo!=buffer_infos[i] || cs.buffers[i].GetSharp(cs).num_records!=2880)
                    return false;
            }
            const auto& dst=bound_buffers.front();
            if (dst.size!=11520 || !dst.buffer || dst.buffer->Handle()!=buffer_infos[1].buffer ||
                dst.offset!=buffer_infos[1].offset) return false;
            const auto code=AmdGpu::GetParams(cs_program).code;
            if (code.size()!=13 || XXH3_64bits(code.data(),code.size_bytes())!=0x1e6ae314b47784b1ULL)
                return false;
            return runtime.CanVersionInput(dst.buffer,dst.offset,dst.size) && scheduler.IsRendering() &&
                   pending.Same(buffer_infos[1],scheduler.CurrentTick());
        };
        if (eligible()) {
            auto& job=pending.entries[pending.count++];
            job.pipeline=pipeline->Handle();
            job.layout=pipeline->GetLayout();
            job.source=buffer_infos[0];
            job.destination=buffer_infos[1];
            job.tick=scheduler.CurrentTick();
            static_assert(sizeof(push_data)==sizeof(job.constants));
            std::memcpy(job.constants.data(),&push_data,sizeof(push_data));
            ++pending.queued;
            // The cache already reserved the write. Pending versions guard
            // reads until publication. Do not report a completed shader store.
            bound_buffers.clear();
            num_checkpoint_buffers=0;
            needs_barrier=false;
            DebugState.IncDispatch();
            scheduler.KickRecording();
            return;
        }
    }
    if (scheduler.versions.count) scheduler.EndRendering(BbStats::RenderBreak::Barrier);
    if (profile_shape && shape45) {
        ++shape_stats.target;
        shape_stats.dependency += needs_barrier;
        shape_stats.image += needs_image_barrier || runtime.HasImageBarriers();
    }
    if (needs_image_barrier || runtime.HasImageBarriers() ||
        (needs_barrier &&
         std::find(no_barrier.begin(), no_barrier.end(), u64(u32(cs.pgm_hash))) ==
             no_barrier.end())) {
        static const bool scope_inputs = Er210::Enabled("BB_ELDEN_INPUT216");
        const auto scoped = [&] {
            if (!scope_inputs || !EldenPair::Use() || !BbSettings::Get().elden_ring || !needs_barrier ||
                needs_image_barrier || runtime.HasImageBarriers() || fault_process_pending ||
                !compatible_pair || cs.uses_dma || cs.translation_failed ||
                !cs.images.empty() ||
                !bound_images.empty() || FrameCapture::Active() || Trail::Active(scheduler) ||
                g_gpu_checkpoints) return false;
            const BoundBuffer* output = nullptr;
            for (const auto& b : bound_buffers) {
                if (!b.is_written) continue;
                if (output || b.size != 11520) return false;
                output = &b;
            }
            return output && runtime.OrderInputBeforeCompute(output->buffer, output->offset,
                                                            output->size);
        };
        if (!scoped()) runtime.FlushBarriers(needs_barrier || fault_process_pending);
        else if (profile_shape) ++shape_stats.scoped;
    }
    if (profile_shape && (++shape_stats.all & 127u) == 0) {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - shape_stats.start).count();
        if (elapsed >= 5.) {
            auto& t = shape_stats;
            std::printf("ER216 d32275e0 seconds=%.3f all=%llu shape45=%llu src11520=%llu "
                        "dst11520=%llu disjointPairs=%llu bufferHazards=%llu imageHazards=%llu "
                        "inputScoped=%llu\n", elapsed, (unsigned long long)t.all,
                        (unsigned long long)t.target, (unsigned long long)t.source,
                        (unsigned long long)t.destination, (unsigned long long)t.both,
                        (unsigned long long)t.dependency, (unsigned long long)t.image,
                        (unsigned long long)t.scoped);
            t = {};
        }
    }

    scheduler.EndRendering();
    mark();
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const u32 dim_x = cs_program.dim_x, dim_y = cs_program.dim_y, dim_z = cs_program.dim_z;
    // g2-arm64: BB_CS_SPLIT: the pipeline was compiled for workgroups split this many times.
    const u32 host_dim_x =
        dim_x * (cs.cs_split_safe ? PipelineCache::CsSplitRequest(cs.pgm_hash, cs_program) : 1);
    if (instance_trace.output && host_dim_x!=45) instance_trace.eligible_shape=false;
    if (FrameCapture::Active()) {
        FrameCapture::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
    }
    // bbport diagnosis: BB_FULL_BARRIER=1 — every dispatch is followed by a barrier from all
    // commands to all commands (a missing compute -> later read dependency shows as gone);
    // BB_FULL_BARRIER=2 also precedes it with one (earlier reads -> its writes).
    static const int full_barrier = [] {
        const char* env = std::getenv("BB_FULL_BARRIER");
        return env ? std::atoi(env) : 0;
    }();
    if (capture_buffers) {
        auto& trace = ComputeTrace::current;
        trace.epoch = runtime.TraceAccessEpoch();
        trace.host_x = host_dim_x;
        trace.expected = u32(bound_buffers.size());
        trace.requested_barrier = needs_barrier;
    }
    const void* checkpoint = NoteCheckpoint("dispatch", cs.pgm_hash, 0, dim_x, dim_y, dim_z, 0,
        0, 0, 0, 0, 0, 0, capture_buffers ? &ComputeTrace::current : nullptr);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        const vk::DependencyInfo dependency{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
        };
        if (full_barrier >= 2) {
            cmdbuf.pipelineBarrier2(dependency);
        }
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        cmdbuf.dispatch(host_dim_x, dim_y, dim_z);
        if (full_barrier >= 1) {
            cmdbuf.pipelineBarrier2(dependency);
        }
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
    SyncCheckpoint(scheduler);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    // bbport: handed to the recording thread like direct dispatches.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        return;
    }
    if (pipelined) {
        const IndirectDraw indirect = {address + offset, 0, size, 1};
        PostDraw(pipeline, nullptr, false, 0, &CsRegs(), &indirect);
        return;
    }
    DispatchIndirectRecord(pipeline, address + offset, size);
}

void Rasterizer::DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr address,
                                        u32 size) {
    instance_trace = {};
    scheduler.PopPendingOperations();
    const u32 offset = 0;

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);

    if (needs_barrier || needs_image_barrier || runtime.HasImageBarriers()) {
        runtime.FlushBarriers(needs_barrier || fault_process_pending);
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    const vk::Pipeline handle = pipeline->Handle();
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const void* checkpoint =
        NoteCheckpoint("indirect dispatch", pipeline->GetStage(Shader::SwStage::Compute).pgm_hash,
                       0, size, 0, 0, address + offset);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (checkpoint) {
            cmdbuf.setCheckpointNV(checkpoint);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        cmdbuf.dispatchIndirect(args, args_offset);
    });
    if (BbSettings::Get().elden_ring) {
        runtime.InputRead(buffer, base, size, vk::PipelineStageFlagBits2::eDrawIndirect);
    }
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
    SyncCheckpoint(scheduler);
}

u64 Rasterizer::Flush() {
    DrainDrawPipe();
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    DrainDrawPipe();
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    DrainDrawPipe();
    elden_geometry = 0;
    delivery_probe = 48;
    static const bool old_window = [] {
        const char* env = std::getenv("BB_ELDEN_QUEUE_WINDOW");
        return env && *env == '0';
    }();
    static const bool advance = [] {
        const auto* env = std::getenv("BB_ELDEN_ADVANCE");
        const auto* paced = std::getenv("BB_ELDEN_FEED_GEOMETRY");
        const auto* legacy = std::getenv("BB_ELDEN_EARLY_SUBMIT");
        return (!env || *env != '0') && (!paced || *paced != '0') &&
               (!legacy || *legacy != '1');
    }();
    elden_advance = advance && !old_window;
    elden_next_probe = old_window ? 384 : 288;
    elden_closed_probe = 96;
    elden_submitted = false;
    elden_refed = false;
    elden_first_feed = 0;
    elden_second_probe = 384;
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!bind_prepared || BbToggle::Disabled(BbToggle::PreparedResources)) {
        return nullptr;
    }
    for (u32 i = 0; i < bind_prepared->num_stages; ++i) {
        const auto& candidate = bind_prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // A spinning helper pays off only with cores to spare (the recording thread spins too).
    const char* env = std::getenv("BB_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Measured neutral on 16 threads (docs/parallel_gpu.md): opt-in.
    return false;
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (BbSettings::Get().elden_ring || pipeline->IsCompute() ||
        !bind_helper.Available() || FrameCapture::Active() ||
        BbToggle::Disabled(BbToggle::TextureBindHelper) ||
        BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
        BbToggle::Disabled(BbToggle::UpdateImageFastPath)) {
        return false;
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Mip arrays make the descriptor layout depend on the T#s.
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
                image.table_count) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
    }
    return true;
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        const auto& entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        if (entry.found_generation != generation) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id =
                texture_cache.GetAssociatedDepth(*image, entry.found_desc.view_info)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        if (!self.TexturesBindableOnHelper(*stage.info, stage.prepared)) {
            return;
        }
        auto binding = stage.binding;
        u32 write_index = stage.write_index;
        self.BindTextures(*stage.info, stage.prepared, binding, write_index, task.barrier, true);
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline, bool direct_compute) {
    // Keep CPU load classification independent from the shader optimization toggle.
    const bool elden_profile = BbSettings::Get().elden_ring && BbStats::Enabled();
    BbStats::CpuLoad load = BbStats::CpuLoad::Compute;
    if (elden_profile && !pipeline->IsCompute()) {
        const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
        const auto mask = graphics->GetGraphicsKey().mrt_mask & 0xff;
        load = mask == 0 ? BbStats::CpuLoad::DepthOnly
             : graphics->IsEldenGbuffer() ? BbStats::CpuLoad::Gbuffer
             : BbStats::CpuLoad::OtherGraphics;
    }
    BbStats::WorkloadTimer binding_timer{load, elden_profile};
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    scalar_writes.Begin();
    set_write_index = 0;
    // Serial Elden draws rewrite every active slot. Do not reconstruct
    // the common prefix. Helper recording keeps its original sizing.
    static const bool reuse_writes = Er210::Enabled("BB_ELDEN_REUSE_WRITES");
    // HelperEligible excludes Elden Ring.
    const bool reuse = reuse_writes && BbSettings::Get().elden_ring;
    if (!reuse) set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();
    // bbport: G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    elden_material = BbSettings::Get().elden_ring && !pipeline->IsCompute() &&
        static_cast<const GraphicsPipeline*>(pipeline)->IsEldenGbuffer() &&
        !upscaler->Enabled() && !FrameCapture::Active();
    sampler_lod_bias = 0.0f;
    if (!pipeline->IsCompute() && !BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        sampler_lod_bias = upscaler->SceneMipBias();
        static float reported = 0.0f;
        if (sampler_lod_bias != reported) {
            reported = sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", sampler_lod_bias);
        }
    }

    bool uses_dma = false;

    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(Regs());
    if (!HelperEligible(pipeline)) {
        const auto* graphics = pipeline->IsCompute() ? nullptr
                                                     : static_cast<const GraphicsPipeline*>(pipeline);
        const bool stream_scene_data = graphics && IsEldenGbufferDraw(graphics);
        static const bool dense = Er210::Enabled("BB_ELDEN_DENSE216") &&
                                   !std::getenv("BB_TRACE_SHADER");
        if (dense && graphics && reuse && scheduler.IsRecordingDeferred() && !FrameCapture::Active())
            scalar_writes.Begin(pipeline->ScalarTypes());
        ++helper_serial;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            if (graphics && graphics->OmitsEldenFragment() &&
                stage->sw_stage == Shader::SwStage::Fragment) {
                // Leave the binding/push-data slots of the other stages intact.
                binding.buffer += stage->buffers.size();
                binding.user_data += stage->ud_mask.NumRegs();
                binding.unified += stage->buffers.size() + stage->samplers.size();
                for (const auto& image : stage->images) {
                    binding.unified += image.NumBindings(*stage);
                }
                continue;
            }
            const auto required = (reuse ? set_write_index : set_writes.size()) + stage->buffers.size() + stage->images.size() +
                                  stage->samplers.size();
            if (required > set_writes.size()) set_writes.resize(required);
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            u32 copy_slot = EldenCopy::InvalidSlot;
            const u32 copy_records = direct_compute
                ? BoundEldenCopyDestination(*stage, prepared, copy_slot) : 0;
            BindBuffers(*stage, prepared, binding, push_data, set_write_index, copy_records,
                        copy_slot, stream_scene_data, graphics);
            if (!stage->images.empty() || !stage->samplers.empty())
                BindTextures(*stage, prepared, binding, set_write_index, needs_image_barrier);
            uses_dma |= stage->uses_dma;
        }
        if (reuse) set_writes.resize(set_write_index);
    } else {
        // bbport: textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            set_writes.resize(set_writes.size() + num_descriptors);
            stage->PushUd(binding, push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, texture_binding,
                                       set_write_index + num_buffers};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, push_data, stage.write_index);
        }
        if (draw_inputs.pending && !BbToggle::Disabled(BbToggle::EarlyDrawInputs)) {
            ResolveVertexBuffers(draw_inputs.pipeline, draw_inputs.prepared);
            if (draw_inputs.is_indexed) {
                ResolveIndexBuffer(draw_inputs.index_offset);
            }
            draw_inputs.resolved = true;
        }
        bind_helper.Join();
        needs_image_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, needs_image_barrier);
        }
    }

    if (uses_dma) {
        if (scheduler.versions.count) scheduler.EndRendering(BbStats::RenderBreak::Barrier);
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers();
}

void Rasterizer::EmitVertexBuffers() {
    // bbport: only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw).
    auto& v = vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const u32 num_buffers = v.num_buffers;
    const bool elden = BbSettings::Get().elden_ring;
    const auto* ready = v.borrowed;
    v.borrowed = nullptr;
    const std::span<const vk::VertexInputBindingDescription2EXT> binds{
        ready ? ready->bindings : v.bindings.data(), ready ? ready->count : v.bindings.size()};
    const std::span<const vk::VertexInputAttributeDescription2EXT> attrs{
        ready ? ready->attributes : v.attributes.data(), ready ? ready->count : v.attributes.size()};
    const bool set_layout = dynamic_input && scheduler.GuestVertexLayout().ShouldSet(
        {binds.data(), binds.size()}, {attrs.data(), attrs.size()},
        elden && !Er210::GeometryReplay() && scheduler.IsRendering() && !FrameCapture::Active());
    if (elden && dynamic_input && BbStats::Enabled()) {
        auto& stats = BbStats::LocalBinds();
        stats.vertices += num_buffers;
        stats.layouts += !set_layout;
    }
    const auto layout_bytes = set_layout ? binds.size() * sizeof(binds[0]) +
        attrs.size() * sizeof(attrs[0]) : 0;
    scheduler.ReserveRecordData(layout_bytes +
        num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 128);
    if (set_layout) {
        scheduler.RecordGuest([bindings = scheduler.RecordData(std::span<const vk::VertexInputBindingDescription2EXT>{binds.data(), binds.size()}),
                          attributes = scheduler.RecordData(std::span<const vk::VertexInputAttributeDescription2EXT>{
                              attrs.data(), attrs.size()})](
                             vk::CommandBuffer cmdbuf) {
            cmdbuf.setVertexInputEXT(bindings, attributes);
        });
    }
    if (num_buffers == 0) {
        return;
    }
    // Keep one owner for all three arrays. This also avoids redundant
    // capacity checks after the vertex-input command is queued.
    static const bool grouped = Er210::Enabled("BB_ELDEN_GROUP_VERTEX");
    if (elden && grouped && dynamic_input && scheduler.IsRecordingDeferred()) {
        static_assert(alignof(vk::Buffer) == alignof(vk::DeviceSize));
        static_assert(sizeof(vk::Buffer) == sizeof(vk::DeviceSize));
        const auto bytes = sizeof(vk::DeviceSize) * num_buffers;
        auto* base = static_cast<std::byte*>(scheduler.AllocateRecordData(
            3 * bytes, alignof(vk::Buffer)));
        std::memcpy(base, v.host_buffers.data(), bytes);
        std::memcpy(base + bytes, v.host_offsets.data(), bytes);
        std::memcpy(base + 2 * bytes, v.host_sizes.data(), bytes);
        scheduler.RecordGuest([base, num_buffers, bytes](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers2(0, num_buffers,
                reinterpret_cast<const vk::Buffer*>(base),
                reinterpret_cast<const vk::DeviceSize*>(base + bytes),
                reinterpret_cast<const vk::DeviceSize*>(base + 2 * bytes), nullptr);
        });
        return;
    }
    const auto buffers = scheduler.RecordData(std::span<const vk::Buffer>{v.host_buffers.data(), num_buffers});
    const auto offsets = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_offsets.data(), num_buffers});
    if (dynamic_input && !elden) {
        scheduler.RecordGuest([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
        });
        return;
    }
    const auto sizes = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_sizes.data(), num_buffers});
    if (dynamic_input) {
        // The stride comes from setVertexInputEXT. Leaving pStrides null
        // keeps that state while bounding fetches into a sparse arena or ring.
        scheduler.RecordGuest([num_buffers, buffers, offsets, sizes](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(), nullptr);
        });
        return;
    }
    const auto strides = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_strides.data(), num_buffers});
    scheduler.RecordGuest([num_buffers, buffers, offsets, sizes, strides](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                  strides.data());
    });
}

static bool TrackEldenInputs() {
    static const bool enabled = [] {
        const auto* value = std::getenv("BB_ELDEN_INPUT_WAR");
        return !value || value[0] != '0';
    }();
    return enabled && BbSettings::Get().elden_ring;
}

void Rasterizer::PublishDrawReads() {
    // Do this after recording the draw. Input resolution may run early and
    // upload resources, flushing the previous reads before this draw starts.
    for (const auto& range : draw_reads)
        runtime.InputRead(range.buffer, range.offset, range.bytes);
    draw_reads.clear();
}

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    const auto& regs = Regs();
    auto& v = vertex_binds;
    draw_reads.clear();
    Trail::collecting_inputs = Trail::Active(scheduler) &&
                               pipeline->GetGraphicsKey().num_color_attachments == 0;
    if (Trail::collecting_inputs) Trail::inputs.count = 0;
    v.num_buffers = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    v.attributes.clear();
    v.bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> local_buffers;
    static const bool compact = [] {
        const char* opt = std::getenv("BB_ELDEN_STREAMS216");
        return opt && *opt == '1';
    }();
    static const bool borrow = Er210::Enabled("BB_ELDEN_BORROW_VERTEX");
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !BbToggle::Disabled(BbToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    // CompactStreams rewrites both vectors. Keep owned vectors for that path.
    v.borrowed = ready && borrow && !compact && BbSettings::Get().elden_ring &&
                 !Er210::GeometryReplay() ? ready : nullptr;
    if (!ready) {
        pipeline->GetVertexInputs(v.attributes, v.bindings, divisors, local_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    } else if (!v.borrowed) {
        v.attributes.assign(ready->attributes, ready->attributes + ready->count);
        v.bindings.assign(ready->bindings, ready->bindings + ready->count);
    }
    const std::span<const AmdGpu::Buffer> guest_buffers{
        ready ? ready->buffers : local_buffers.data(), ready ? ready->count : local_buffers.size()};
    const std::span<const vk::VertexInputAttributeDescription2EXT> attributes{
        v.borrowed ? ready->attributes : v.attributes.data(),
        v.borrowed ? ready->count : v.attributes.size()};
    const std::span<const vk::VertexInputBindingDescription2EXT> bindings{
        v.borrowed ? ready->bindings : v.bindings.data(),
        v.borrowed ? ready->count : v.bindings.size()};

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }
    if (StaleCheckEnabled()) {
        for (const auto& vb : guest_buffers) {
            CheckStaleRead(vb.base_address, vb.GetSize(),
                           u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash));
        }
    }
    if (motion_draw && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        motion_geometry = ready ? ready->buffers_hash
                                : XXH3_64bits(guest_buffers.data(),
                                              guest_buffers.size() * sizeof(AmdGpu::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
            const auto i = static_cast<size_t>(&vb - guest_buffers.data());
            if (i < attributes.size() && i < bindings.size()) {
                std::snprintf(note, sizeof(note), " binding %u width %u rate %u divisor %u",
                              u32(bindings[i].binding), u32(vk::blockSize(attributes[i].format)),
                              u32(bindings[i].inputRate), u32(bindings[i].divisor));
                FrameCapture::Note(note);
            }
        }
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer{};
        u64 offset{};
        u64 mapped{};
        vk::Buffer snapshot{};
        u64 remaining{};

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    VertexInputs<BufferRange> ranges_merged{};
    if (ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges_merged.emplace_back(ready->ranges[i].base, ready->ranges[i].end);
        }
    } else {
        for (const auto& buffer : guest_buffers) {
            if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
            }
        }
    }

    // Merge connecting ranges together
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    static const bool force_vb_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
    const bool force_this_draw =
        force_vb_upload || (ForceUploadVs(false) && ForceUploadVs(false) == current_vs_hash);
    const bool elden = BbSettings::Get().elden_ring;
    const bool count_ranges = elden && BbStats::Enabled();
    const auto resolve = [&](BufferRange& range) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        if (count_ranges) ++Er210::stats.vbMerged;
        range.mapped = size;
        if (!size) return;
        if (force_this_draw) {
            buffer_cache.ForceUpload(range.base_address, size);
        }
        static const bool mesh = [] {
            const auto* env = std::getenv("BB_ELDEN_COLOR_MESH");
            return !env || *env != '0';
        }();
        // Keep the same shared mesh budget, dirty, alias and GPU ownership checks.
        const bool color = mesh && BbSettings::Get().elden_ring &&
            (pipeline->GetGraphicsKey().mrt_mask & 0xff) && !FrameCapture::Active();
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false, false, false,
                !force_this_draw && size == range.GetSize() && (pipeline->IsEldenGbuffer() || color ||
                    (mesh && BbSettings::Get().elden_ring && !FrameCapture::Active() &&
                     pipeline->GetGraphicsKey().num_color_attachments == 0)));
        if (Trail::collecting_inputs) {
            // Merged vertex ranges as resolved by the existing cache. No guest reads.
            Trail::inputs.Add({range.base_address, range.GetSize(), range.offset, size,
                               range.buffer->SizeBytes(), 0, Trail::inputs.count, 0, false});
        }
        if (elden && Er210::Fast() && range.buffer==&buffer_cache.GetStreamBuffer()) {
            if (count_ranges) ++Er210::stats.vbStream;
            return;
        }
        auto& versions=scheduler.versions;
        if (versions.count && versions.Hits(range.buffer->Handle(),range.offset,size) &&
            !force_this_draw && size==range.GetSize() && !motion_draw &&
            !Er210::GeometryReplay() && instance.IsVertexInputDynamicState()) {
            const auto& job=versions.entries[versions.count-1];
            const auto base=job.destination.offset;
            bool safe=range.offset>=base && range.offset-base<EldenInstance::Bytes &&
                      job.tick==scheduler.CurrentTick() && scheduler.IsRendering();
            const auto first=GetDrawOffsets(regs,pipeline->GetStage(Shader::SwStage::Vertex),fetch).second;
            unsigned used=0;
            for (size_t i=0; safe && i<guest_buffers.size(); ++i) {
                const auto& b=guest_buffers[i];
                if (!b.base_address || !b.GetSize() || b.base_address<range.base_address ||
                    b.base_address>=range.end_address) continue;
                const u64 delta=b.base_address-range.base_address;
                if (b.GetSize()>size-delta || i>=bindings.size() || i>=attributes.size() ||
                    attributes[i].binding!=bindings[i].binding || attributes[i].offset ||
                    bindings[i].stride!=b.GetStride() || attributes[i].format==vk::Format::eUndefined) {
                    safe=false;
                    break;
                }
                ++used;
                safe=EldenInstance::Slice(base,job.source.offset,
                    {range.offset+delta,b.GetSize(),b.GetStride(),vk::blockSize(attributes[i].format),
                    first,regs.num_instances.NumInstances(),bindings[i].divisor,
                    bindings[i].inputRate==vk::VertexInputRate::eInstance})!=0;
            }
            if (safe && used) {
                range.snapshot=job.source.buffer;
                range.remaining=EldenInstance::Bytes-(range.offset-base);
                range.offset=job.source.offset+(range.offset-base);
                ++versions.reads;
                return;
            }
            ++versions.misses;
        }
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        if (TrackEldenInputs() && size) {
            if (count_ranges) ++Er210::stats.vbTracked;
            draw_reads.push_back({range.buffer, range.offset, size});
        }
    };
    for (auto& range : ranges_merged) resolve(range);

    // Bind vertex buffers
    auto& host_buffers = v.host_buffers;
    auto& host_offsets = v.host_offsets;
    auto& host_sizes = v.host_sizes;
    auto& host_strides = v.host_strides;
    u32 stream_with_memory = 0;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                ready ? ranges_merged.begin() + ready->range_index[stream_with_memory++]
                      : std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                            return buffer.base_address >= range.base_address &&
                                   buffer.base_address < range.end_address;
                        });
            ASSERT(host_buffer_info != ranges_merged.cend());
            auto* range = &*host_buffer_info;
            u64 delta = buffer.base_address - range->base_address;
            BufferRange separate{};
            if (elden && delta && delta >= range->mapped) {
                // A different stream can begin beyond a gap in a merged range.
                separate.base_address = buffer.base_address;
                separate.end_address = separate.base_address + buffer.GetSize();
                resolve(separate);
                range = &separate;
                delta = 0;
            }
            const auto bytes = EldenWork::VertexBytes(range->mapped, delta, buffer.GetSize());
            if (elden && bytes != buffer.GetSize() && BbStats::Enabled())
                BbStats::vertex_clamps.fetch_add(1, std::memory_order_relaxed);
            if (bytes) {
                host_buffers.emplace_back(range->snapshot ? range->snapshot : range->buffer->Handle());
                host_offsets.push_back(range->offset + delta);
                host_sizes.push_back(range->snapshot ? std::min<u64>(bytes,range->remaining-delta) :
                                     elden ? bytes : buffer.GetSize());
                if (!v.borrowed) host_strides.push_back(buffer.GetStride());
                continue;
            }
        }
        host_buffers.emplace_back(VK_NULL_HANDLE);
        host_offsets.push_back(0);
        host_sizes.push_back(0);
        if (!v.borrowed) host_strides.push_back(buffer.GetStride());
    }
    // g2-arm64 diagnosis: BB_TRACE_VB=<vertex shader hash>: the vertex buffers of its draws
    // (first 60), numbered as the checkpoint the draw is about to get.
    static const u32 trace_vb = [] {
        const char* env = std::getenv("BB_TRACE_VB");
        return env ? u32(std::strtoul(env, nullptr, 16)) : 0u;
    }();
    static std::atomic<u32> traced_vb{0};
    if (trace_vb && current_vs_hash == trace_vb && traced_vb++ < 60) {
        for (size_t i = 0; i < guest_buffers.size(); ++i) {
            const auto& g = guest_buffers[i];
            std::printf("VB draw #%llu stream %zu: guest 0x%llx size 0x%llx stride %u -> buffer %p "
                        "offset 0x%llx host size 0x%llx\n",
                        static_cast<unsigned long long>(checkpoint_seq.load() + 1), i,
                        static_cast<unsigned long long>(g.base_address),
                        static_cast<unsigned long long>(g.GetSize()), u32(g.GetStride()),
                        static_cast<void*>(static_cast<VkBuffer>(host_buffers[i])),
                        static_cast<unsigned long long>(host_offsets[i]),
                        static_cast<unsigned long long>(host_sizes[i]));
        }
    }

    v.num_buffers = static_cast<u32>(guest_buffers.size());
    if (instance_trace.output) {
        const auto first = GetDrawOffsets(regs,pipeline->GetStage(Shader::SwStage::Vertex),fetch).second;
        for (const auto& r : ranges_merged) {
            if (instance_trace.Hits(r.base_address,r.GetSize()) &&
                (r.base_address < instance_trace.output || r.end_address > instance_trace.output+11520))
                instance_trace.merged = true;
        }
        for (size_t i=0; i<guest_buffers.size(); ++i) {
            const auto& b = guest_buffers[i];
            if (!instance_trace.Hits(b.base_address,b.GetSize())) continue;
            instance_trace.vertex = true;
            if (instance_trace.indirect || !instance.IsVertexInputDynamicState() ||
                i>=bindings.size() || i>=attributes.size() || i>=host_sizes.size() ||
                attributes[i].binding!=bindings[i].binding || attributes[i].offset ||
                bindings[i].stride!=b.GetStride() || attributes[i].format==vk::Format::eUndefined ||
                !EldenInstance::Fits(instance_trace.output,b.base_address,host_sizes[i],b.GetStride(),
                    vk::blockSize(attributes[i].format),first,regs.num_instances.NumInstances(),
                    bindings[i].divisor,bindings[i].inputRate==vk::VertexInputRate::eInstance))
                instance_trace.outside = true;
        }
    }
    // Opt-in until the target driver shows a repeatable win.
    if (elden && compact && instance.IsVertexInputDynamicState() && !FrameCapture::Active() &&
        !Er210::GeometryReplay() && !motion_draw) {
        const u32 removed = EldenCpu::CompactStreams(v, [](vk::Format f) {
            return vk::blockSize(f);
        });
        if (BbStats::Enabled()) {
            static thread_local u64 saved{}, total{}, draws{};
            static thread_local auto start = std::chrono::steady_clock::now();
            saved += removed;
            total += guest_buffers.size();
            if ((++draws & 4095) == 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now - start >= std::chrono::seconds(5)) {
                    std::printf("ER216 vertex bindings draws=%llu before=%llu saved=%llu\n",
                                (unsigned long long)draws, (unsigned long long)total,
                                (unsigned long long)saved);
                    draws = saved = total = 0;
                    start = now;
                }
            }
        }
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    scheduler.RecordGuest([handle = index_bind.handle, offset = index_bind.offset,
                      type = index_bind.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindIndexBuffer(handle, offset, type);
    });
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    const auto& regs = Regs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    if (instance_trace.Hits(index_address,index_buffer_size)) instance_trace.index = true;
    static const bool force_ib_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
    if (force_ib_upload || (ForceUploadVs(true) && ForceUploadVs(true) == current_vs_hash)) {
        buffer_cache.ForceUpload(index_address, index_buffer_size);
    }
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false, false, false,
            !force_ib_upload && !ForceUploadVs(true) && BbSettings::Get().elden_ring &&
            index_buffer_size > VideoCore::BufferCache::STREAM_THRESHOLD &&
            memory->ClampRangeSize(index_address, index_buffer_size) == index_buffer_size,
            !FrameCapture::Active());
    if (!(BbSettings::Get().elden_ring && Er210::Fast() && buffer==&buffer_cache.GetStreamBuffer())) {
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
        if (TrackEldenInputs() && index_buffer_size)
            draw_reads.push_back({buffer, offset, index_buffer_size});
    }
    if (Trail::collecting_inputs) {
        // Slot 32 denotes the index buffer, distinct from the merged vertex ranges.
        Trail::inputs.Add({index_address, u64(regs.num_indices) * index_size, offset,
                           index_buffer_size, buffer->SizeBytes(), 0, 32, index_size, false});
    }
    index_bind = {buffer->Handle(), offset, index_type};
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    // Only shader descriptors are in bound_buffers. Vertex, index and
    // indirect reads are registered separately through Runtime::InputRead.
    using Stage = vk::PipelineStageFlagBits2;
    static const bool shader_scope = Er210::Enabled("BB_ELDEN_BUFFER216");
    vk::PipelineStageFlags2 dst_stage = is_compute ? Stage::eComputeShader : Stage::eAllGraphics;
    if (!is_compute && shader_scope && EldenPair::Use() && BbSettings::Get().elden_ring && TrackEldenInputs() &&
        !fault_process_pending && !g_gpu_checkpoints && !FrameCapture::Active())
        dst_stage = Stage::ePreRasterizationShaders | Stage::eFragmentShader;
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    bound_images.clear();
    bound_buffers.clear();
    num_checkpoint_buffers = 0;
    needs_barrier = false;
    needs_image_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto& src_buffer = desc0.is_written ? buf1 : buf0;
    const auto& dst_buffer = desc0.is_written ? buf0 : buf1;
    const auto src_id =
        texture_cache.FindImageFromRange(src_buffer.base_address, src_buffer.GetSize());
    if (!src_id) {
        return false;
    }
    const auto dst_id =
        texture_cache.FindImageFromRange(dst_buffer.base_address, dst_buffer.GetSize(), false);
    if (!dst_id || src_id == dst_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& src_image = texture_cache.GetImage(src_id);
    VideoCore::Image& dst_image = texture_cache.GetImage(dst_id);
    if (src_image.info.guest_size != dst_image.info.guest_size ||
        src_image.info.pitch != dst_image.info.pitch ||
        src_image.info.guest_size != src_buffer.GetSize() ||
        src_image.info.num_bits != dst_image.info.num_bits) {
        return false;
    }

    // Perform image copy
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

namespace {
/// bbport diagnosis: BB_WATCH_GPU_WRITE=<address>: GPU writes into the 4 KiB from there are printed.
VAddr WatchedGpuWrite() {
    static const VAddr value = [] {
        const char* env = std::getenv("BB_WATCH_GPU_WRITE");
        return env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    return value;
}
} // namespace

u32 Rasterizer::BoundEldenCopyDestination(const Shader::Info& stage,
                                         const PreparedStage* prepared, u32& destination_slot) {
    if (stage.pgm_hash != EldenCopy::ShaderHash || !BbSettings::Get().elden_ring ||
        stage.buffers.size() > Shader::NUM_BUFFERS) {
        return 0;
    }
    const auto& cs = CsRegs();
    const auto code = AmdGpu::GetParams(cs).code;
    if (!std::ranges::equal(code, EldenCopy::ShaderCode) || cs.start_x || cs.start_y ||
        cs.start_z || !cs.dim_x || !cs.dim_y || !cs.dim_z) {
        return 0;
    }
    const auto user_data = stage.UserData();
    if (user_data.size() < 12) return 0;
    std::array<u32, 4> parameter_words{}, destination_words{};
    std::copy_n(user_data.begin() + EldenCopy::ParameterSgpr, 4, parameter_words.begin());
    std::copy_n(user_data.begin() + EldenCopy::DestinationSgpr, 4, destination_words.begin());
    std::array<EldenCopy::BoundDescriptor, Shader::NUM_BUFFERS> bindings{};
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& resource = stage.buffers[index];
        if (resource.IsSpecial() || !resource.is_formatted) continue;
        const auto sharp = prepared ? prepared->buffer_sharps[index] : resource.GetSharp(stage);
        bindings[index] = {std::bit_cast<std::array<u32, 4>>(sharp), true, resource.is_written};
    }
    const auto active = std::span{bindings}.first(stage.buffers.size());
    const u32 parameter_slot = EldenCopy::FindSlot(active, parameter_words, false);
    destination_slot = EldenCopy::FindSlot(active, destination_words, true);
    if (parameter_slot == EldenCopy::InvalidSlot || destination_slot == EldenCopy::InvalidSlot) {
        static unsigned reports = 0;
        if (reports++ < 8) std::printf("Elden copy: SGPR descriptor match failed, params=%u dst=%u\n",
                                      parameter_slot, destination_slot);
        return 0;
    }
    const auto input = std::bit_cast<AmdGpu::Buffer>(bindings[parameter_slot].words);
    const auto output = std::bit_cast<AmdGpu::Buffer>(bindings[destination_slot].words);
    const auto is_linear_u32 = [](const AmdGpu::Buffer& buffer) {
        return buffer.GetStride() == sizeof(u32) && !buffer.swizzle_enable &&
               !buffer.cache_swizzle && buffer.base_address && !(buffer.base_address & 3) &&
               EldenCopy::IsLinearU32Word(std::bit_cast<std::array<u32, 4>>(buffer)[3]);
    };
    const u32 parameter_stride = input.GetStride();
    const bool xyz = parameter_stride == 12 && !input.swizzle_enable && !input.cache_swizzle &&
                     input.base_address && !(input.base_address & 3) &&
                     EldenCopy::IsLinearU32XYZWord(std::bit_cast<std::array<u32, 4>>(input)[3]);
    if ((!xyz && !is_linear_u32(input)) || !is_linear_u32(output) ||
        output.num_records < 0x04000000) {
        static unsigned reports = 0;
        if (output.num_records >= 0x04000000 && reports++ < 12)
            std::printf("Elden copy descriptor rejected: parameter stride=%u word=%#x output stride=%u word=%#x\n",
                        parameter_stride, std::bit_cast<std::array<u32, 4>>(input)[3],
                        output.GetStride(), std::bit_cast<std::array<u32, 4>>(output)[3]);
        return 0;
    }
    const u32 stride_words = parameter_stride / sizeof(u32);

    // s12 is a user SGPR or the first enabled workgroup axis after the twelve user SGPRs.
    u32 first = 0;
    u32 groups = 1;
    if (cs.settings.num_user_regs >= 13 && stage.UserData().size() >= 13) {
        first = stage.UserData()[12];
    } else if (cs.settings.num_user_regs == 12 && cs.settings.tgid_enable) {
        const std::array dimensions{cs.dim_x, cs.dim_y, cs.dim_z};
        const u32 axis = std::countr_zero(u32(cs.settings.tgid_enable));
        if (axis >= dimensions.size()) return 0;
        groups = dimensions[axis];
    } else {
        return 0;
    }
    if (!EldenCopy::FitsParameterWindow(first, groups, input.num_records, stride_words)) {
        return 0;
    }

    const u64 parameter_offset = u64(first) * parameter_stride;
    const u32 words = (groups - 1) * stride_words + 3;
    const VAddr address = input.base_address + parameter_offset;
    const u64 bytes = u64(words) * sizeof(u32);
    if (!memory->IsValidGpuMapping(address, bytes)) {
        return 0;
    }
    std::array<u32, EldenCopy::MaxGroups * 3> table;
    const char* source = "guest";
    // Exactly the ring bytes that BindBuffers will consume take precedence over
    // the guest page's later GPU ownership. A page-wide flag alone is not proof
    // that these parameter bytes were written by a preceding GPU command.
    if (const auto* ring = num_ring_stages
                               ? FindRingBinding(stage, parameter_slot) : nullptr) {
        if (ring->address != input.base_address || parameter_offset + bytes > ring->size) {
            return 0;
        }
        std::memcpy(table.data(), constant_ring->Data(ring->offset) + parameter_offset, bytes);
        source = "ring";
    } else if (buffer_cache.IsRegionGpuModified(address, bytes)) {
        // Read the actual GPU buffer, not its stale CPU backing. Keep the
        // parameter allocation bounded; only this exact validated copy shader
        // with an oversized destination takes the synchronous small readback.
        const u64 input_bytes = u64(input.num_records) * parameter_stride;
        if (input_bytes > (4u * 1024u * 1024u) || input_bytes != input.GetSize() ||
            memory->ClampRangeSize(input.base_address, input_bytes) != input_bytes) {
            return 0;
        }
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(input.base_address, static_cast<u32>(input_bytes), false, true);
        const auto scratch = runtime.GetStagingPool().Request(bytes, VideoCore::MemoryType::HostCached, 16);
        const vk::BufferCopy copy{offset + parameter_offset, scratch.offset, bytes};
        runtime.CopyBuffer(buffer, scratch.buffer, std::span{&copy, 1});
        scheduler.Finish();
        scratch.Invalidate();
        std::memcpy(table.data(), scratch.mapped, bytes);
        source = "gpu";
    } else {
        if (!memory->IsHostMapped(address, bytes)) return 0;
        std::memcpy(table.data(), reinterpret_cast<const void*>(address), bytes);
    }
    const u32 records = EldenCopy::DestinationRecords(std::span{table}.first(words),
                                                     cs.num_thread_x.full, output.num_records,
                                                     stride_words);
    if (records == output.num_records ||
        (output.base_address < address + bytes &&
         address < output.base_address + u64(records) * sizeof(u32))) {
        return 0;
    }
    static unsigned small_reports = 0, large_reports = 0;
    auto& reported = groups >= 128 ? large_reports : small_reports;
    if (reported < 12) {
        ++reported;
        std::printf("Elden copy a3dcd95b: dst=%#llx bytes=%llu -> %llu, groups=%u, source=%s, slots=%u/%u\n",
                    static_cast<unsigned long long>(output.base_address),
                    static_cast<unsigned long long>(u64(output.num_records) * sizeof(u32)),
                    static_cast<unsigned long long>(u64(records) * sizeof(u32)), groups, source,
                    parameter_slot, destination_slot);
    }
    return records;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index, u32 copy_records,
                             u32 copy_slot, bool stream_scene_data, const GraphicsPipeline* graphics_scope) {
    BbStats::BindDetailTimer binding_timer{BbStats::t_bind_buffers, BbSettings::Get().elden_ring};
    const u64 alignment = instance.StorageMinAlignment();
    // bbport diagnosis: BB_TRACE_BUFFERS=<hash> prints the V# of every buffer binding of that
    // shader and the first bytes of guest memory behind it (first 6 draws).
    static const u64 trace_hash = [] {
        const char* env = std::getenv("BB_TRACE_BUFFERS");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    // g2-arm64: BB_TRACE_FROM=N (with checkpoints on): only draws from checkpoint N on.
    static const u64 trace_from = [] {
        const char* env = std::getenv("BB_TRACE_FROM");
        return env ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    if (trace_hash && u32(stage.pgm_hash) == u32(trace_hash) &&
        checkpoint_seq.load(std::memory_order_relaxed) + 1 >= trace_from) {
        static std::atomic<u32> traced{0};
        if (traced.fetch_add(1, std::memory_order_relaxed) < 6) {
            std::printf("Trace %08x buffers of draw #%llu:\n", u32(stage.pgm_hash),
                        static_cast<unsigned long long>(checkpoint_seq.load() + 1));
            for (u32 i = 0; i < stage.buffers.size(); ++i) {
                if (stage.buffers[i].IsSpecial()) {
                    continue;
                }
                const auto v = prepared ? prepared->buffer_sharps[i] : stage.buffers[i].GetSharp(stage);
                std::printf("Trace %08x buffer %u: at 0x%llx stride %u records %u dfmt %u nfmt %u "
                            "written %d:", u32(stage.pgm_hash), i,
                            static_cast<unsigned long long>(v.base_address), u32(v.GetStride()),
                            u32(v.num_records), u32(v.GetDataFmt()), u32(v.GetNumberFmt()),
                            int(stage.buffers[i].is_written));
                // g2-arm64: BB_TRACE_WORDS=<n> words (15 by default).
                static const u32 trace_words = [] {
                    const char* env = std::getenv("BB_TRACE_WORDS");
                    return env ? std::max(1u, u32(std::strtoul(env, nullptr, 10))) : 15u;
                }();
                if (v.base_address && memory->IsValidGpuMapping(v.base_address, trace_words * 4)) {
                    const auto* words = reinterpret_cast<const u32*>(v.base_address);
                    for (u32 w = 0; w < trace_words; ++w) {
                        std::printf(" %08x", words[w]);
                    }
                }
                std::printf("\n");
            }
            const auto ud = stage.UserData();
            std::printf("Trace %08x user data:", u32(stage.pgm_hash));
            for (u32 w = 0; w < ud.size() && w < 16; ++w) {
                std::printf(" %08x", ud[w]);
            }
            std::printf("\n");
            std::fflush(stdout);
        }
    }
    RingBindings::Cursor ring_cursor{
        RingBindings::ForStage({ring_stages.data(), num_ring_stages}, &stage)};
    for (u32 buffer_index = 0; buffer_index < stage.buffers.size(); ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        const RingBinding* ring = ring_cursor.Find(buffer_index);
        if (ring) {
            // Copied by the GPU command thread into the constant ring (read-only).
            if (!desc.IsSpecial() && FrameCapture::RecordingNow() &&
                (stage.pgm_hash == 0xe09fa4e6 || stage.pgm_hash == 0xd2375388 ||
                 stage.pgm_hash == 0xc51e2e1e || stage.pgm_hash == 0xd32275e0) &&
                BbSettings::Get().elden_ring) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, ring->address,
                                     constant_ring->Data(ring->offset), ring->size);
            }
            static const bool ring_check = std::getenv("BB_RING_CHECK") != nullptr;
            if (ring_check && !desc.IsSpecial() && memory->IsValidGpuMapping(ring->address, 0)) {
                const u8* copied = constant_ring->Data(ring->offset);
                const u8* now = reinterpret_cast<const u8*>(ring->address);
                if (std::memcmp(copied, now, ring->size) != 0) {
                    u32 first = 0, count = 0;
                    for (u32 b = 0; b < ring->size; b += 4) {
                        if (std::memcmp(copied + b, now + b, 4) != 0) {
                            first = count++ ? first : b;
                        }
                    }
                    static std::atomic<u32> reports{0};
                    if (reports.fetch_add(1) < 400) {
                        std::printf("Ring check: shader %08x buffer %u at %#llx size %u: %u words "
                                    "changed since the copy (first at +%u)\n",
                                    u32(stage.pgm_hash), buffer_index,
                                    static_cast<unsigned long long>(ring->address), ring->size,
                                    count, first);
                    }
                }
            }
            if (!desc.IsSpecial()) {
                if (ring->size == 864 && gbuffer_draw &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    camera_motion->OnConstants(reinterpret_cast<const float*>(ring->address));
                }
                push_data.AddOffset(binding.buffer, 0);
            }
            buffer_infos.emplace_back(constant_ring->Handle(), ring->offset, ring->size);
        } else if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatUserData().size() * sizeof(u32);
                if (FrameCapture::Active()) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, 0,
                                         stage.FlatUserData().data(), ubo_size);
                }
                const u64 offset =
                    vk_buffer.Copy(stage.FlatUserData().data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (Regs().clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = Regs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = CsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            auto vsharp =
                prepared ? prepared->buffer_sharps[buffer_index] : desc.GetSharp(stage);
            if (copy_records && buffer_index == copy_slot) {
                vsharp.num_records = copy_records;
            }
            if (vsharp.GetSize() == 864 && gbuffer_draw &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                camera_motion->OnConstants(reinterpret_cast<const float*>(vsharp.base_address));
            }
            // Object motion research: the vertex shader buffers of G-buffer draws.
            if (FrameCapture::Active() && gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex &&
                vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                char note[192];
                std::snprintf(note, sizeof(note),
                              "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                              u32(stage.pgm_hash), binding.buffer,
                              (unsigned long long)vsharp.base_address, u32(vsharp.GetSize()),
                              u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
                FrameCapture::Note(note);
            }
            if (FrameCapture::Active() && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, vsharp.base_address,
                                     reinterpret_cast<const void*>(vsharp.base_address),
                                     memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
            const bool trace_cs = stage.sw_stage == Shader::SwStage::Compute && Trail::Active(scheduler);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                if (trace_cs) ++ComputeTrace::current.nulls;
                if (Trail::collect_resources) ++Trail::direct_resources.nulls;
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (BbSettings::Get().elden_ring && stage.pgm_hash == EldenCopy::ShaderHash &&
                    desc.is_written && size >= 256ull * 1024 * 1024) {
                    static unsigned remaining_reports = 0;
                    if (remaining_reports++ < 16) {
                        std::printf("Elden copy oversized fallback: groups=%u dst=%#llx bytes=%llu raw=%#x\n",
                            CsRegs().dim_x, static_cast<unsigned long long>(vsharp.base_address),
                            static_cast<unsigned long long>(size),
                            std::bit_cast<std::array<u32, 4>>(vsharp)[3]);
                    }
                }
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                static const bool force_upload = std::getenv("BB_FORCE_VB_UPLOAD") != nullptr;
                if ((force_upload || (ForceUploadVs(false) &&
                                      ForceUploadVs(false) == u32(stage.pgm_hash))) &&
                    !desc.is_written) {
                    buffer_cache.ForceUpload(vsharp.base_address, size);
                }
                const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                    vsharp.base_address, size, desc.is_written, desc.is_formatted,
                    stream_scene_data && size == vsharp.GetSize(),
                    BbSettings::Get().elden_ring && !desc.is_written && !desc.is_formatted &&
                    stage.sw_stage != Shader::SwStage::Compute && size == vsharp.GetSize() &&
                    (!stream_scene_data || size > 64_KB) && size > 16_KB,
                    stage.sw_stage==Shader::SwStage::Fragment && !desc.is_written &&
                    !desc.is_formatted && !FrameCapture::Active(),
                    (stage.sw_stage == Shader::SwStage::Compute ||
                     (graphics_scope && (stage.sw_stage == Shader::SwStage::Fragment ||
                                         (stage.sw_stage == Shader::SwStage::Vertex && !desc.is_formatted &&
                                          (!stream_scene_data || size > 64_KB))) &&
                      (desc.is_formatted || !scheduler.IsRendering()))) && BbSettings::Get().elden_ring &&
                    !desc.is_written && size > 16_KB && size == vsharp.GetSize() &&
                    !trace_cs && !FrameCapture::Active() && !force_upload && !ForceUploadVs(false) &&
                    !stage.uses_dma && (vsharp.base_address >> 28) == 0x107 &&
                    !stage.translation_failed && !copy_records &&
                    (!graphics_scope || std::ranges::all_of(graphics_scope->GetStages(),
                        [](const auto* other) {
                            if (!other) return true;
                            if (other->uses_dma || other->translation_failed) return false;
                            for (const auto& b : other->buffers) if (b.is_written) return false;
                            for (const auto& im : other->images) if (im.is_written) return false;
                            return true;
                        })) &&
                    [&] {
                        // Ordinary SSBO outputs may coexist only when their full
                        // guest byte range is disjoint from the captured input.
                        for (u32 j=0; j<stage.buffers.size(); ++j) {
                            const auto& b=stage.buffers[j];
                            if (!b.is_written) continue;
                            if (b.IsSpecial()) return false;
                            const auto dst=prepared ? prepared->buffer_sharps[j] : b.GetSharp(stage);
                            const u64 start=dst.base_address, src=vsharp.base_address;
                            const u64 length=dst.GetSize();
                            if (!start || !length || start+length<start ||
                                !memory->IsValidGpuMapping(start,length) ||
                                (start<src+size && src<start+length)) return false;
                        }
                        return true;
                    }() &&
                    std::ranges::none_of(stage.images, [](const auto& im){ return im.is_written; }));
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                // Host stream reservations are private to the consuming draw and
                // retired by the stream fence. They never alias writable guest arenas.
                const bool private_stream = !desc.is_written && BbSettings::Get().elden_ring &&
                    buffer == &buffer_cache.GetStreamBuffer();
                if (BbStats::Enabled() && BbSettings::Get().elden_ring) {
                    auto& sample = Er210::stats;
                    ++sample.shaderClamps;
                    if (private_stream) ++sample.shaderPrivate;
                    else if (desc.is_written) ++sample.shaderWrites;
                    else ++sample.shaderReads;
                }
                if (!private_stream)
                    bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
                if (instance_trace.Hits(vsharp.base_address,size)) instance_trace.shader = true;
                if (Trail::collect_resources) {
                    Trail::direct_resources.Add({vsharp.base_address, vsharp.GetSize(), offset,
                        size, buffer->SizeBytes(), 0, binding.buffer, u32(vsharp.GetStride()),
                        bool(desc.is_written)});
                }
                if (trace_cs) {
                    ComputeTrace::current.Add({vsharp.base_address, vsharp.GetSize(), offset, size,
                        buffer->SizeBytes(), reinterpret_cast<u64>(buffer), buffer_index,
                        u32(vsharp.GetStride()), bool(desc.is_written)});
                }
                if (g_gpu_checkpoints && num_checkpoint_buffers < std::size(checkpoint_buffers)) {
                    checkpoint_buffers[num_checkpoint_buffers++] = {
                        vsharp.base_address, static_cast<u32>(size), desc.is_written};
                }
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                if (!private_stream)
                    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written, true);
                if (const VAddr watch = WatchedGpuWrite();
                    watch && desc.is_written && vsharp.base_address < watch + 0x1000 &&
                    watch < vsharp.base_address + size) {
                    static std::atomic<u32> reported{0};
                    if (reported.fetch_add(1, std::memory_order_relaxed) < 20) {
                        std::printf("Watch: shader %016llx (stage %u) writes buffer 0x%llx+0x%llx\n",
                                    static_cast<unsigned long long>(stage.pgm_hash),
                                    u32(stage.sw_stage), static_cast<unsigned long long>(vsharp.base_address),
                                    static_cast<unsigned long long>(size));
                    }
                }
            }
        }

        if (!scalar_writes.Append(set_writes, write_index, binding.unified,
                                  vk::DescriptorType::eStorageBuffer,
                                  &buffer_infos.back(), 1)) {
            auto& set_write = set_writes[write_index];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
            set_write.pImageInfo = nullptr;
            set_write.pBufferInfo = &buffer_infos.back();
        }
        ++write_index;
        ++binding.unified;
        ++binding.buffer;
    }
}

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const AmdGpu::Image& sharp,
                                                               const Shader::ImageResource& res,
                                                               u64 hash) {
    // Only the immutable decoded T# is memoized. Elden still resolves image
    // identity, subresources, aliases and barriers on every binding.
    return ImageDescCache::FindOrDecode(sharp, res, hash, image_desc_cache,
                                        image_desc_overflow, bind_epoch, desc_use_counter,
                                        BbSettings::Get().elden_ring,
                                        BbToggle::Disabled(BbToggle::ImageDescCache));
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper) {
    BbStats::BindDetailTimer binding_timer{BbStats::t_bind_textures, BbSettings::Get().elden_ring};
    // Reuse the existing timer start; sample only one in 64 eligible calls.
    // Measure the complete binding path, including layout transitions and writes.
    struct SetTiming {
        bool sample;
        int outcome=-1; // 0 = memo miss, 1 = memo hit
        std::chrono::steady_clock::time_point start;
        ~SetTiming() {
            if(!sample || outcome<0)return;
            const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now()-start).count();
            BbStats::elden_texture_set_sample_count[outcome].fetch_add(1,std::memory_order_relaxed);
            BbStats::elden_texture_set_sample_ns[outcome].fetch_add(ns,std::memory_order_relaxed);
        }
    };
    static thread_local u32 set_sample_sequence=0;
    const bool sample_set = BbSettings::Get().elden_ring && BbStats::Enabled() &&
                            (++set_sample_sequence & 63) == 0;
    SetTiming set_timing{sample_set, -1, sample_set && !binding_timer.weight
        ? std::chrono::steady_clock::now() : binding_timer.start};
    // Elden deliberately resolves every T# binding. Its decoded descriptor
    // cache remains active; the separate image-identity memo has no consumers.
    const bool identity_memo_enabled = !BbSettings::Get().elden_ring;
    const u32 first_image_idx = image_infos.size();
    // bbport diagnosis: BB_TRACE_SHADER=<hash> prints the T# of every texture binding of that
    // shader (first 8 draws).
    static const u64 trace_hash = [] {
        const char* env = std::getenv("BB_TRACE_SHADER");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (trace_hash && u32(stage.pgm_hash) == u32(trace_hash)) {
        // The frame with the draw is dumped too (BB_FRAME_DUMP_TRIGGER, at most every 300 ms).
        static auto last_dump = std::chrono::steady_clock::time_point{};
        static std::atomic<u32> dumps{0};
        if (const char* trigger = std::getenv("BB_FRAME_DUMP_TRIGGER");
            trigger && std::chrono::steady_clock::now() - last_dump > std::chrono::milliseconds(300) &&
            dumps.fetch_add(1, std::memory_order_relaxed) < 12) {
            last_dump = std::chrono::steady_clock::now();
            if (FILE* f = std::fopen(trigger, "wb")) {
                std::fclose(f);
            }
        }
        static std::atomic<u32> traced{0};
        if (traced.fetch_add(1, std::memory_order_relaxed) < 8) {
            // g2-arm64: the draw's first render target, scissor, viewport and primitive.
            if (stage.hw_stage == Shader::HwStage::Fragment) {
                const auto& regs = Regs();
                const auto& cb = regs.color_buffers[0];
                const auto& sc = regs.screen_scissor;
                const auto& vp = regs.viewports[0];
                std::printf("Trace %08x target 0x%llx pitch %u height %u format %u samples %u, "
                            "scissor %d,%d-%d,%d, viewport scale %.1f %.1f offset %.1f %.1f, "
                            "primitive %u\n",
                            u32(stage.pgm_hash), static_cast<unsigned long long>(cb.Address()),
                            cb.Pitch(), cb.Height(), u32(cb.info.format), u32(cb.NumSamples()),
                            sc.top_left_x, sc.top_left_y, sc.bottom_right_x, sc.bottom_right_y,
                            vp.xscale, vp.yscale, vp.xoffset, vp.yoffset,
                            u32(regs.primitive_type));
                const auto& db = regs.depth_buffer;
                std::printf("Trace %08x depth 0x%llx valid %d %ux%u format %u tile %u, "
                            "stencil 0x%llx valid %d, depth test %u write %u stencil %u\n",
                            u32(stage.pgm_hash),
                            static_cast<unsigned long long>(db.DepthAddress()),
                            int(db.DepthValid()), db.Pitch(), db.Height(),
                            u32(db.z_info.format), u32(db.z_info.tile_mode_index),
                            static_cast<unsigned long long>(db.StencilAddress()),
                            int(db.StencilValid()), u32(regs.depth_control.depth_enable),
                            u32(regs.depth_control.depth_write_enable),
                            u32(regs.depth_control.stencil_enable));
            }
            for (u32 i = 0; i < stage.images.size(); ++i) {
                const auto t = prepared ? prepared->image_sharps[i] : stage.images[i].GetSharp(stage);
                std::printf("Trace %08x image %u: at 0x%llx %ux%u data %u num %u dst_sel %u%u%u%u "
                            "levels %u-%u type %u written %d\n",
                            u32(stage.pgm_hash), i, static_cast<unsigned long long>(t.Address()),
                            u32(t.width + 1), u32(t.height + 1), u32(t.data_format),
                            u32(t.num_format), u32(t.dst_sel_x), u32(t.dst_sel_y), u32(t.dst_sel_z),
                            u32(t.dst_sel_w), u32(t.base_level), u32(t.last_level), u32(t.type),
                            int(stage.images[i].is_written));
            }
            // The constant blocks behind the user data pointer (SGPR0-1): its words, and the
            // first 16 floats of the blocks its pointer pairs 2/3, 4/5 and 6/7 lead to.
            const auto ud = stage.UserData();
            if (ud.size() >= 2) {
                const VAddr p = VAddr(ud[0]) | VAddr(ud[1]) << 32;
                if (memory->IsValidGpuMapping(p, 32)) {
                    const auto* pw = reinterpret_cast<const u32*>(p);
                    std::printf("Trace %08x user data pointer 0x%llx:", u32(stage.pgm_hash),
                                static_cast<unsigned long long>(p));
                    for (u32 w = 0; w < 8; ++w) {
                        std::printf(" %08x", pw[w]);
                    }
                    std::printf("\n");
                    for (u32 pair = 2; pair < 8; pair += 2) {
                        const VAddr q = VAddr(pw[pair]) | VAddr(pw[pair + 1]) << 32;
                        if (!memory->IsValidGpuMapping(q, 64)) {
                            continue;
                        }
                        const auto* qf = reinterpret_cast<const float*>(q);
                        std::printf("Trace %08x block %u/%u at 0x%llx (gpu modified %d):",
                                    u32(stage.pgm_hash), pair, pair + 1,
                                    static_cast<unsigned long long>(q),
                                    int(buffer_cache.IsRegionGpuModified(q, 64)));
                        for (u32 w = 0; w < 16; ++w) {
                            std::printf(" %g", qf[w]);
                        }
                        std::printf("\n");
                    }
                }
            }
            for (u32 i = 0; i < stage.samplers.size(); ++i) {
                const auto s = stage.samplers[i].GetSharp(stage);
                std::printf("Trace %08x sampler %u: raw %016llx %016llx lod bias %.2f min %.2f max "
                            "%.2f mip filter %u min/mag %u/%u aniso %u perf_mip %u\n",
                            u32(stage.pgm_hash), i, static_cast<unsigned long long>(s.raw0),
                            static_cast<unsigned long long>(s.raw1), s.LodBias(), s.MinLod(),
                            s.MaxLod(), u32(s.mip_filter.Value()), u32(s.xy_min_filter.Value()),
                            u32(s.xy_mag_filter.Value()), u32(s.max_aniso.Value()),
                            u32(s.perf_mip.Value()));
            }
            std::fflush(stdout);
        }
    }
    // A late preparation worker should cost a local T# decode, not a full
    // image lookup per binding. Source descriptors from THIS packet only.
    // Samplers still use the original path. No stack pointers escape the call.
    const PreparedStage* sampler_source = prepared;
    static const bool local_sets = [] {
        const auto* env = std::getenv("BB_ELDEN_LOCAL_SETS");
        return !env || *env != '0';
    }();
    PreparedStage local{};
    boost::container::static_vector<AmdGpu::Image, TextureSet::MaxImages> local_images;
    std::array<u64, TextureSet::MaxImages> local_hashes;
    static const bool verify_hud=Er210::Enabled("BB_ELDEN_HUD210");
    const bool er_ui=verify_hud && !on_helper && BbSettings::Get().elden_ring &&
        stage.sw_stage==Shader::SwStage::Fragment && !stage.images.empty() &&
        stage.images.size()<=4 && !Regs().depth_control.depth_enable && !FrameCapture::Active() &&
        ((VideoCore::g_guest_frames.load(std::memory_order_relaxed) & 15u) == (stage.pgm_hash & 15u));
    if (BbStats::Enabled() && BbSettings::Get().elden_ring && !on_helper) Er210::stats.Tick(VideoCore::g_guest_frames.load(std::memory_order_relaxed));
    if (er_ui) {
        ++Er210::stats.hud;
        prepared=nullptr;
    }
    if (!er_ui && !prepared && local_sets && !on_helper && BbSettings::Get().elden_ring &&
        stage.sw_stage == Shader::SwStage::Fragment && !stage.images.empty() &&
        stage.images.size() <= TextureSet::MaxImages && !FrameCapture::Active() &&
        !upscaler->Enabled() && !scene_targets->Reduced() &&
        !BbToggle::Disabled(BbToggle::PreparedResources) &&
        !BbToggle::Disabled(BbToggle::TextureSetMemo) &&
        std::ranges::none_of(stage.images, [](const auto& image) {
            return image.is_written || image.is_depth || image.table_count ||
                image.mip_fallback_mode != Shader::MipStorageFallbackMode::None;
        })) {
        for (const auto& image : stage.images) {
            const auto i = local_images.size();
            local_images.push_back(image.GetSharp(stage));
            local_hashes[i] = ImageDescHash(local_images.back(), image);
        }
        local.image_sharps = local_images.data();
        local.image_hashes = local_hashes.data();
        local.num_images = static_cast<u32>(local_images.size());
        prepared = &local;
    }
    TextureSet* set_slot = nullptr;
    SetProbe probe;
    const bool set_hit = !er_ui && !on_helper &&
        BindTexturesFromSet(stage, prepared, first_image_idx, barrier, set_slot, probe);
    set_timing.outcome=set_hit?1:set_slot?0:-1;
    if (set_hit) {
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage.images.size(); ++i) {
            if (!scalar_writes.Append(set_writes, write_index, binding.unified,
                                      vk::DescriptorType::eSampledImage,
                                      &image_infos[first_image_idx + i], 1)) {
                auto& set_write = set_writes[write_index];
                set_write.dstSet = VK_NULL_HANDLE;
                set_write.dstBinding = binding.unified;
                set_write.dstArrayElement = 0;
                set_write.descriptorCount = 1;
                set_write.descriptorType = vk::DescriptorType::eSampledImage;
                set_write.pBufferInfo = nullptr;
                set_write.pImageInfo = &image_infos[first_image_idx + i];
            }
            ++write_index;
            ++binding.unified;
        }
        BindSamplers(stage, sampler_source, binding, write_index);
        return;
    }
    image_bindings.clear();
    image_binding_entries.clear();
    image_desc_overflow.clear();
    image_desc_storage.clear();
    ++bind_epoch;
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    bool set_ok = set_slot != nullptr;
    const bool elden_set = set_ok && BbSettings::Get().elden_ring;
    const u64 set_start_generation = elden_set ? texture_cache.RegistryGeneration() : 0;
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    const bool sample_proxies = !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Reduced();

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        // g2-arm64: a table of T#s the shader indexes (ImageResource::table_count): an array of
        // the entries' images, a null descriptor for an entry that is no valid T#.
        if (image_desc.table_count) [[unlikely]] {
            set_ok = false;
            for (u32 i = 0; i < image_desc.table_count; ++i) {
                const auto entry_sharp = image_desc.GetSharpAt(stage, i);
                const auto entry_fmt = entry_sharp.GetDataFmt();
                if (entry_sharp.Address() == 0 || entry_fmt == AmdGpu::DataFormat::FormatInvalid ||
                    !memory->IsValidGpuMapping(entry_sharp.Address(), 0) ||
                    !IsKnownFormat(entry_fmt, entry_sharp.GetNumberFmt())) {
                    image_bindings.emplace_back(VideoCore::ImageId{},
                                                &image_desc_storage.emplace_back());
                    image_binding_entries.push_back(nullptr);
                    binding_proxy_ok.push_back(false);
                    continue;
                }
                auto& entry = CachedImageDescEntry(entry_sharp, image_desc);
                auto& desc = image_desc_storage.emplace_back(entry.desc);
                auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
                image_binding_entries.push_back(nullptr);
                binding_proxy_ok.push_back(false);
                image_id = texture_cache.FindImage(desc);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id =
                        texture_cache.GetAssociatedDepth(*image, desc.view_info)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                image->binding.is_bound = 1u;
            }
            image_descriptor_array_sizes.push_back(image_desc.table_count);
            continue;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        // bbport: a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("BB_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings.emplace_back(VideoCore::ImageId{}, &image_desc_storage.emplace_back());
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Same as image_desc.NumBindings(stage), without fetching the T# again.
        const u32 num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? static_cast<u32>(tsharp.last_level - tsharp.base_level + 1)
                : 1u;
        const bool proxy_candidate = sample_proxies && num_bindings == 1 &&
                                     !image_desc.needs_native && !image_desc.is_written &&
                                     mip_fallback_mode == Shader::MipStorageFallbackMode::None;

        auto& desc_entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        // BB_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        for (auto i = 0; i < num_bindings; i++) {
            // bbport: a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered.
            if (identity_memo_enabled &&
                mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                desc_entry.found_generation == texture_cache.RegistryGeneration() &&
                !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
                desc_entry.pinned = bind_epoch;
                auto& [image_id, _] =
                    image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                texture_cache.MarkFound(image_id);
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(
                        *image, desc_entry.found_desc.view_info)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                }
                debug_native(*image);
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                }
                image->binding.is_bound = 1u;
                continue;
            }
            auto& desc = image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            image_id = TextureBindingMemo::FindImage(
                texture_cache, desc_entry, desc, bind_epoch, identity_memo_enabled,
                mip_fallback_mode == Shader::MipStorageFallbackMode::None);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id =
                    texture_cache.GetAssociatedDepth(*image, desc.view_info)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            debug_native(*image);
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < image_bindings.size(); ++binding_index) {
        auto& [image_id, desc_ptr] = image_bindings[binding_index];
        auto* memo_entry = image_binding_entries[binding_index];
        bool is_storage = desc_ptr->type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                const auto previous_binding = old_image.binding;
                old_image.binding = {};
                auto& rebind_desc = image_desc_storage.emplace_back(*desc_ptr);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                if (auto depth_id = texture_cache.GetAssociatedDepth(
                        texture_cache.GetImage(image_id), rebind_desc.view_info)) {
                    image_id = depth_id;
                }
                auto& replacement = texture_cache.GetImage(image_id);
                replacement.binding.is_bound = 1u;
                replacement.binding.force_general |= previous_binding.force_general;
                memo_entry = nullptr;
                set_ok = false;
            }

            const auto& desc = *desc_ptr;
            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            if (er_ui && !is_storage && !image.binding.is_target)
                texture_cache.CheckEldenAtlas(image_id);
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry && !BbSettings::Get().elden_ring
                                    ? &memo_entry->view_memo : nullptr, !on_helper);
            const auto binding = image.binding;
            if (is_storage && BbSettings::Get().elden_ring && stage.pgm_hash == 0x23a45031 &&
                stage.sw_stage == Shader::SwStage::Compute) {
                const auto& cs = CsRegs();
                if (EldenEffects::IsExposureReadbackDispatch(stage.pgm_hash,
                                                             cs.dim_x, cs.dim_y, cs.dim_z)) {
                    texture_cache.QueueExposureReadback(image_id);
                }
            }
            if (FrameCapture::RecordingNow()) {
                FrameCapture::Binding(stage.pgm_hash, binding_index, desc.info, image.info, image_view.info);
                // Bounded GPU readback of intermediate color resources before shader consumption.
                // No guest memory writes, no full-frame downloads, no normal-play overhead.
                const auto& info = image.info;
                const bool depth = info.props.is_depth;
                const auto actual_format = image.backing->image.image_ci.format;
                const u32 texel_bytes = depth
                    ? (actual_format == vk::Format::eD16Unorm || actual_format == vk::Format::eD16UnormS8Uint ? 2u : 4u)
                    : info.num_bits / 8;
                const u32 mip = image_view.info.range.base.level;
                const bool exposure_input = BbSettings::Get().elden_ring &&
                    stage.pgm_hash == 0xd2375388;
                if (!is_storage && !binding.is_target && !binding.force_general && image.SafeToDownload() &&
                    !info.props.is_block && info.num_samples == 1 && texel_bytes >= 1 &&
                    texel_bytes <= 16 && (!depth || LiverpoolToVK::IsFormatDepthCompatible(image_view.info.format)) &&
                    mip < info.resources.levels && image_view.info.range.base.layer == 0 &&
                    FrameCapture::ClaimReadback(info.guest_address,
                        (u64(info.pixel_format) << 32) | (u64(info.type) << 16) | mip |
                            (exposure_input ? u64{1} << 63 : 0),
                        depth || info.props.is_volume || info.size.height == 1 || exposure_input)) {
                    const u32 width = std::max(info.size.width >> mip, 1u);
                    const u32 height = std::max(info.size.height >> mip, 1u);
                    const u32 slices = info.props.is_volume ? std::max(info.size.depth >> mip, 1u) : 1u;
                    const u32 w = height == 1 ? std::min(width, 1024u) : std::min(width, 4u);
                    const u32 h = std::min(height, 4u);
                    const u32 d = std::min(slices, 4u);
                    const u32 bytes = w * h * d * texel_bytes;
                    const auto scratch = runtime.GetStagingPool().Request(bytes, VideoCore::MemoryType::HostCached, 16, true);
                    const vk::BufferImageCopy copy{
                        .bufferOffset = scratch.offset,
                        .imageSubresource = {depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor, mip, 0, 1},
                        .imageOffset = {s32((width - w) / 2), s32((height - h) / 2), s32((slices - d) / 2)},
                        .imageExtent = {w, h, d},
                    };
                    runtime.DownloadImage(&image, scratch.buffer, std::span{&copy, 1});
                    scheduler.DeferPriorityOperation([this, scratch, bytes, w, h, d, mip, actual_format, address = info.guest_address,
                                                       shader = stage.pgm_hash, slot = binding_index] {
                        scratch.Invalidate();
                        const auto* data = reinterpret_cast<const u8*>(scratch.mapped);
                        char hex[129]{};
                        constexpr char digits[] = "0123456789abcdef";
                        for (u32 i = 0; i < std::min(bytes, 64u); ++i) {
                            hex[2*i] = digits[data[i] >> 4]; hex[2*i+1] = digits[data[i] & 15];
                        }
                        std::printf("Frame GPU sample: shader=%016llx slot=%u addr=%#llx %s mip=%u %ux%ux%u bytes=%u hash=%016llx raw=%s\n",
                                    (unsigned long long)shader, slot, (unsigned long long)address,
                                    vk::to_string(actual_format).c_str(), mip, w, h, d, bytes,
                                    (unsigned long long)XXH3_64bits(data, bytes), hex);
                        runtime.GetStagingPool().FreeDeferred(scratch);
                    });
                }
            }

            // bbport: a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched).
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                !binding.is_target &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    image.usage.texture = 1u;
                    image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (set_ok && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, proxy->view, image.backing,
                                                   desc.view_info.range, true};
                    }
                    set_ok &= !elden_set;
                    ++proxy_samples;
                    continue;
                }
            }
            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                }
            } else {
                if (is_storage) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    auto new_layout = image.info.props.is_depth
                                          ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                          : vk::ImageLayout::eShaderReadOnlyOptimal;
                    // A depth image can be sampled while it is a read-only depth attachment.
                    // The descriptor must agree with the attachment's actual layout, including
                    // the mixed depth-read/stencil-write case, before BeginRendering.
                    if (image.info.props.is_depth && binding.is_target &&
                        db_desc.first == image_id && !db_desc.second.view_info.is_storage) {
                        new_layout = !image.info.props.has_stencil
                                         ? vk::ImageLayout::eDepthReadOnlyOptimal
                                     : Regs().depth_control.stencil_enable
                                         ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                         : vk::ImageLayout::eDepthStencilReadOnlyOptimal;
                    }
                    bool read_only_target = false;
                    if (BbSettings::Get().elden_ring && image.info.props.is_depth &&
                        binding.is_target && db_desc.first == image_id &&
                        image.info.resources == VideoCore::SubresourceExtent{} &&
                        image.backing->subresource_states.empty()) {
                        const auto& depth_regs = Regs();
                        const bool clear = depth_regs.depth_render_control.depth_clear_enable ||
                            texture_cache.IsMetaCleared(depth_regs.depth_htile_data_base.GetAddress(),
                                                       db_desc.second.view_info.range.base.layer);
                        read_only_target = VideoCore::ImageBarrierState::UseStoreNone(
                            true, !upscaler->Enabled() && !binding.force_general,
                            depth_regs.depth_buffer.DepthValid(), db_desc.second.view_info.is_storage,
                            image.info.props.has_stencil && depth_regs.depth_control.stencil_enable,
                            clear, depth_regs.depth_render_control.stencil_clear_enable, new_layout);
                    }
                    // PrepareRenderState marked the target before this first sampled read.
                    // Cover both consumers in its original RAW, before BeginRenderingFull
                    // and the shared FlushBarriers. The stage scope is unchanged.
                    barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        VideoCore::ImageBarrierState::SampledDepthAccess(read_only_target),
                        image_view.info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // bbport: the display pass reads the upscaled frame (scaled presets).
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
            }
            image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (set_ok && binding_index < resolved.size()) {
                resolved[binding_index] = {image_id, *image_view.image_view, image.backing,
                                           elden_set ? image_view.info.range : desc.view_info.range};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
                if (elden_set) {
                    set_ok &= EldenImageCache::IsExactColorLookup(desc) && !image.depth_id &&
                              !image.scene_proxy &&
                              !image.info.props.is_depth && !image.info.props.has_stencil &&
                              VideoCore::ImageLookup::IsPerfectMatch(image.info, desc.info,
                                                                     desc.view_info.type, true);
                }
            }
        }
    }
    if (elden_set && (set_start_generation != texture_cache.RegistryGeneration() ||
                      std::ranges::any_of(std::span{resolved}.first(stage.images.size()),
                                          [](const auto& entry) { return !entry.id; }))) {
        set_ok = false;
    }
    if (set_ok && image_bindings.size() == stage.images.size()) {
        // Remember the set: the same T#s resolve the same way while no image is (un)registered.
        set_slot->key = probe.key;
        set_slot->stage = &stage;
        std::copy_n(prepared->image_hashes, stage.images.size(), set_slot->hashes.begin());
        if (probe.bucket) probe.bucket->Commit(probe.way, probe.key);
        set_slot->generation = texture_cache.RegistryGeneration();
        set_slot->scene_generation = scene_targets->Generation();
        set_slot->count = static_cast<u32>(stage.images.size());
        std::copy_n(resolved.begin(), set_slot->count, set_slot->entries.begin());
        if (elden_set) {
            if (!set_slot->exact_sharps) {
                set_slot->exact_sharps = std::make_unique<std::array<AmdGpu::Image, TextureSet::MaxImages>>();
            }
            std::memcpy(set_slot->exact_sharps->data(), prepared->image_sharps,
                        set_slot->count * sizeof(AmdGpu::Image));
        }
    } else if (set_slot && (!probe.bucket || set_slot->key == probe.key)) {
        set_slot->key = 0;
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& desc = *image_bindings[image_binding_idx].second;
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!scalar_writes.Append(set_writes, write_index, binding.unified,
                                  is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage,
                                  &image_infos[image_info_idx], array_size)) {
            auto& set_write = set_writes[write_index];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = array_size;
            set_write.descriptorType =
                is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
            set_write.pBufferInfo = nullptr;
            set_write.pImageInfo = &image_infos[image_info_idx];
        }
        ++write_index;

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    BindSamplers(stage, sampler_source, binding, write_index);
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index) {
    // Only cache non-custom samplers in the Elden single-owner binding path.
    // Every new GC epoch performs the normal lookup/LRU touch again.
    static const bool memo = [] {
        const auto* env = std::getenv("BB_ELDEN_SAMPLER_MEMO");
        return !env || *env != '0';
    }();
    const bool epoch_memo = memo && BbSettings::Get().elden_ring && !FrameCapture::Active();
    AmdGpu::Sampler prev{};
    vk::Sampler last_handle{};
    float last_bias = 0;
    bool last_depth = false;
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        // Preserve the guest's mip interpolation, anisotropy and minification.
        // Prepared and live descriptors must reach both cache levels unchanged.
        const auto ssharp =
            prepared ? prepared->sampler_sharps[sampler_index] : sampler.GetSharp(stage);
        const float bias = sampler.is_depth ? 0.0f : sampler_lod_bias;
        if (!elden_material || !last_handle || last_depth != sampler.is_depth ||
            last_bias != bias || !(prev == ssharp) ||
            ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom) {
            const auto resolve = [&] {
                return texture_cache.GetSampler(ssharp, Regs().ta_bc_base, sampler.is_depth, bias);
            };
            if (epoch_memo && ssharp.border_color_type.Value() != AmdGpu::BorderColor::Custom) {
                last_handle = elden_sampler_memo.Get(
                    EldenCpu::MakeSamplerKey(ssharp, bias, bool(sampler.is_depth)),
                    texture_cache.SamplerEpoch(), resolve);
            } else {
                last_handle = resolve();
            }
            last_depth = sampler.is_depth;
            last_bias = bias;
            prev = ssharp;
        }
        image_infos.emplace_back(last_handle, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        if (!scalar_writes.Append(set_writes, write_index, binding.unified,
                                  vk::DescriptorType::eSampler,
                                  &image_infos.back(), 1)) {
            auto& set_write = set_writes[write_index];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eSampler;
            set_write.pBufferInfo = nullptr;
            set_write.pImageInfo = &image_infos.back();
        }
        ++write_index;
        ++binding.unified;
    }
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = key.motion_vectors;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    std::memcpy(&sig.depth_control, &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    return sig;
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                                     u32 first_image_idx, bool& barrier, TextureSet*& slot, SetProbe& probe) {
    const u32 count = static_cast<u32>(stage.images.size());
    const bool elden = BbSettings::Get().elden_ring;
    static const bool elden_exact_sets = [] {
        const char* env = std::getenv("BB_ELDEN_TEXTURE_SET_AB");
        return !env || env[0] != '0';
    }();
    if ((elden && (!elden_exact_sets || upscaler->Enabled() || scene_targets->Reduced() ||
                   stage.sw_stage == Shader::SwStage::Compute)) ||
        !prepared || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        return false;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None ||
            image.table_count) {
            return false;
        }
    }
    const bool prehashed=elden && Er210::Fast() && prepared->er_set_key && count==prepared->num_images;
    if (prehashed) ++Er210::stats.keys;
    u64 key = prehashed ? prepared->er_set_key : XXH3_64bits_withSeed(prepared->image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage));
    key |= 1; // 0 marks an empty slot
    // Bit zero is reserved above, so use the next 15 bits for the slot.
    static const bool expanded = [] {
        const char* env = std::getenv("BB_ELDEN_SET_INDEX");
        return !env || *env != '0';
    }();
    static const bool associative = [] {
        const char* env = std::getenv("BB_ELDEN_SET_WAYS");
        return !env || *env != '0';
    }();
    auto index = EldenPerf::SetIndex(key, elden && expanded) % texture_sets.size();
    probe.key = key;
    if (elden && associative && expanded) {
        auto& bucket = set_directory[index / 4];
        probe.bucket = &bucket;
        probe.way = bucket.Probe(key);
        index = (index / 4) * 4 + probe.way;
    }
    auto& set = texture_sets[index];
    slot = &set;
    u64 generation = texture_cache.RegistryGeneration();
    const bool key_match = set.key == key && set.stage == &stage && set.count == count &&
                           set.scene_generation == scene_targets->Generation() &&
                           std::equal(set.hashes.begin(), set.hashes.begin() + count,
                                      prepared->image_hashes) &&
                           (!elden || (set.exact_sharps &&
                            std::memcmp(set.exact_sharps->data(), prepared->image_sharps,
                                        count * sizeof(AmdGpu::Image)) == 0));
    bool regional=false;
    static const bool regional_sets=[] {
        const char* env=std::getenv("BB_ELDEN_TEXTURE_SET_REGIONAL");
        return !env || env[0]!='0';
    }();
    if(elden && regional_sets && key_match && set.generation!=generation && set.generation!=~0ull) {
        if(BbStats::Enabled())BbStats::elden_texture_set_regional_checks.fetch_add(1,std::memory_order_relaxed);
        BbStats::Timer regional_timer{BbStats::t_elden_texture_set_regional};
        regional=texture_cache.ValidateExactTextureSetEpochs(
            std::span<const TextureSetEntry>{set.entries.data(),count},set.generation,generation);
    }
    const bool match=key_match && (set.generation==generation || regional);
    if (!match) {
        ++texture_set_why[set.key != key ? 0 : set.generation != generation ? 1 : 3];
        ++texture_set_misses;
        if (elden && BbStats::Enabled()) {
            BbStats::elden_texture_set_misses.fetch_add(1, std::memory_order_relaxed);
            if (set.key == key && set.stage == &stage && set.count == count &&
                set.generation != generation)
                BbStats::elden_texture_set_generation_misses.fetch_add(1, std::memory_order_relaxed);
        }
        // Delay replacement until the full binding path proves cacheability.
        if (set.key == key) set.generation = ~0ull;
        return false;
    }
    // All images are validated before mutating the bindings. Only borrow
    // pointers in the serial native path if every transition is a no-op.
    static const bool shortcut = Er210::Enabled("BB_ELDEN_NATIVE_READ223");
    bool native = shortcut && elden && Er210::Fast() && EldenCandidate::Graphics();
    std::array<VideoCore::Image*, TextureSet::MaxImages> live;
    // Every image still has the backing its view belongs to and needs no refresh.
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        auto& image = texture_cache.GetImage(entry.id);
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
        if ((elden && (image.depth_id || image.binding.force_general ||
                       !memory->IsValidGpuMapping(prepared->image_sharps[i].Address(), 0))) ||
            image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels)
                         : image.scene_proxy && proxies_on) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            if (elden && BbStats::Enabled()) BbStats::elden_texture_set_misses.fetch_add(1, std::memory_order_relaxed);
            set.generation = ~0ull;
            return false;
        }
        if (native) {
            live[i] = &image;
            native = !entry.proxy && Elden223::SameNativeRead(image,
                vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eShaderRead);
        }
    }
    // The same checks as the old fast path have now passed. A registry change
    // during the regional verification cannot be promoted to a fresh epoch.
    if(regional && texture_cache.RegistryGeneration()!=generation) {
        ++texture_set_misses;
        ++texture_set_why[1];
        if(BbStats::Enabled())BbStats::elden_texture_set_misses.fetch_add(1,std::memory_order_relaxed);
        set.generation=~0ull;
        return false;
    }
    if(regional)set.generation=generation;
    ++texture_set_hits;
    if (elden && BbStats::Enabled()) {
        auto& stats = BbStats::LocalBinds();
        stats.regional += regional;
        ++stats.textures;
        stats.images += count;
    }
    slot = nullptr;
    if (native) {
        ++Er210::stats.native_sets;
        Er210::stats.native_images += count;
        // HelperEligible excludes Elden. GetImage above already touched the
        // LRU. No registration, allocation of images or transition in this loop.
        for (u32 i = 0; i < count; ++i) {
            const auto& entry = set.entries[i];
            if (!entry.id) {
                image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
                continue;
            }
            auto& image = *live[i];
            image.tick_accessed_last = scheduler.CurrentTick();
            image.binding.is_bound = 1u;
            bound_images.emplace_back(entry.id);
            image.usage.texture = 1u;
            ++Er210::stats.readonly;
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view, vk::ImageLayout::eShaderReadOnlyOptimal);
        }
        return true;
    }
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        texture_cache.MarkFound(entry.id);
        auto& image = texture_cache.GetImage(entry.id);
        image.binding.is_bound = 1u;
        bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (entry.proxy) {
            image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        barrier |= runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                   vk::AccessFlagBits2::eShaderRead, entry.range);
        image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    (void)first_image_idx;
    return true;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    // bbport: RenderStateMemo (see BeginMemo).
    const bool memo_on = !BbToggle::Disabled(BbToggle::RenderStateMemo) && !FrameCapture::Active();
    if (BbStats::enabled && ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        std::printf("Render state memo: %llu hits, %llu misses; texture sets: %llu hits, %llu "
                    "misses\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_misses));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3]);
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
    }
    BeginSignature signature;
    if (memo_on) {
        signature = MakeBeginSignature(pipeline);
        const auto& regs = Regs();
        bool usable = begin_memo.valid && scheduler.IsRenderingWithAttachments(begin_memo.state) &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      signature == begin_memo.signature;
        for (const auto id : signature.ids) {
            if (usable && id) {
                const auto& image = texture_cache.GetImage(id);
                usable = !image.binding.is_bound && !image.binding.needs_rebind;
            }
        }
        if (usable) {
            ++begin_memo_hits;
            attachment_feedback_loop = false;
            push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    if (memo_on && !attachment_feedback_loop) {
        // (is_clear of the depth attachment shares its bytes with has_depth.)
        bool clears = state.depth_stencil_attachment.depth_clear ||
                      state.depth_stencil_attachment.stencil_clear;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            clears |= state.color_attachments[i].is_clear != 0;
        }
        if (!clears) {
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), state, push_data.scene_size,
                          target_scale};
        }
    }
    return state;
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    attachment_feedback_loop = false;
    using VulkanUpscalerTarget = TemporalUpscaler::Target;
    VulkanUpscalerTarget redirect{};
    bool color_redirected = false, depth_redirected = false;
    std::pair<u32, u32> guest_extent{1, 1};
    std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask & 0x7f) >= 5 && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) scene_started = true;
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the
    // same image through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // BB_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the
    // native size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = BbToggle::Disabled(BbToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    std::optional<SceneResolution::Size> pass_size;
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) pass_size = proxy;
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
            if (!scene_targets->Eligible(image) || image.binding.is_bound ||
                image.binding.needs_rebind || desc.view_info.range.base.layer ||
                !same_size(image, desc.view_info.range.base.level)) reduced = false;
            if (debug_pass) {
                why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, scene_targets->Eligible(image),
                                   u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                                   desc.view_info.range.base.level,
                                   desc.view_info.range.base.layer);
            }
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          texture_cache.GetImage(db_desc.first).binding.is_bound ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    push_data.scene_size = reduced ? SceneResolution::Pack(scene_targets->Size()) : 0;
    if (BbStats::enabled) {
        BbStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        BbStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
            image->binding.is_target = 1u;
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (reduced) {
            // The native image is resolved lazily when a shader/copy actually reads it.
        } else if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_image_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_image_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            color_redirected = upscaler->RedirectColor(image_id, desc.view_info, redirect);
            if (color_redirected) {
                guest_extent = {image->info.size.width, image->info.size.height};
                original_color = {attachment.image_view, attachment.image_layout};
                attachment.image_view = redirect.view;
                attachment.image_layout = redirect.layout;
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        if (texture_cache.GetImage(image_id).binding.needs_rebind) {
            last_targets[AmdGpu::NUM_COLOR_BUFFERS].generation = ~0ULL;
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            db_desc.first = image_id;
            texture_cache.GetImage(image_id).binding.is_target = 1u;
        }
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto writable_layout = has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                 : vk::ImageLayout::eDepthAttachmentOptimal;
        auto new_layout = desc.view_info.is_storage
                              ? writable_layout
                          : stencil_write
                              ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                          : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                        : vk::ImageLayout::eDepthReadOnlyOptimal;
        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment = {};
        attachment.image_view = *image_view.image_view;
        attachment.has_depth = regs.depth_buffer.DepthValid();
        attachment.has_stencil = regs.depth_buffer.StencilValid();
        attachment.depth_clear = attachment.has_depth && is_depth_clear;
        attachment.stencil_clear = attachment.has_stencil && is_stencil_clear;
        if (attachment.depth_clear) attachment.clear_value[0] = std::bit_cast<u32>(regs.depth_clear);
        if (attachment.stencil_clear) attachment.clear_value[1] = regs.stencil_clear;

        static const bool continue_depth = [] {
            const char* env = std::getenv("BB_ELDEN_KEEP_DEPTH_SCOPE");
            return !env || env[0] != '0';
        }();
        // A read-only depth test may still use the attachment layout of the open
        // render instance. Keep its existing STORE operation and the tile data.
        // BindTextures has already identified any use of this image as a descriptor.
        static const bool other_depth = [] {
            const auto* env = std::getenv("BB_ELDEN_KEEP_COLOR_SCOPE");
            return !env || *env != '0';
        }();
        const bool exact_color = other_depth && BbSettings::Get().elden_ring &&
            state.num_color_attachments && !FrameCapture::Active();
        if (continue_depth && (pipeline->IsEldenGbuffer() || exact_color) &&
            !reduced && !upscaler->Enabled() &&
            !attachment_feedback_loop && !image.binding.is_bound && !image.binding.force_general &&
            !needs_barrier && !needs_image_barrier && !runtime.HasImageBarriers() &&
            !is_depth_clear && !is_stencil_clear && attachment.has_depth &&
            VideoCore::ImageBarrierState::ReadOnlyDepthLayout(new_layout) &&
            image.backing->subresource_states.empty() && image.backing->state.layout == writable_layout) {
            attachment.image_layout = writable_layout;
            if (scheduler.IsRenderingWith(state)) new_layout = writable_layout;
        }

        auto stages = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                      vk::PipelineStageFlagBits2::eLateFragmentTests;
        const bool store_none = VideoCore::ImageBarrierState::UseStoreNone(
            BbSettings::Get().elden_ring,
            !reduced && !upscaler->Enabled() && !image.binding.force_general &&
                VideoCore::ImageBarrierState::SampledDepthScopeReady(
                    image.binding.is_bound, new_layout, image.backing->state,
                    image.info.resources, !image.backing->subresource_states.empty()),
            regs.depth_buffer.DepthValid(), desc.view_info.is_storage, stencil_write,
            is_depth_clear, is_stencil_clear, new_layout);
        // A STORE operation can write even when depth writes are disabled.
        // Remove write access only together with an explicitly NONE-store pass.
        vk::AccessFlags2 access = vk::AccessFlagBits2::eDepthStencilAttachmentRead;
        if (!store_none) {
            access |= vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        } else {
            state.depth_store_op = state.stencil_store_op = vk::AttachmentStoreOp::eNone;
        }
        if (image.binding.is_bound) {
            stages |= vk::PipelineStageFlagBits2::eAllGraphics;
            access |= vk::AccessFlagBits2::eShaderRead;
            if (store_none && BbStats::Enabled()) {
                BbStats::depth_sampled_readonly_draws.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!reduced) needs_image_barrier |= runtime.Transit(&image, new_layout, stages, access,
                                                        image_view.info.range);
        if (FrameCapture::RecordingNow() && image.binding.is_bound) {
            FrameCapture::Note(fmt::format("\n  depth feedback addr {:#x} layout {} depthwrite {} stencil {}",
                image.info.guest_address, vk::to_string(new_layout), desc.view_info.is_storage,
                bool(regs.depth_control.stencil_enable)).c_str());
        }

        attachment.image_layout = image.backing->state.layout;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
        }
        image.usage.depth_target = true;
        if (upscaler->Enabled()) {
            VulkanUpscalerTarget depth_redirect;
            depth_redirected = upscaler->RedirectDepth(image_id, depth_redirect);
            if (depth_redirected) {
                guest_extent = {image.info.size.width, image.info.size.height};
                attachment.image_view = depth_redirect.view;
                attachment.image_layout = depth_redirect.layout;
                redirect = depth_redirect;
            }
        }
    } else {
        state.depth_stencil_attachment = {};
    }

    // bbport: a pass drawn into the upscaler's output-size images (UI, display pass): every
    // attachment must be redirected, viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    if (color_redirected || depth_redirected) {
        u32 color_targets = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            color_targets += state.color_attachments[cb].image_view ? 1 : 0;
        }
        const bool has_depth = bool(db_desc.first);
        if ((color_targets > 0 && !color_redirected) || (has_depth && !depth_redirected) ||
            color_targets > 1) {
            static u32 warned = 0;
            if (warned < 8) {
                ++warned;
                const auto describe = [&](VideoCore::ImageId id) {
                    if (!id) {
                        return std::string{"-"};
                    }
                    const auto& info = texture_cache.GetImage(id).info;
                    return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                       info.size.height, vk::to_string(info.pixel_format));
                };
                std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                            "targets)\n",
                            color_redirected ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                            depth_redirected ? "yes" : "no", describe(db_desc.first).c_str(),
                            state.num_color_attachments);
            }
            if (color_redirected) {
                state.color_attachments[0].image_view = original_color.first;
                state.color_attachments[0].image_layout = original_color.second;
            }
            if (depth_redirected) {
                auto& depth_image = texture_cache.GetImage(db_desc.first);
                state.depth_stencil_attachment.image_view =
                    *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
                state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
            }
        } else {
            state.width = redirect.width;
            state.height = redirect.height;
            // The UI movie viewport is now 1920x1080 even when the scene is 960x540.
            // A native viewport (or native window-space UI vertices) must not be doubled
            // again. The final display copy still uses the guest render-size coordinates.
            const auto& viewport = regs.viewports[0];
            const bool native_coordinates = redirect.native_ui &&
                (UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2) ||
                 (regs.IsClipDisabled() && !regs.viewport_control.xscale_enable &&
                  !regs.viewport_control.yscale_enable));
            target_scale = UiComposition::Scale(guest_extent.first, guest_extent.second,
                                                redirect.width, redirect.height,
                                                native_coordinates);
        }
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / 1920).
        const auto size = scene_targets->Size();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        target_scale = {float(size.width) / 1920.0f, float(size.height) / 1080.0f};
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, AmdGpu::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth =
            db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    // bbport: object motion vector attachment of G-buffer pipelines.
    if (key.motion_vectors) {
        object_motion->Attach(state, state.width, state.height);
    }
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = CbExtent(0);
    const auto& mrt1_hint = CbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{Regs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{Regs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 Regs().color_buffers[0].Address(),
                                 Regs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = Regs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = Regs().depth_view.slice_start;
    sub_range.extent.layers = Regs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    DrainDrawPipe();
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    DrainDrawPipe();
    if (num_bytes == 0 || (dst == src && dst_gds == src_gds)) {
        return;
    }
    if (const VAddr watch = WatchedGpuWrite(); watch && !dst_gds && dst < watch + 0x1000 && watch < dst + num_bytes) {
        static std::atomic<u32> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 20) {
            std::printf("Watch: DMA copy 0x%llx <- 0x%llx (%u bytes), dst gpu modified %d, src gpu "
                        "modified %d\n", static_cast<unsigned long long>(dst),
                        static_cast<unsigned long long>(src), num_bytes,
                        int(buffer_cache.IsRegionGpuModified(dst, num_bytes)),
                        int(!src_gds && buffer_cache.IsRegionGpuModified(src, num_bytes)));
        }
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    if (!dst_gds) {
        // Materialize the source first. An overlapping destination can invalidate a view
        // that the source needs for its image-to-buffer conversion.
        texture_cache.InvalidateMemoryFromGPU(dst, num_bytes, true);
    }
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks, bool write_fault) {
    {
        BbStats::Timer timer{BbStats::t_fault_drain};
        DrainDrawPipe();
    }
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    {
        BbStats::Timer timer{BbStats::t_fault_buffer};
        buffer_cache.InvalidateMemory(addr, size, assume_locks, write_fault);
    }
    {
        BbStats::Timer timer{BbStats::t_fault_texture};
        texture_cache.InvalidateMemory(addr, size);
    }
    return true;
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks) {
    const bool elden = BbSettings::Get().elden_ring;
    if (elden) BbStats::SampleFault(addr);
    const bool combined = elden && (addr & 4095) <= 4096 - 8;
    if (!InvalidateMemory(addr, 8, assume_locks, combined)) {
        return false;
    }
    if (!combined) buffer_cache.ExtendWriteFault(addr);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::OnGuestFlip() {
    // The age of GPU data in the buffer cache's pages (BufferCache::InvalidateMemory).
    VideoCore::g_guest_frames.fetch_add(1, std::memory_order_relaxed);
    if (StaleCheckEnabled()) {
        CheckComputeOutputs();
        auto& t = Stale();
        t.slots.clear();
        ++t.frames;
    }
}

void Rasterizer::CheckComputeOutputs() {
    static const u64 every = [] {
        const char* env = std::getenv("BB_OUTPUT_CHECK");
        return env ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    if (!every || !StaleCheckEnabled()) {
        return;
    }
    static u64 checked = 0, reports = 0;
    if (Stale().frames % every) {
        return;
    }
    auto& t = Stale();
    VAddr low = ~VAddr{0}, high = 0;
    for (const auto& slot : t.slots) {
        low = std::min(low, slot.start);
        high = std::max(high, slot.end);
    }
    if (high <= low || !memory->IsValidGpuMapping(low, high - low)) {
        return;
    }
    // GPU-written vertices only exist on the GPU: copied back first (waits for the GPU).
    buffer_cache.ReadMemory(low, high - low, false, true);
    for (const auto& [start, end, stride, cs_hash, input] : t.slots) {
        if (stride < 12) {
            continue;
        }
        ++checked;
        u32 bad = 0, zero = 0, first = ~0u, count = 0;
        float sample[3]{};
        // Interleaved vertices, the position first (U3's deformed vertex streams).
        for (VAddr a = start; a + stride <= end; a += stride, ++count) {
            const auto* f = reinterpret_cast<const float*>(a);
            const bool insane = !(std::fabs(f[0]) < 1e5f && std::fabs(f[1]) < 1e5f &&
                                  std::fabs(f[2]) < 1e5f);
            const bool is_zero = f[0] == 0.0f && f[1] == 0.0f && f[2] == 0.0f;
            if ((insane || is_zero) && first == ~0u) {
                first = count;
                std::memcpy(sample, f, sizeof(sample));
            }
            bad += insane;
            zero += is_zero;
        }
        if ((bad || zero) && reports++ < 300) {
            std::printf("Output check: frame %llu cs %08x slot %#llx (%u vertices, stride %u): %u "
                        "impossible, %u zero, first at %u (%g %g %g) (%llu slots checked)\n",
                        static_cast<unsigned long long>(t.frames), cs_hash,
                        static_cast<unsigned long long>(start), count, stride, bad, zero, first,
                        sample[0], sample[1], sample[2], static_cast<unsigned long long>(checked));
        }
    }
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    // bbport: guest threads unmap memory (games that move their pages do it hundreds of times
    // per level load). The caches are changed on the command processor thread, between draws:
    // a texture freed while that thread was preparing a draw with it reached the GPU destroyed
    // (device lost reading an invalid address).
    const auto unmap = [this, addr, size] {
        DrainDrawPipe();
        buffer_cache.InvalidateMemory(addr, size, true);
        texture_cache.UnmapMemory(addr, size);
    };
    if (AmdGpu::Liverpool::OnProcessorThread()) {
        unmap();
    } else {
        liverpool->SendCommand<true>(unmap);
    }
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    if (draw_state_memo.Refresh(&Regs() == &pipe_regs, target_scale, draw_jitter, is_indexed)) {
        UpdateViewportScissorState();
        UpdateDepthStencilState();
        UpdatePrimitiveState(is_indexed);
        UpdateRasterizationState();
    }
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    // Reissue the guest winding and depth state unchanged. Never force
    // two-sided rendering or disable depth writes to reveal missing geometry.
    if (BbSettings::Get().elden_ring && Er210::GeometryReplay() && !FrameCapture::Active()) {
        auto& dirty = dynamic_state.dirty_state;
        dirty.cull_mode = dirty.front_face = dirty.rasterizer_discard_enable = true;
        dirty.depth_test_enabled = dirty.depth_write_enabled = dirty.depth_compare_op = true;
        ++Er210::stats.geometry;
        if (pipeline->IsEldenGbuffer()) {
            const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            Er210::geometry_log.Add(vs ? u32(vs->pgm_hash) : 0, ps ? u32(ps->pgm_hash) : 0,
                u32(dynamic_state.cull_mode), dynamic_state.front_face == vk::FrontFace::eClockwise,
                dynamic_state.rasterizer_discard_enable);
        }
    }
    dynamic_state.CommitWith(instance.IsDepthBoundsSupported(),
                             instance.IsDynamicColorWriteMaskSupported(),
                             instance.IsAttachmentFeedbackLoopLayoutSupported(),
                             [&](auto&& command) { scheduler.RecordGuest(std::move(command)); });
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = Regs();

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            // bbport: sub-pixel jitter of scene geometry for the temporal upscaler; the same
            // shift as jittering the projection.
            viewport.x = (xoffset - xscale) * target_scale[0] + draw_jitter[0];
            viewport.y = (yoffset - yscale) * target_scale[1] + draw_jitter[1];
            viewport.width = xscale * 2.0f * target_scale[0];
            viewport.height = yscale * 2.0f * target_scale[1];
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        if (target_scale[0] != 1.0f || target_scale[1] != 1.0f) {
            const auto scale = [](s32 v, float f) { return s32(std::lround(float(v) * f)); };
            const s32 x0 = scale(vp_scsr.top_left_x, target_scale[0]);
            const s32 y0 = scale(vp_scsr.top_left_y, target_scale[1]);
            const s32 x1 = scale(vp_scsr.top_left_x + s32(vp_scsr.GetWidth()), target_scale[0]);
            const s32 y1 = scale(vp_scsr.top_left_y + s32(vp_scsr.GetHeight()), target_scale[1]);
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {u32(std::max(x1 - x0, 0)), u32(std::max(y1 - y0, 0))},
            });
        } else {
            scissors.push_back({
                .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
                .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
            });
        }
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#if defined(__linux__) || defined(_WIN32)
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan

namespace Vulkan {

void Rasterizer::ObserveInstanceDraw(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto& window = instance_window;
    const auto t = std::exchange(instance_trace, InstanceTrace{});
    if (instance_seen_rendering && state.width==1280 && state.height==720 && state.num_color_attachments>=3 &&
        scheduler.WillBeginRendering(state)) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        const auto vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        auto& g = window.groups[ps && u32(ps->pgm_hash)==0xb572822e ? 0 :
            ps && u32(vs)==0x3e561c71 && u32(ps->pgm_hash)==0x9c0e8998 ? 1 : 2];
        ++g.opens;
        bool clear = state.depth_stencil_attachment.depth_clear || state.depth_stencil_attachment.stencil_clear;
        for (unsigned i=0;i<state.num_color_attachments;++i) clear |= state.color_attachments[i].is_clear!=0;
        auto old = scheduler.GetRenderState();
        if (!clear && (old==state || ContinueClearedRenderState(old,state))) {
            ++g.same;
            if (t.output) {
                ++g.previous;
                g.scope += t.open;
                const bool moved = t.tick!=scheduler.CurrentTick();
                g.moved += moved;
                g.vertex += t.vertex;
                g.merged += t.merged;
                g.outside += t.outside;
                g.index += t.index;
                g.shader += t.shader;
                g.indirect += t.indirect;
                g.args += t.args;
                g.bounded += t.eligible_shape && t.open && !moved && t.vertex && !t.outside &&
                             !t.index && !t.indirect && !t.shader && !t.args;
            }
        }
    }
    instance_seen_rendering = true;
    if ((++window.draws & 255u)!=0) return;
    const auto now = std::chrono::steady_clock::now();
    if (now-window.start<std::chrono::seconds(5)) return;
    for (unsigned i=0;i<3;++i) {
        const auto& g=window.groups[i];
        std::printf("Elden input ranges %s opens=%lu same=%lu prev45=%lu openAtCS=%lu changedTick=%lu "
                    "vertex=%lu overhang=%lu unproven=%lu index=%lu shader=%lu indirect=%lu args=%lu "
                    "bounded=%lu seconds=%.3f\n",
                    i==0?"b572822e":i==1?"3e561c71+9c0e8998":"rest",
                    (unsigned long)g.opens,(unsigned long)g.same,(unsigned long)g.previous,
                    (unsigned long)g.scope,(unsigned long)g.moved,(unsigned long)g.vertex,
                    (unsigned long)g.merged,(unsigned long)g.outside,(unsigned long)g.index,
                    (unsigned long)g.shader,(unsigned long)g.indirect,(unsigned long)g.args,
                    (unsigned long)g.bounded,std::chrono::duration<double>(now-window.start).count());
    }
    auto& v=scheduler.versions;
    std::printf("ER221 versions tested=%llu queued=%llu readRanges=%llu groups=%llu repeated=%llu rejectedRanges=%llu mode=%u enabled=%d\n",
                (unsigned long long)v.tested,(unsigned long long)v.queued,(unsigned long long)v.reads,
                (unsigned long long)v.boundaries,(unsigned long long)v.repeated,(unsigned long long)v.misses,
                EldenCandidate::Mode(),int(EldenCandidate::Enabled()));
    if (EldenCandidate::Instance239())
        std::printf("ER239 instance restores elided=%llu\n",(unsigned long long)v.elided);
    v.tested=v.queued=v.reads=v.boundaries=v.repeated=v.misses=v.elided=0;
    window = {};
}

void Rasterizer::BeginGuestRendering(const GraphicsPipeline* pipeline, RenderState& state) {
    PrepareEldenRendering(pipeline, state);
    MarkPass(pipeline, state);
    if (BbStats::Enabled() && (EldenCandidate::Mode() || EldenCandidate::Instance239()) &&
        BbSettings::Get().elden_ring) ObserveInstanceDraw(pipeline,state);
    else instance_trace = {};
    static const bool enabled = [] {
        const auto* env = std::getenv("BB_ELDEN_D16_ORDER");
        return !env || *env != '0';
    }();
    vk::Image target{};
    if (enabled && BbSettings::Get().elden_ring && !state.num_color_attachments &&
        state.depth_stencil_attachment.has_depth && db_desc.first &&
        !upscaler->Enabled() && target_scale[0] == 1.0f && target_scale[1] == 1.0f &&
        scheduler.WillBeginRendering(state)) {
        const auto& image = texture_cache.GetImage(db_desc.first);
        if (image.info.pixel_format == vk::Format::eD16Unorm) target = image.GetImage();
    }
    static const bool bounded = Er210::Enabled("BB_ELDEN_BOUNDS216");
    const bool native_load_scope = bounded && EldenPair::Use() && BbSettings::Get().elden_ring &&
        state.num_color_attachments && state.width == 1280 && state.height == 720 &&
        state.num_layers == 1 && pipeline->GetGraphicsKey().num_samples == 1 &&
        !upscaler->Enabled() && !scene_targets->Reduced() && !attachment_feedback_loop &&
        !FrameCapture::Active() && !g_gpu_checkpoints && !Trail::Active(scheduler);
    scheduler.BeginRendering(state, target, native_load_scope);
}

void Rasterizer::PrepareEldenRendering(const GraphicsPipeline* pipeline, RenderState& state) {
    if (!BbSettings::Get().elden_ring || attachment_feedback_loop) return;
    // Load-op clears happen once. Continue only identical attachments/layouts
    // and store ops, without another clear, including depth and other color passes.
    scheduler.ContinueClearedRendering(state);
    static const bool enabled = [] {
        // Restrict LOAD/STORE scopes only. Clears still cover the complete atlas.
        const char* env = std::getenv("BB_ELDEN_SHADOW_AREA");
        return !env || env[0] != '0';
    }();
    if (!enabled || state.depth_store_op != vk::AttachmentStoreOp::eStore ||
        state.width != 4096 || state.height != 4096 ||
        state.num_color_attachments != 0 || state.num_layers != 1 ||
        !state.depth_stencil_attachment.has_depth ||
        state.depth_stencil_attachment.has_stencil ||
        state.depth_stencil_attachment.depth_clear ||
        state.depth_stencil_attachment.stencil_clear ||
        pipeline->GetGraphicsKey().depth_samples != 1 || !db_desc.first ||
        upscaler->Enabled() || target_scale[0] != 1.0f || target_scale[1] != 1.0f) {
        return;
    }
    const auto& image = texture_cache.GetImage(db_desc.first);
    if (image.info.pixel_format != vk::Format::eD16Unorm || image.binding.is_bound ||
        image.binding.force_general) return;
    scheduler.SelectShadowArea(state);
}

void Rasterizer::MarkPass(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto* profiler = GpuProfiler::Get();
    if (!profiler || !scheduler.WillBeginRendering(state)) {
        return;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 6> parts{};
    parts[0] = state.width | u64(state.height) << 32;
    parts[1] = vs.pgm_hash;
    parts[2] = ps ? ps->pgm_hash : 0;
    parts[3] = db_desc.first ? u64(texture_cache.GetImage(db_desc.first).info.pixel_format) : 0;
    for (u32 cb = 0; cb < state.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        parts[4 + cb] = cb_descs[cb].first
                            ? u64(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format) + 1
                            : 0;
    }
    const u64 key = XXH3_64bits(parts.data(), sizeof(parts));
    profiler->Mark(key, [&] {
        std::string targets;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            targets += cb_descs[cb].first
                           ? vk::to_string(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format)
                           : std::string{"-"};
            targets += ' ';
        }
        return fmt::format("pass {}x{} [{}] depth {} vs {:016x} ps {:016x}", state.width,
                           state.height, targets,
                           db_desc.first ? vk::to_string(
                                               texture_cache.GetImage(db_desc.first).info.pixel_format)
                                         : std::string{"-"},
                           vs.pgm_hash, ps ? ps->pgm_hash : 0);
    });
}

void Rasterizer::NoteFrameStart() {
    if (auto* profiler = GpuProfiler::GetForFrameBoundary()) {
        profiler->BeginFrame();
    }
    const u64 frame = BbStats::gpu_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    // BB_BUFFER_STATS=1: how many earlier frames the GPU has not finished when the GPU thread
    // starts a frame — the lag that decides whether guest memory can be read in place.
    static const bool stats = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static std::array<u64, 16> frame_ticks{};
    static std::array<u64, 17> lag_histogram{};
    u32 lag = 0;
    for (u32 back = 1; back < frame_ticks.size() && back < frame; ++back) {
        const u64 tick = frame_ticks[(frame - back) % frame_ticks.size()];
        if (tick && !scheduler.IsFree(tick)) {
            lag = back;
        }
    }
    ++lag_histogram[lag];
    frame_ticks[frame % frame_ticks.size()] = scheduler.CurrentTick();
    if (frame % 600 == 0) {
        std::printf("GPU lag at frame start (frames not finished: count):");
        for (u32 i = 0; i < lag_histogram.size(); ++i) {
            if (lag_histogram[i]) {
                std::printf(" %u:%llu", i, static_cast<unsigned long long>(lag_histogram[i]));
            }
        }
        std::printf("\n");
        lag_histogram = {};
    }
}

} // namespace Vulkan
