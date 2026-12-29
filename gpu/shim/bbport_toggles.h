// bbport: optimizations that can be switched off while the game runs (BB_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once
#include <array>
#include <atomic>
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
    // TAA A/B in one run: optional techniques, off by default (no measured gain, 2026-10-02).
    TaaTonemapBlend = 1ull << 51,
    TaaClip = 1ull << 52,
    TaaVariance = 1ull << 53,
    TaaFilter = 1ull << 54,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves. Static-camera flicker of railings/window bars p99.9 -45% (2026-10-03).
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
inline std::atomic<std::uint64_t> spider_alias_pages_skipped{0}, spider_shadow_page_probes_skipped{0};
inline std::atomic<std::uint64_t> spider_skip_r32{0}, spider_skip_r16{0},
    spider_asc_turns{0}, spider_asc_passed{0}, spider_queue_ns{0};
inline std::atomic<std::uint64_t> spider_fenced_linear_readbacks{0},
    spider_guest_fence_wait_ns{0};
inline std::atomic<std::uint64_t> spider_demand_readback_queued{0},
    spider_demand_readback_read_hits{0}, spider_demand_readback_write_hits{0},
    spider_demand_readback_page_alias_hits{0}, spider_demand_readback_bytes{0},
    spider_demand_readback_wait_ns{0};
enum class GuestFenceWait : std::size_t { Retirement, Flip, MemoryWrite, LinearCopy, Command, Other, Count };
inline constexpr auto GuestFenceWaitCount = static_cast<std::size_t>(GuestFenceWait::Count);
inline std::array<std::atomic<std::uint64_t>, GuestFenceWaitCount> spider_guest_fence_site_ns{};
inline std::atomic<std::uint64_t> spider_prepared_frames{0}, spider_prepare_ns{0};
inline std::atomic<std::uint64_t> spider_idle_samples{0}, spider_idle_cpu_ns{0},
    spider_idle_gaps{0}, spider_idle_sleeps{0};
inline std::atomic<std::uint64_t> spider_readback_tick_wait_ns{0}, spider_readback_publish_ns{0};
inline std::atomic<std::uint64_t> spider_readback_staged{0}, spider_readback_stage_used{0};
inline std::atomic<std::uint64_t> spider_cp_contended_yields{0}, spider_cp_event_parks{0};
inline std::atomic<std::uint64_t> spider_texture_sets_retained{0};
inline std::array<std::atomic<std::uint64_t>, 2> spider_texture_bind_cpu_ns{};
inline std::array<std::atomic<std::uint64_t>, 2> spider_texture_bind_samples{};
enum class DrawCpuPhase : std::size_t {
    Other, Targets, ResourceSetup, Buffers, Textures, Attachments, VertexIndex, Commands, Reset,
    BufferRange, BufferResolve, BufferHazards,
    Count,
};
inline constexpr auto DrawCpuPhaseCount = static_cast<std::size_t>(DrawCpuPhase::Count);
inline std::array<std::atomic<std::uint64_t>, DrawCpuPhaseCount> spider_draw_cpu_ns{};
inline std::atomic<std::uint64_t> spider_draw_cpu_samples{0};
inline std::atomic<std::uint64_t> spider_overlap_submits{0}, spider_overlap_submit_ns{0};
inline std::atomic<std::uint64_t> spider_scene_pass_submits{0};
inline std::atomic<std::uint64_t> spider_graphics_pass_submits{0}, spider_graphics_copy_submits{0};
inline std::atomic<std::uint64_t> spider_overlap_backlog_skips{0}, spider_overlap_queued_behind{0};
inline std::atomic<std::uint64_t> image_upload_bytes_saved{0}, linear_readback_wait_ns{0},
    game_flips_requested{0}, game_flips_submitted{0}, game_submit_wait_ns{0},
    game_present_acquire_ns{0}, linear_readback_batches{0}, linear_readback_bytes{0},
    linear_readbacks_in_general{0}, linear_readback_submit_ns{0},
    linear_readback_gpu_copy_ns{0}, linear_readback_gpu_copy_samples{0},
    detile_barrier_flushes_saved{0}, image_upload_ranges_saved{0},
    image_expand_copy_bytes_saved{0}, image_barriers_merged{0}, pressure_staging_bytes_freed{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<int> draw_record_clock{-1}; ///< clockid_t of the draw recording thread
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
inline const bool enabled = [] {
    const char* env = std::getenv("BB_FRAME_STATS");
    return env && env[0] == '1';
}();
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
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
