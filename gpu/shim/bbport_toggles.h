// bbport: optimizations that can be switched off while the game runs (BB_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once

#if defined(__linux__)
#include <time.h>
#endif
#include <atomic>
#include <array>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
// bbport (Windows): no signals. The loader's exception handler resumes the faulting thread
// in bb_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int bb_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) bb_setjmp(buffer)
#endif

extern "C" std::uint64_t runtime_disabled_optimizations;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace BbToggle {
enum : std::uint64_t {
    RegionCache = 1,
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    AccessMemo = 512,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048,
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    HotPages = 32768,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    AsyncFences = 262144,
    PoolSmallCopies = 524288,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    RecorderFences = 1ull << 41,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    SceneAttachmentsOnly = 1ull << 47,
    SampleSceneProxies = 1ull << 48,
    OrderedGuestWrites = 1ull << 49,
    SceneHalfRes = 1ull << 50, ///< live scaling also reduces the 960x540 post targets
    UpdateImageFastPath = 1u << 30,
    // Optional TAA comparison modes are off by default.
    TaaTonemapBlend = 1ull << 51,
    TaaClip = 1ull << 52,
    TaaVariance = 1ull << 53,
    TaaFilter = 1ull << 54,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves.
    TaaKeepNearerHistory = 1ull << 55,
    SceneMipBias = 1ull << 57, ///< negative LOD bias of G-buffer samplers at reduced scene sizes
    // g2-arm64 diagnosis: set to log the images at BB_POOL_LOG (texture_cache.cpp).
    PoolLog = 1ull << 58,
    // Bits 20-29 are used as raw debug toggles by the camera/object motion and the upscaler.
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}
} // namespace BbToggle

namespace BbStats {
/// Guest writes caught by page protection, and pages currently left unprotected as hot.
inline std::atomic<std::uint64_t> tracker_faults{0};
/// Guest writes to pages holding GPU data: the data dropped as dead (BB_DEAD_GPU_FRAMES) or read
/// back first (waits for the GPU).
inline std::atomic<std::uint64_t> dead_gpu_drops{0}, gpu_read_backs{0};
/// ... or recent GPU data kept and merged at the next upload (BufferCache::ShadowGpuData).
inline std::atomic<std::uint64_t> gpu_merges{0};
/// ... or read back on the second queue (GPU work done; BufferCache::DownloadOnSideQueue).
inline std::atomic<std::uint64_t> gpu_side_downloads{0}, gpu_side_download_ns{0};
inline std::atomic<std::int64_t> hot_pages{0};
/// Stall diagnostics (BB_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> image_upload_bytes_saved{0}, linear_readback_wait_ns{0},
    game_flips_requested{0}, game_flips_submitted{0}, game_submit_wait_ns{0},
    game_present_acquire_ns{0}, linear_readback_batches{0}, linear_readback_bytes{0},
    image_expand_copy_bytes_saved{0}, image_barriers_merged{0}, pressure_staging_bytes_freed{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<int> draw_thread_clock{-1}; ///< clockid_t of the draw recording thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// g2-arm64: device memory bound into the buffer arenas (guest memory mirrored for the GPU; never
/// unbound), and the allocations that hold it.
inline std::atomic<std::uint64_t> arena_bytes{0}, arena_allocations{0};
/// g2-arm64: the texture cache's images (UniqueImage): their memory and number.
inline std::atomic<std::int64_t> image_bytes{0}, image_count{0};
/// Frames the GPU command thread has started (display pass), for per-frame diagnostics.
inline std::atomic<std::uint64_t> gpu_frames{0};
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0};
/// Diagnostics are collected only with BB_FRAME_STATS=1.
inline bool Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_FRAME_STATS");
        return env && env[0] == '1';
    }();
    return enabled;
}
// Extra per-acquisition clocks/counters can perturb a contended tracker. Keep
// this diagnostic opt-in and initialize it when MemoryTracker is constructed,
// before a guest protection fault can enter the observed path.
inline bool TrackerLockStatsEnabled() {
    static const bool requested = [] {
        const char* env = std::getenv("BB_TRACKER_LOCK_STATS");
        return env && env[0] == '1';
    }();
    return requested && Enabled();
}
// Legacy call sites must retain boolean semantics without evaluating the
// environment at shared-library load time.
struct LazyEnabledFlag {
    operator bool() const { return Enabled(); }
};
inline constexpr LazyEnabledFlag enabled{};
inline std::atomic<std::uint64_t> arena_requests{0}, arena_bound_bytes{0}, t_sparse_alloc{0},
    t_bind_resources{0}, t_bind_buffers{0}, t_bind_textures{0},
    find_image_hits{0}, find_image_misses{0}, scatter_ranges{0}, scatter_saved{0},
    scatter_candidates{0}, scatter_eligible{0}, scene_stream_count{0}, scene_stream_size{0}, midframe_flushes{0};
inline std::atomic<std::uint64_t> scene_stream_reused{0}, scene_stream_reused_bytes{0};
inline std::atomic<std::uint64_t> elden_depth_test_draw_candidates{0}, elden_depth_test_draws_skipped{0}, elden_graphics_binds_skipped{0};
inline std::atomic<std::uint64_t> vertex_bounded{0}, vertex_layout_reuse{0}, vertex_clamps{0};
inline std::atomic<std::uint64_t> elden_graphics_bind_attempts{0}, elden_graphics_bind_candidates{0};
inline std::atomic<std::uint64_t> elden_graphics_bind_cpu_samples{0}, elden_graphics_bind_cpu_ns{0};
inline std::array<std::atomic<std::uint64_t>, 4> elden_draw_groups{}, elden_hot_shader_draws{}, elden_hot_shader_vrs{};
inline std::array<std::atomic<std::uint64_t>, 2> elden_depth_fragments_elided{};
inline std::atomic<std::uint64_t> elden_vrs_draws{0};
enum class DepthDrawBlocker : unsigned { FragmentOrTarget, RedirectOrDebug, AttachmentEffects, VertexEffects, Metadata, ScopeOrHazard, Count };
inline std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(DepthDrawBlocker::Count)> elden_depth_blockers{};
inline std::atomic<std::uint64_t> elden_texture_set_hits{0}, elden_texture_set_misses{0},
    elden_texture_set_generation_misses{0}, elden_texture_set_images{0};
inline std::atomic<std::uint64_t> elden_texture_set_regional_checks{0},
    elden_texture_set_regional_hits{0}, t_elden_texture_set_regional{0};
inline std::array<std::atomic<std::uint64_t>,2> elden_texture_set_sample_count{},
    elden_texture_set_sample_ns{};
inline std::atomic<std::uint64_t> find_image_target_hits{0}, find_image_target_misses{0};
inline std::atomic<std::uint64_t> find_image_alias_hits{0}, find_image_target_alias_hits{0};
inline std::atomic<std::uint64_t> find_image_extended_hits{0},
    find_image_extended_texture_hits{0}, find_image_extended_storage_hits{0},
    find_image_extended_render_target_hits{0}, find_image_extended_depth_target_hits{0},
    find_image_extended_video_out_hits{0};
inline std::atomic<std::uint64_t> find_image_region_samples{0}, find_image_region_entries{0},
    find_image_region_overlaps{0}, find_image_region_exact{0}, find_image_region_aliased_exact{0};
inline std::atomic<std::uint64_t> desc_decode_hits{0}, desc_decode_misses{0},
    fault_windows_combined{0}, t_fault_drain{0}, t_fault_buffer{0}, t_fault_texture{0},
    fault_samples_dropped{0}, geometry_spill_count{0}, geometry_spill_bytes{0},
    scene_stream_budget_denied{0}, scene_stream_budget_bytes{0};
inline std::atomic<std::uint64_t> desc_decode_extended_hits{0}, desc_decode_extended_misses{0};
inline std::atomic<std::uint64_t> descriptor_deferred_calls{0}, descriptor_deferred_writes{0},
    descriptor_deferred_bytes{0}, descriptor_deferred_payloads{0}, descriptor_direct_calls{0},
    descriptor_set_calls{0}, descriptor_pack_fallbacks{0};
inline std::atomic<std::uint64_t> depth_store_none_passes{0}, depth_sampled_readonly_draws{0};
inline std::atomic<std::uint64_t> shadow_area_passes{0}, shadow_area_pixels_saved{0},
    sparse_copy_batches{0}, prep_resources_reused{0}, prep_resources_generated{0},
    prep_obsolete_suffixes{0};
// Invalidation scopes include time waiting for the buffer region lock. Keep it
// visible separately; steady_clock timers measure elapsed time, not CPU time.
inline std::atomic<std::uint64_t> fault_buffer_lock_calls{0}, fault_buffer_lock_waits{0},
    t_fault_buffer_lock_wait{0};
enum class CpuLoad : unsigned { Compute, DepthOnly, Gbuffer, OtherGraphics, Count };
inline std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(CpuLoad::Count)> load_bind_ns{}, load_bind_count{};
// A recorder owns its samples. Publish complete batches to the five-second
// reader. At most 63 binds per active thread can cross the sampling boundary.
struct BindBatch {
    using Word = std::uint64_t;
    Word samples{}, total{}, counts[4]{}, times[4]{}, groups[4]{};
    Word calls{}, writes{}, bytes{}, attempts{}, candidates{}, skips{};
    Word vertices{}, layouts{}, textures{}, images{}, regional{};
    static void Add(std::atomic<Word>& dst, Word n) {
        if (n) dst.fetch_add(n, std::memory_order_relaxed);
    }
    void Publish() {
        Add(t_bind_resources,total);
        for (unsigned i=0; i<4; ++i) {
            Add(load_bind_count[i],counts[i]);
            Add(load_bind_ns[i],times[i]);
            Add(elden_draw_groups[i],groups[i]);
        }
        Add(descriptor_deferred_calls,calls);
        Add(descriptor_deferred_writes,writes);
        Add(descriptor_deferred_payloads,writes);
        Add(descriptor_deferred_bytes,bytes);
        Add(elden_graphics_bind_attempts,attempts);
        Add(elden_graphics_bind_candidates,candidates);
        Add(elden_graphics_binds_skipped,skips);
        Add(vertex_bounded,vertices);
        Add(vertex_layout_reuse,layouts);
        Add(elden_texture_set_hits,textures);
        Add(elden_texture_set_images,images);
        Add(elden_texture_set_regional_hits,regional);
        *this = {};
    }
    void Sample(unsigned i, Word ns) {
        ++counts[i];
        times[i] += ns;
        total += ns;
        if (++samples == 64) Publish();
    }
};
static_assert(static_cast<unsigned>(CpuLoad::Count) == 4);
struct BindBatchOwner {
    BindBatch batch{};
    ~BindBatchOwner() { batch.Publish(); }
};
inline BindBatch& LocalBinds() {
    static thread_local BindBatchOwner owner;
    return owner.batch;
}
// Bound publication delay independently of the binding timer, including worker teardown.
struct DecodeBatch {
    unsigned total{}, miss{}, extended{}, extended_miss{};
    void Publish(){
        BindBatch::Add(desc_decode_hits,total-miss);
        BindBatch::Add(desc_decode_misses,miss);
        BindBatch::Add(desc_decode_extended_hits,extended-extended_miss);
        BindBatch::Add(desc_decode_extended_misses,extended_miss);
        total=miss=extended=extended_miss=0;
    }
    ~DecodeBatch(){ if(total) Publish(); }
};
inline void DecodeSample(bool hit,bool extended){
    static thread_local DecodeBatch batch;
    batch.miss+=!hit;
    batch.extended+=extended;
    batch.extended_miss+=extended && !hit;
    if(++batch.total==64) batch.Publish();
}
struct WorkloadTimer {
    CpuLoad kind;
    bool enabled, classify;
    std::chrono::steady_clock::time_point start;
    WorkloadTimer(CpuLoad k, bool on) : kind{k}, enabled{Enabled()}, classify{on},
        start{enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}} {}
    ~WorkloadTimer() {
        if (!enabled) return;
        const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count();
        if (classify) LocalBinds().Sample(static_cast<unsigned>(kind), ns);
        else t_bind_resources.fetch_add(ns,std::memory_order_relaxed);
    }
};
enum class RenderBreak : unsigned { State, Submit, Profile, Transfer, Barrier, Other, Count };
inline std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(RenderBreak::Count)> render_breaks{};
struct FaultSample { std::atomic<std::uint64_t> page{0}, count{0}; };
inline std::array<FaultSample,4096> fault_samples{};
inline void SampleFault(std::uint64_t addr) {
    // Fixed-size lock-free sampling: no allocations or logging in the signal handler.
    static thread_local unsigned seq=0;
    if ((++seq & 7) != 0) return;
    const auto page=(addr>>12)+1;
    auto& slot=fault_samples[(page*0x9e3779b97f4a7c15ull >> 32)%fault_samples.size()];
    std::uint64_t empty=0;
    if (slot.page.load(std::memory_order_relaxed)==page ||
        slot.page.compare_exchange_strong(empty,page,std::memory_order_relaxed))
        slot.count.fetch_add(1,std::memory_order_relaxed);
    else
        fault_samples_dropped.fetch_add(1,std::memory_order_relaxed);
}
// The total BindResources timer stays exact. Sample only nested breakdowns
// using a non-periodic sequence to avoid locking onto a vertex/fragment pair.
inline bool SampleNestedBinds() {
    static const bool enabled = [] {
        const auto* env = std::getenv("BB_ELDEN_SAMPLE_BINDS");
        return !env || *env != '0';
    }();
    return enabled;
}
struct BindDetailTimer {
    std::atomic<std::uint64_t>& total;
    unsigned weight = 0;
    std::chrono::steady_clock::time_point start{};
    BindDetailTimer(std::atomic<std::uint64_t>& counter, bool elden) : total{counter} {
        if (!Enabled()) return;
        if (elden && SampleNestedBinds()) {
            static thread_local std::uint32_t rng = 0x9365a1b7;
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            if (rng & 15) return;
            weight = 16;
        } else {
            weight = 1;
        }
        start = std::chrono::steady_clock::now();
    }
    ~BindDetailTimer() {
        if (!weight) return;
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        total.fetch_add(weight * ns, std::memory_order_relaxed);
    }
};
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        Enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!Enabled()) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Draws recorded into the reduced scene targets, and draws after the scene started.
inline std::atomic<std::uint64_t> reduced_draws{0}, scene_draws{0};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0};
struct CompletionWaitMetrics {
    std::atomic<std::uint64_t> calls{0}, wall_ns{0}, cpu_ns{0}, parks{0};
};
inline CompletionWaitMetrics host_completion_wait, signal_completion_wait;
// One thread CPU clock per side of an actually pending wait, not per copy or
// descriptor. Signal waits include any helping work done by BbCopy::WaitAsync.
struct CompletionWaitTimer {
    CompletionWaitMetrics& metrics;
    bool enabled = Enabled();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::uint64_t cpu_start = enabled ? ThreadCpuNs() : 0;
    static std::uint64_t ThreadCpuNs() {
#if defined(__linux__)
        timespec time{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) == 0) {
            return std::uint64_t(time.tv_sec) * 1000000000ULL + time.tv_nsec;
        }
#endif
        return 0;
    }
    void Parked(bool parked) {
        if (enabled && parked) metrics.parks.fetch_add(1, std::memory_order_relaxed);
    }
    ~CompletionWaitTimer() {
        const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        host_copies_wait_ns.fetch_add(wall, std::memory_order_relaxed);
        if (enabled) {
            const auto cpu_end = ThreadCpuNs();
            metrics.calls.fetch_add(1, std::memory_order_relaxed);
            metrics.wall_ns.fetch_add(wall, std::memory_order_relaxed);
            if (cpu_start && cpu_end >= cpu_start)
                metrics.cpu_ns.fetch_add(cpu_end - cpu_start, std::memory_order_relaxed);
        }
    }
};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
} // namespace BbStats
