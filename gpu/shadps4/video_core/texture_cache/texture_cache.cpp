// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#ifdef __ANDROID__
#include <unistd.h>
#endif
#include <cstdlib>
#include <limits>
#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "bbport_settings.h"
#include "bbport_toggles.h"
#ifdef __ANDROID__
#include "bbport_gc_budget.h"
#endif
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u64 PageShift = 12;
// g2-arm64: counted in scheduler ticks (submissions), not frames: with mid-frame flushes and the
// deferred submit (~22 submissions a U2 frame) upstream's 32 ticks were ~1.5 frames, and U2's
// shadow pool (4096/2624/2048 D32 depth maps at one address by turns) was freed and made anew
// every few frames - a lamp's light dropped out in those frames (49 dips in 40 s at the palace
// lamp; 2000 ticks, ~3 s there: 2). The long limit is for depth images (the pools of shadow
// maps): with it on every image U3 held ~170 MiB more (630 against 457 MiB in its pub) with
// ~400 MiB left in the system. BB_TC_REMOVAL_TICKS overrides the depth limit,
// BB_TC_REMOVAL_TICKS_COLOR the other one (upstream's 32).
static const u64 NumFramesBeforeRemovalDepth = [] {
    const char* env = std::getenv("BB_TC_REMOVAL_TICKS");
    return env ? static_cast<u64>(std::strtoull(env, nullptr, 10)) : u64{2000};
}();
static const u64 NumFramesBeforeRemovalColor = [] {
    const char* env = std::getenv("BB_TC_REMOVAL_TICKS_COLOR");
    return env ? static_cast<u64>(std::strtoull(env, nullptr, 10)) : u64{32};
}();
static u64 NumFramesBeforeRemoval(const ImageInfo& info) {
    return info.props.is_depth ? NumFramesBeforeRemovalDepth : NumFramesBeforeRemovalColor;
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    if (BbSettings::Get().spider_man && readback_linear_images) {
        if (EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Precise) {
            spider_reads.mode = SpiderFlow::ReadMode(std::getenv("BB_SPIDER_LINEAR_MODE"));
#ifdef __ANDROID__
            if (sysconf(_SC_PAGESIZE) != 4096) spider_reads.mode = 0;
#endif
        }
        std::printf("Spider-Man linear mode=%u full startup, selective CPU reads after scene transition\n",
                    spider_reads.mode);
        const auto physical_device = instance.GetPhysicalDevice();
        const auto queues = physical_device.getQueueFamilyProperties();
        const u32 timestamp_bits =
            queues[instance.GetGraphicsQueueFamilyIndex()].timestampValidBits;
        if (timestamp_bits != 0) {
            const vk::QueryPoolCreateInfo query_info{
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = 2,
            };
            auto [result, pool] = instance.GetDevice().createQueryPoolUnique(query_info);
            if (result == vk::Result::eSuccess) {
                readback_query_pool = std::move(pool);
                readback_timestamp_mask = ~u64{0} >> (64 - timestamp_bits);
                readback_timestamp_period = physical_device.getProperties().limits.timestampPeriod;
            }
        }
    }

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    pressure_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      DEFAULT_PRESSURE_GC_MEMORY));
    critical_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      DEFAULT_CRITICAL_GC_MEMORY));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

static u64 ImageDownloadSize(const Image& image) {
    const auto& info = image.info;
    return u64{info.pitch} * info.size.height * info.size.depth * info.resources.layers *
           (info.num_bits / 8);
}

static void RecordImageDownload(Vulkan::Runtime& runtime, Image& image,
                                const Vulkan::StagingBufferRef& download, u64 offset = 0,
                                bool keep_general_layout = false) {
    const vk::BufferImageCopy copy = {
        .bufferOffset = download.offset + offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource = {
            .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                    : vk::ImageAspectFlagBits::eColor,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = image.info.resources.layers,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&copy, 1}, keep_general_layout);
}

void TextureCache::NoteGuestFlip(u32 frame, u64 draws) {
    constexpr u32 WarmupFrames = 240;
    constexpr u32 RequiredSceneFrames = 4;
    if (spider_gameplay_frames < RequiredSceneFrames) {
        if (frame >= WarmupFrames && draws - spider_previous_flip_draws >= 256) {
            ++spider_gameplay_frames;
        } else {
            spider_gameplay_frames = 0;
        }
    }
    if (spider_reads.mode && !spider_reads.active) {
        std::unique_lock lock{download_images_mutex};
        const auto count = draws >= spider_previous_flip_draws ? draws - spider_previous_flip_draws : 0;
        if (spider_reads.Flip(frame, count, !download_images.empty() || spider_early_readback.tick)) {
            std::printf("Spider-Man linear mode=%u on demand at flip %u\n", spider_reads.mode, frame);
        }
    }
    scheduler.ObserveSpiderFlip(frame, draws >= spider_previous_flip_draws
                                      ? draws - spider_previous_flip_draws : 0);
    spider_previous_flip_draws = draws;
}

static constexpr u64 SpiderResultBytes = 384 * 208 * sizeof(float);


static bool IsSpiderFenceImage(const Image& image) {
    const auto& info = image.info;
    return info.guest_address != 0 && info.pixel_format == vk::Format::eR16Unorm &&
           SpiderFlow::FenceBytes(info.size.width, info.size.height, info.pitch, info.guest_size) &&
           info.size.depth == 1 && info.resources.levels == 1 && info.resources.layers == 1 &&
           info.num_samples == 1 && !info.props.is_tiled;
}

// The other recurring linear download is independent of the 256x128
// fence surface. Only the Vulkan transfer can run ahead of publication.
static bool SpiderResultSurface(const Image& image) {
    const auto& info = image.info;
    return info.guest_address && !image.scene_proxy && !info.props.is_tiled &&
           info.pixel_format == vk::Format::eR32Sfloat && info.size.width == 384 &&
           info.size.height == 208 && info.pitch == 384 && info.size.depth == 1 &&
           info.resources.layers == 1 && info.resources.levels == 1 &&
           info.num_samples == 1 && info.guest_size >= 384u * 208 * sizeof(float);
}

static bool SpiderFencedReadbackEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SPIDERMAN_LINEAR_FENCE");
        const char* async_fences = std::getenv("BB_ASYNC_FENCES");
        return (!env || env[0] != '0') && (!async_fences || async_fences[0] != '1');
    }();
    return enabled && !BbToggle::Disabled(BbToggle::OrderedGuestWrites);
}

static bool SpiderDemandReadbackEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SPIDERMAN_DEMAND_READBACK");
        return !env || env[0] != '0';
    }();
    // Precise buffer readbacks already use the page's single read watcher. Keep their existing
    // semantics until page-watch reference counting can cover both systems.
    return enabled && EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Precise;
}

std::shared_ptr<Buffer> TextureCache::AcquireSpiderReadbackBuffer() {
    auto slot = std::ranges::find_if(spider_readback_buffers, [](const auto& buffer) {
        return !buffer || buffer.use_count() == 1;
    });
    if (slot == spider_readback_buffers.end()) {
        return {};
    }
    if (!*slot) {
        *slot = std::make_shared<Buffer>(instance, 0, SpiderResultBytes, MemoryType::HostCached,
                                         "Spider-Man linear readback");
    }
    return *slot;
}

static Vulkan::StagingBufferRef SpiderReadbackStaging(const std::shared_ptr<Buffer>& buffer,
                                                       const Image& image, bool result) {
    return {
        .buffer = buffer.get(),
        .offset = 0,
        .size = result ? SpiderResultBytes : SpiderFlow::FenceBytes(
            image.info.size.width, image.info.size.height, image.info.pitch, image.info.guest_size),
        .mapped = buffer->mapped_data.data(),
        .type = MemoryType::HostCached,
    };
}

bool TextureCache::PrepareSpiderSceneReadback(bool replace_stale) {
    if (spider_gameplay_frames < 4 || !SpiderFencedReadbackEnabled()) {
        return false;
    }
    if (SpiderDemandReadbackEnabled()) {
        return false;
    }
    static const bool enabled = [] {
        const char* setting = std::getenv("BB_SPIDERMAN_EARLY_LINEAR_COPY");
        return !setting || setting[0] != '0';
    }();
    const auto* profiler = Vulkan::GpuProfiler::ForReadback(scheduler);
    if (!enabled || (profiler && profiler->ReadbackSamplePending())) {
        return false;
    }
    std::unique_lock lock{download_images_mutex};
    if (download_images.size() != 1) {
        return false;
    }
    auto& image = slot_images[*download_images.begin()];
    const bool result = SpiderResultSurface(image);
    if (spider_reads.Select(result, IsSpiderFenceImage(image)) ||
        (!IsSpiderFenceImage(image) && !result) || image.scene_proxy ||
        True(image.flags & ImageFlagBits::Dirty) ||
        False(image.flags & ImageFlagBits::GpuModified)) {
        return false;
    }
    if (spider_early_readback.buffer) {
        if (!replace_stale || runtime.ReadbackUnchanged(image)) {
            return false;
        }
        // The original submission still holds its staging slot until its tick completes.
        // This new pass can capture a later write without publishing stale pixels.
        spider_early_readback = {};
        runtime.ClearReadbackWatch();
    }
    if (auto buffer = AcquireSpiderReadbackBuffer()) {
        auto transfer = SpiderReadbackStaging(buffer, image, result);
        RecordImageDownload(runtime, image, transfer, 0, true);
        runtime.WatchReadbackImage(image);
        // A later image write can invalidate publication before the GPU
        // finishes this transfer. Keep its staging slot leased until the tick.
        scheduler.DeferOperation([buffer] {});
        spider_early_readback = {std::move(buffer), image.image_uid, scheduler.CurrentTick()};
        BbStats::spider_readback_staged.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

void TextureCache::QueueSpiderDemandReadbacks() {
    for (auto it = download_images.begin(); it != download_images.end();) {
        const ImageId image_id = *it;
        auto& image = slot_images[image_id];
        if (False(image.flags & ImageFlagBits::GpuModified)) {
            it = download_images.erase(it);
            continue;
        }
        const auto download_size = ImageDownloadSize(image);
        if (!image.IsTracked() || image.track_addr > image.info.guest_address ||
            image.track_addr_end < image.info.guest_address + download_size) {
            ++it;
            continue;
        }
        if (spider_demand_readbacks.Contains(image_id.index)) {
            // A pending image always resolves from its latest GPU contents.
            it = download_images.erase(it);
            continue;
        }
        Vulkan::SpiderDemandReadbacks::Changes changes;
        if (!spider_demand_readbacks.Track(image_id.index, image.info.guest_address,
                                           download_size, changes)) {
            ++it;
            continue;
        }
        SpiderFlow::PageRuns(changes.watch_pages, Vulkan::SpiderDemandReadbacks::PageSize,
                             [&](VAddr page, u64 bytes_in_run) {
            tracker.UpdatePageWatchers<true, true>(page, bytes_in_run);
        });
        BbStats::spider_demand_readback_queued.fetch_add(1, std::memory_order_relaxed);
        it = download_images.erase(it);
    }
}

void TextureCache::ResolveSpiderReadbacks(VAddr addr, u64 size, bool is_write,
                                           bool assume_locks) {
    if (!BbSettings::Get().spider_man || (!spider_reads.mode && !SpiderDemandReadbackEnabled()) ||
        !spider_demand_readbacks.MayContain(addr, size)) {
        return;
    }
    const auto resolve = [this, addr, size, is_write] {
        std::unique_lock lock{download_images_mutex};
        auto changes = spider_demand_readbacks.Resolve(addr, size);
        if (changes.images.empty()) {
            return;
        }
        BbStats::WaitTimer wait_timer{BbStats::spider_demand_readback_wait_ns};
        std::vector<ImageId> pending_images;
        u64 bytes = 0;
        for (const auto index : changes.images) {
            const ImageId image_id{index};
            if (!slot_images.is_allocated(image_id)) {
                continue;
            }
            auto& image = slot_images[image_id];
            if (False(image.flags & ImageFlagBits::GpuModified)) {
                download_images.erase(image_id);
                continue;
            }
            const u64 image_size = ImageDownloadSize(image);
            const bool access_overlaps_image =
                addr < image.info.guest_address + image_size &&
                image.info.guest_address < addr + size;
            if (!access_overlaps_image) {
                // Page protection is 4 KiB granular: this CPU access may be to an adjacent
                // allocation sharing a watched page, not to bytes belonging to this image.
                BbStats::spider_demand_readback_page_alias_hits.fetch_add(
                    1, std::memory_order_relaxed);
            }
            bytes += image_size;
            pending_images.push_back(image_id);
            download_images.erase(image_id);
            auto& hits = is_write ? BbStats::spider_demand_readback_write_hits
                                  : BbStats::spider_demand_readback_read_hits;
            hits.fetch_add(1, std::memory_order_relaxed);
        }
        DownloadImageMemoryBatch(pending_images);
        SpiderFlow::PageRuns(changes.unwatch_pages, Vulkan::SpiderDemandReadbacks::PageSize,
                             [&](VAddr page, u64 bytes_in_run) {
            tracker.UpdatePageWatchers<false, true>(page, bytes_in_run);
        });
        spider_demand_readbacks.UnwatchComplete(changes.unwatch_pages);
        BbStats::spider_demand_readback_bytes.fetch_add(bytes, std::memory_order_relaxed);
    };
    if (assume_locks) {
        resolve();
    } else {
        liverpool->SendCommand<true>(resolve);
    }
}

void TextureCache::RemoveSpiderDemandReadback(ImageId image_id) {
    if (!spider_demand_readbacks.Contains(image_id.index)) {
        return;
    }
    const auto changes = spider_demand_readbacks.Remove(image_id.index);
    SpiderFlow::PageRuns(changes.unwatch_pages, Vulkan::SpiderDemandReadbacks::PageSize,
                         [&](VAddr page, u64 bytes_in_run) {
        tracker.UpdatePageWatchers<false, true>(page, bytes_in_run);
    });
    spider_demand_readbacks.UnwatchComplete(changes.unwatch_pages);
}

void TextureCache::DownloadImageMemoryBatch(std::span<const ImageId> image_ids) {
    struct Copy {
        ImageId id;
        u64 offset;
        u64 size;
    };
    boost::container::static_vector<Copy, 64> pending;
    u64 size_bytes = 0;
    const auto submit = [&] {
        if (pending.empty()) {
            return;
        }
        const auto download = runtime.GetStagingPool().Request(size_bytes, MemoryType::HostCached,
                                                               16);
        for (const auto& copy : pending) {
            RecordImageDownload(runtime, slot_images[copy.id], download, copy.offset, true);
        }
        scheduler.Finish();
        download.Invalidate();
        for (const auto& copy : pending) {
            const auto address = slot_images[copy.id].info.guest_address;
            Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(address),
                                                      download.mapped + copy.offset, copy.size);
        }
        pending.clear();
        size_bytes = 0;
    };

    constexpr u64 alignment = 16;
    constexpr u64 batch_bytes = 16_MB;
    for (const auto image_id : image_ids) {
        if (False(slot_images[image_id].flags & ImageFlagBits::GpuModified)) {
            continue;
        }
        const u64 size = ImageDownloadSize(slot_images[image_id]);
        ASSERT(size <= slot_images[image_id].info.guest_size);
        if (pending.size() == pending.capacity() ||
            Common::AlignUp(size_bytes, alignment) + size > batch_bytes) {
            submit();
        }
        const u64 offset = Common::AlignUp(size_bytes, alignment);
        pending.push_back({image_id, offset, size});
        size_bytes = offset + size;
    }
    submit();
}

bool TextureCache::TryDeferSpiderReadback(Image& image) {
    const bool result = SpiderResultSurface(image);
    if (!SpiderFencedReadbackEnabled() || spider_gameplay_frames < 4 ||
        (!IsSpiderFenceImage(image) && !result) || False(image.flags & ImageFlagBits::GpuModified)) {
        return false;
    }
    const auto* profiler = Vulkan::GpuProfiler::ForReadback(scheduler);
    if (profiler && profiler->ReadbackSamplePending()) {
        return false;
    }
    const bool staged = Vulkan::ReadbackOverlap::CanReuseLinearCopy(
        spider_early_readback.tick, scheduler.CurrentTick(), spider_early_readback.uid,
        image.image_uid, runtime.ReadbackUnchanged(image) &&
                             False(image.flags & ImageFlagBits::Dirty));
    const u64 tick = staged ? spider_early_readback.tick : 0;
    auto buffer = staged ? std::move(spider_early_readback.buffer) : AcquireSpiderReadbackBuffer();
    if (!buffer) {
        return false;
    }
    auto download = SpiderReadbackStaging(buffer, image, result);
    if (result) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed))
            std::puts("Spider-Man R32: ordered guest publication, dedicated staging");
    }
    scheduler.ReadbackOverlapBoundary(VideoCore::g_guest_frames.load(std::memory_order_relaxed),
                                      !result);
    if (!staged) {
        RecordImageDownload(runtime, image, download, 0, true);
    } else {
        BbStats::spider_readback_stage_used.fetch_add(1, std::memory_order_relaxed);
    }
    scheduler.SubmitGuestReadback([buffer, download, address = image.info.guest_address] {
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(address), download.mapped,
                                                  download.size);
    }, tick);
    BbStats::linear_readback_batches.fetch_add(1, std::memory_order_relaxed);
    BbStats::linear_readback_bytes.fetch_add(download.size, std::memory_order_relaxed);
    if (result) {
        static unsigned total, early;
        early += staged;
        if (++total == 180) {
            std::printf("Spider-Man R32 ordered copies: %u early / %u deferred\n", early, total);
            total = early = 0;
        }
    }
    BbStats::spider_fenced_linear_readbacks.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void TextureCache::ProcessDownloadImages(bool before_deferred_fence) {
    std::unique_lock lk{download_images_mutex};
    if (BbSettings::Get().spider_man && SpiderDemandReadbackEnabled()) {
        QueueSpiderDemandReadbacks();
    }
    // Suppress only the eager download. Arm the CPU access handler first, then
    // retain the GPU submission, guest fence ordering and wake even on a cache hit.
    if (before_deferred_fence && spider_reads.active && download_images.size() == 1 &&
        !spider_early_readback.tick && SpiderFencedReadbackEnabled()) {
        const auto id = *download_images.begin();
        const auto& image = slot_images[id];
        const bool result = SpiderResultSurface(image);
        const auto* profiler = Vulkan::GpuProfiler::ForReadback(scheduler);
        if (spider_reads.Select(result, IsSpiderFenceImage(image)) && !image.scene_proxy &&
            True(image.flags & ImageFlagBits::GpuModified) && False(image.flags & ImageFlagBits::Dirty) &&
            (!profiler || !profiler->ReadbackSamplePending())) {
            if (spider_reads.Allow(result, id.index, spider_demand_readbacks.Contains(id.index))) {
                QueueSpiderDemandReadbacks();
            }
            if (download_images.empty() && spider_demand_readbacks.Contains(id.index)) {
                spider_reads.Deferred(result);
                scheduler.ReadbackOverlapBoundary(VideoCore::g_guest_frames.load(std::memory_order_relaxed),
                                                  !result);
                scheduler.SubmitGuestReadback([] {});
                (result ? BbStats::spider_skip_r32 : BbStats::spider_skip_r16)
                    .fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Both surfaces are inputs to guest polling. Only retire the queued image
    // once the ordered publication owns its copy. Otherwise fall through.
    if (before_deferred_fence && BbSettings::Get().spider_man && download_images.size() == 1 &&
        TryDeferSpiderReadback(slot_images[*download_images.begin()])) {
        download_images.clear();
    }
    if (spider_early_readback.tick != 0) {
        spider_early_readback = {};
        runtime.ClearReadbackWatch();
    }
    if (BbSettings::Get().spider_man && !download_images.empty()) {
        // One staging block and GPU wait per group. Hold publication until the fence completes.
        constexpr u64 alignment = 16;
        constexpr u64 batch_bytes = 16_MB;
        struct Copy {
            ImageId id;
            u64 offset;
            u64 size;
        };
        boost::container::static_vector<Copy, 64> pending;
        u64 size_bytes = 0;
        const auto submit = [&] {
            if (pending.empty()) {
                return;
            }
            const bool scene_image = std::ranges::any_of(pending, [&](const Copy& copy) {
                return IsSpiderFenceImage(slot_images[copy.id]);
            });
            scheduler.ReadbackOverlapBoundary(
                VideoCore::g_guest_frames.load(std::memory_order_relaxed), scene_image);
            scheduler.WaitGuestReadbackSignals();
            const auto download =
                runtime.GetStagingPool().Request(size_bytes, MemoryType::HostCached, alignment);
            auto* profiler = Vulkan::GpuProfiler::ForReadback(scheduler);
            if (profiler) {
                profiler->BeforeReadbackCopy();
            }
            // Sample the GPU copy envelope without profiling every draw. Queries are read only
            // after the existing synchronous wait, and never add a separate submission.
            // An odd stride samples both surfaces when the game alternates between two batches.
            const bool sample_copy = readback_query_pool && (++readback_probe_batch % 31) == 0;
            if (sample_copy) {
                scheduler.EndRendering();
                scheduler.Record([pool = *readback_query_pool](vk::CommandBuffer cmd) {
                    cmd.resetQueryPool(pool, 0, 2);
                    cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, 0);
                });
            }
            for (const auto& copy : pending) {
                RecordImageDownload(runtime, slot_images[copy.id], download, copy.offset, true);
            }
            if (sample_copy) {
                scheduler.Record([pool = *readback_query_pool](vk::CommandBuffer cmd) {
                    cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, 1);
                });
            }
            u64 gpu_wait_ns = 0;
            {
                BbStats::WaitTimer timer{BbStats::linear_readback_wait_ns};
                const u64 tick = scheduler.CurrentTick();
                scheduler.Flush();
                const auto submitted = std::chrono::steady_clock::now();
                const auto submit_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        submitted - timer.start).count();
                BbStats::linear_readback_submit_ns.fetch_add(submit_ns, std::memory_order_relaxed);
                const auto wait_start = submitted;
                scheduler.Wait(tick);
                if (profiler) {
                    gpu_wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - wait_start).count();
                }
            }
            if (sample_copy) {
                std::array<u64, 2> timestamps{};
                const auto result = instance.GetDevice().getQueryPoolResults(
                    *readback_query_pool, 0, timestamps.size(), sizeof(timestamps),
                    timestamps.data(), sizeof(u64), vk::QueryResultFlagBits::e64);
                if (result == vk::Result::eSuccess) {
                    const u64 ticks = (timestamps[1] - timestamps[0]) & readback_timestamp_mask;
                    BbStats::linear_readback_gpu_copy_ns.fetch_add(
                        static_cast<u64>(ticks * readback_timestamp_period),
                        std::memory_order_relaxed);
                    BbStats::linear_readback_gpu_copy_samples.fetch_add(1, std::memory_order_relaxed);
                }
            }
            BbStats::linear_readback_batches.fetch_add(1, std::memory_order_relaxed);
            BbStats::linear_readback_bytes.fetch_add(size_bytes, std::memory_order_relaxed);
            download.Invalidate();
            for (const auto& copy : pending) {
                const auto address = slot_images[copy.id].info.guest_address;
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(address),
                                                          download.mapped + copy.offset, copy.size);
            }
            if (profiler) {
                profiler->AfterReadbackWait(gpu_wait_ns,
                                           BbStats::draws.load(std::memory_order_relaxed));
            }
            pending.clear();
            size_bytes = 0;
        };
        for (const ImageId image_id : download_images) {
            const auto& image = slot_images[image_id];
            if (False(image.flags & ImageFlagBits::GpuModified)) {
                continue;
            }
            const u64 size = ImageDownloadSize(image);
            ASSERT(size <= image.info.guest_size);
            static thread_local std::array<u64, 6> reported_layouts{};
            static thread_local size_t reported_count = 0;
            if (reported_count < reported_layouts.size()) {
                const auto& info = image.info;
                const u64 layout = HashCombine(
                    HashCombine(u64(info.pixel_format), u64(info.size.width) << 32 | info.size.height),
                    HashCombine(u64(info.pitch), size));
                const auto used = std::span{reported_layouts}.first(reported_count);
                if (std::ranges::find(used, layout) == used.end()) {
                    reported_layouts[reported_count++] = layout;
                    std::printf("Spider-Man linear readback surface: %s %ux%ux%u, pitch %u, "
                                "%u layers, %llu bytes, guest %#llx\n",
                                vk::to_string(info.pixel_format).c_str(), info.size.width,
                                info.size.height, info.size.depth, info.pitch, info.resources.layers,
                                static_cast<unsigned long long>(size),
                                static_cast<unsigned long long>(info.guest_address));
                }
            }
            if (pending.size() == pending.capacity() ||
                Common::AlignUp(size_bytes, alignment) + size > batch_bytes) {
                submit();
            }
            const u64 offset = Common::AlignUp(size_bytes, alignment);
            pending.push_back({image_id, offset, size});
            size_bytes = offset + size;
        }
        submit();
    } else {
        for (const ImageId image_id : download_images) {
            DownloadImageMemory(image_id, true);
        }
    }
    download_images.clear();
    // bbport: copied with the work recorded so far and written to guest memory once the GPU
    // has done it, without waiting here: the game reads them on the CPU a frame or more later.
    for (const ImageId image_id : tiny_download_images) {
        DownloadImageMemory(image_id, false);
    }
    tiny_download_images.clear();
}

// bbport: U2's aiming autofocus renders the depth under the crosshair down to a 1x1 R32F image
// that the game reads on the CPU to set the depth of field. Render targets are not copied back
// to guest memory (BB_READBACK_LINEAR=1 does it for linear images, waiting for the GPU at each
// fence), so the CPU read a stale value: the focus sat at ~2 m and everything behind Drake was
// blurred while aiming. Images of at most 4x4 pixels (1x1 of any tiling, else linear) the GPU
// writes are now copied back after each use without waiting. BB_TINY_READBACK=1: on.
bool TextureCache::TinyReadback(const Image& image) {
    static const bool enabled = [] {
        // On for Uncharted 2 (upstream fd15af1; g2-arm64: the launcher's env-u2.txt): its aim
        // blur. Elsewhere it costs ~13% (upstream's measurement in U3's Cartagena square).
        const char* env = std::getenv("BB_TINY_READBACK");
        return env && env[0] == '1';
    }();
    const auto& size = image.info.size;
    return enabled && image.info.guest_address != 0 && size.depth == 1 &&
           size.width * size.height <= 16 &&
           (!image.info.props.is_tiled || (size.width == 1 && size.height == 1));
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const u64 download_size = ImageDownloadSize(image);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    RecordImageDownload(runtime, image, download);
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

/// g2-arm64 (from uncharted_Linux 4f5a95a): the guest memory a MaybeCpuDirty check compares, the
/// same at marking and at refresh (they hashed different ranges, the whole image and its first
/// 8x8 pixels, so the first check never matched). Such an image lies within the faulting page: cheap to hash
/// whole, and a CPU write past its first pixels still counts.
u64 TextureCache::MaybeDirtyHash(const Image& image) {
    return XXH3_64bits(std::bit_cast<const u8*>(image.info.guest_address), image.info.guest_size);
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        image.hash = MaybeDirtyHash(image);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    std::scoped_lock lock{mutex};
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);
    ForEachImageInRegion(pages_start, pages_end - pages_start, [&](ImageId image_id, Image& image) {
        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    });
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size, bool whole_range) {
    std::scoped_lock lock{mutex};
    if (!whole_range) {
        if (max_size == 0 || max_size > std::numeric_limits<VAddr>::max() - address) {
            return;
        }
        // Storage-buffer binding invalidates images starting at exactly this address.
        // Only its first page can hold a match, even when the binding spans the whole pool.
        if (const auto* images = page_table.find(address >> Traits::PageBits)) {
            for (const ImageId image_id : *images) {
                auto& image = slot_images[image_id];
                if (image.info.guest_address == address && image.Overlaps(address, max_size) &&
                    False(image.flags & ImageFlagBits::Picked)) {
                    image.flags |= ImageFlagBits::GpuDirty;
                }
            }
        }
        return;
    }
    ForEachImageInRegion(address, max_size, [](ImageId, Image& image) {
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    // Finish publications while the drained draw pipe still owns the affected pages.
    scheduler.WaitGuestReadbackSignals();
    std::scoped_lock lk{mutex};

    ImageIds deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = cache_image.info.resources < requested_info.resources;

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // g2-arm64 (from uncharted_Linux fddcf62): insert() may have grown slot_images and moved
        // every image, leaving `cache_image` in freed storage: look it up again.
        auto& old_image = slot_images[cache_image_id];

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = old_image.usage;
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&old_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last >
        NumFramesBeforeRemoval(cache_image.info);

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        UNREACHABLE_MSG("Encountered unresolvable image overlap with equal memory address.");
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // We need to have a larger, already allocated image to copy this one into
                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                    FreeImage(cache_image_id);
                }
            }
        }
    }

    return {merged_image_id, -1, -1};
}

static bool UploadCoversExpandedLayers(const Image& old_image, const Image& expanded) {
    const auto& src = old_image.info;
    const auto& dst = expanded.info;
    if (True(old_image.flags & (ImageFlagBits::Dirty | ImageFlagBits::GpuModified)) ||
        src.guest_address != dst.guest_address || src.pixel_format != dst.pixel_format ||
        src.size != dst.size || src.pitch != dst.pitch || src.type != dst.type ||
        src.tile_mode != dst.tile_mode || src.array_mode != dst.array_mode ||
        src.bank_swizzle != dst.bank_swizzle || src.alt_tile != dst.alt_tile ||
        src.props.is_pow2 != dst.props.is_pow2 || src.props.is_tiled != dst.props.is_tiled ||
        src.props.is_block != dst.props.is_block || src.props.is_depth || dst.props.is_depth ||
        src.props.is_volume || dst.props.is_volume || src.num_bits != dst.num_bits ||
        src.num_samples != 1 || dst.num_samples != 1 ||
        src.resources.levels != 1 || dst.resources.levels != 1 ||
        src.resources.layers == 0 || src.resources.layers >= dst.resources.layers) {
        return false;
    }

    const auto& old_level = src.mips_layout[0];
    const auto& new_level = dst.mips_layout[0];
    // Both images use the same CPU bytes for their common array layers.
    return old_level.offset == 0 && new_level.offset == 0 &&
           old_level.pitch == new_level.pitch && old_level.height == new_level.height &&
           old_level.pitch >= src.size.width && old_level.height >= src.size.height &&
           old_level.size != 0 && old_level.size == src.guest_size &&
           new_level.size == dst.guest_size &&
           u64(old_level.size) * dst.resources.layers == u64(new_level.size) * src.resources.layers;
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    const bool upload_is_authoritative =
        BbSettings::Get().spider_man && UploadCoversExpandedLayers(src_image, new_image) &&
        !buffer_cache.IsRegionGpuModified(new_image.info.guest_address, new_image.info.guest_size);
    RefreshImage(new_image);
    if (upload_is_authoritative && False(new_image.flags & ImageFlagBits::Dirty)) {
        BbStats::image_expand_copy_bytes_saved.fetch_add(src_image.info.guest_size,
                                                         std::memory_order_relaxed);
    } else {
        runtime.CopyImage(&src_image, &new_image);
    }

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

namespace {
/// g2-arm64 diagnosis: BB_POOL_LOG=<hex guest address>: image lookups at that address, the image
/// handed out, creations and frees, while toggle bit 58 (PoolLog) is set.
VAddr PoolLogAddress() {
    static const VAddr address = [] {
        const char* env = std::getenv("BB_POOL_LOG");
        return env ? static_cast<VAddr>(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    return address;
}
bool PoolLogging(VAddr address) {
    return address && address == PoolLogAddress() && BbToggle::Disabled(BbToggle::PoolLog);
}
void PoolLog(const char* what, const ImageInfo& info, u32 binding, u32 image_index,
             const ImageInfo* resolved) {
    static std::atomic<u32> lines{0};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 6000) {
        return;
    }
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
    std::printf("Pool %lld f%u %s %ux%u %s b%u -> #%u %ux%u\n", ms,
                VideoCore::g_guest_frames.load(std::memory_order_relaxed), what, info.size.width,
                info.size.height, vk::to_string(info.pixel_format).c_str(), binding, image_index,
                resolved ? resolved->size.width : 0u, resolved ? resolved->size.height : 0u);
}

} // namespace

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    std::scoped_lock lock{mutex};

    u64 key_hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
                   u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
                   u64(exact_fmt) << 63;
    key_hash = (key_hash ^ key_hash >> 33) * 0xFF51AFD7ED558CCDull;
    key_hash = (key_hash ^ key_hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    key_hash ^= key_hash >> 33;
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    const auto still_exact = [&] {
        if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id) {
            return false;
        }
        const Image& image = slot_images[cached.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               image.info.guest_address == info.guest_address &&
               image.info.guest_size == info.guest_size && image.info.size == info.size &&
               image.info.pixel_format == info.pixel_format;
    };
    if ((cached.generation == RegistryGeneration() || still_exact()) &&
        cached.address == info.guest_address &&
        cached.size == info.guest_size && cached.extent == info.size &&
        cached.format == info.pixel_format && cached.type == info.type &&
        cached.exact_fmt == exact_fmt && cached.binding == desc.type &&
        cached.levels == info.resources.levels && cached.layers == info.resources.layers &&
        !BbToggle::Disabled(BbToggle::FindImageCache)) {
        Image& image = slot_images[cached.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        if (PoolLogging(info.guest_address)) {
            PoolLog("find(cached)", info, static_cast<u32>(desc.type), cached.image_id.index,
                    &image.info);
        }
        if (cached.view_mip > 0) {
            desc.view_info.range.base.level = cached.view_mip;
        }
        if (cached.view_slice > 0) {
            desc.view_info.range.base.layer = cached.view_slice;
        }
        return cached.image_id;
    }

    ImageIds image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.info.resources < info.resources) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    const bool created = !image_id;
    if (!image_id) {
        image_id = slot_images.insert(instance, runtime, slot_image_views, info);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    if (PoolLogging(info.guest_address)) {
        PoolLog(created ? "find(new)" : "find", info, static_cast<u32>(desc.type), image_id.index,
                &image.info);
    }
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    cached = FindImageCacheEntry{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .generation = RegistryGeneration(),
        .image_id = image_id,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    if (size == 0 || size > std::numeric_limits<VAddr>::max() - address) {
        return {};
    }
    // Only images that start at the requested address are eligible. They are all
    // registered on its first page, even when the buffer spans many other pages.
    const u64 first_page = address >> Traits::PageBits;
    const u64 extra_pages = ((address + size - 1) >> Traits::PageBits) - first_page;
    if (extra_pages != 0 && BbSettings::Get().spider_man) {
        BbStats::spider_alias_pages_skipped.fetch_add(extra_pages, std::memory_order_relaxed);
    }
    const auto* images = page_table.find(first_page);
    if (!images) {
        return {};
    }
    ImageId first;
    ImageId exact;
    size_t count = 0;
    for (const ImageId image_id : *images) {
        const auto& image = slot_images[image_id];
        if (image.info.guest_address != address || !image.Overlaps(address, size) ||
            True(image.flags & ImageFlagBits::Picked) ||
            (ensure_valid && !image.SafeToDownload())) {
            continue;
        }
        if (count++ == 0) {
            first = image_id;
        }
        if (!exact && image.info.guest_size == size) {
            exact = image_id;
        }
    }
    if (count == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return first;
    }
    if (count != 0 && !exact) {
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return exact;
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        runtime.NoteImageWrite(image);
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled ||
            (image.info.size.width <= 8 && !BbSettings::Get().spider_man)) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
            if ((IsSpiderFenceImage(image) || SpiderResultSurface(image)) &&
                BbSettings::Get().spider_man) {
                spider_readback_writes.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (TinyReadback(image)) {
            std::unique_lock lk{download_images_mutex};
            tiny_download_images.emplace(image_id);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (memo && !BbToggle::Disabled(BbToggle::TextureViewMemo)) {
        if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id) {
            return slot_image_views[memo->view_id];
        }
        ImageView& view = image.FindView(desc.view_info);
        const auto& ids = image.backing->image_view_ids;
        const u32 last = image.backing->last_view;
        memo->image_id = image_id;
        memo->backing = image.backing;
        memo->view_id = last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last]
                                                                                    : ids.back();
        return view;
    }
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    runtime.NoteImageWrite(image);
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled ||
            (image.info.size.width <= 8 && !BbSettings::Get().spider_man))) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
        if ((IsSpiderFenceImage(image) || SpiderResultSurface(image)) &&
            BbSettings::Get().spider_man) {
            spider_readback_writes.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (TinyReadback(image)) {
        std::unique_lock lk{download_images_mutex};
        tiny_download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        surface_metas.emplace(desc.info.meta_info.cmask_addr,
                              MetaDataInfo{.type = MetaType::CMask});
        image.info.meta_info.cmask_addr = desc.info.meta_info.cmask_addr;
    }

    if (desc.info.meta_info.fmask_addr) {
        surface_metas.emplace(desc.info.meta_info.fmask_addr,
                              MetaDataInfo{.type = MetaType::FMask});
        image.info.meta_info.fmask_addr = desc.info.meta_info.fmask_addr;
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        surface_metas.emplace(desc.info.meta_info.htile_addr,
                              MetaDataInfo{.type = MetaType::HTile,
                                           .clear_mask = image.info.meta_info.htile_clear_mask});
        image.info.meta_info.htile_addr = desc.info.meta_info.htile_addr;
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageInRegion(desc.info.stencil_addr, desc.info.stencil_size,
                             [&](ImageId image_id, Image& image) {
                                 if (image.info.guest_address == desc.info.stencil_addr) {
                                     stencil_id = image_id;
                                 }
                             });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = slot_images.insert(instance, runtime, slot_image_views, info);
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        // g2-arm64 (from uncharted_Linux fddcf62): insert() above may have grown slot_images and
        // moved every image, leaving `image` in freed storage: look the depth image up again.
        stencil_image.AssociateDepth(image_id, slot_images[image_id].image_uid);
    }

    return slot_images[image_id].FindView(desc.view_info, false);
}

namespace {
/// g2-arm64 diagnosis (BB_REFRESH_LOG=1): images the GPU wrote (render targets, depth) that are
/// uploaded again from guest memory, with the reason; the first 80 and a count every 5 s.
void NoteGpuImageUpload(const Image& image, u32 mips_uploaded) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_REFRESH_LOG");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::atomic<u64> count{0}, printed{0};
    static std::atomic<s64> window{0};
    count.fetch_add(1, std::memory_order_relaxed);
    if (printed.fetch_add(1, std::memory_order_relaxed) < 80) {
        std::printf("Refresh of a GPU-written image: 0x%llx+0x%llx %ux%u %s mips %u/%u layers %u%s%s%s "
                    "frame %u\n",
                    static_cast<unsigned long long>(image.info.guest_address),
                    static_cast<unsigned long long>(image.info.guest_size), image.info.size.width,
                    image.info.size.height, vk::to_string(image.info.pixel_format).c_str(),
                    mips_uploaded, image.info.resources.levels, image.info.resources.layers,
                    True(image.flags & ImageFlagBits::CpuDirty) ? " CpuDirty" : "",
                    True(image.flags & ImageFlagBits::GpuDirty) ? " GpuDirty" : "",
                    True(image.flags & ImageFlagBits::MaybeCpuDirty) ? " MaybeCpuDirty" : "",
                    VideoCore::g_guest_frames.load(std::memory_order_relaxed));
    }
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 start = window.load(std::memory_order_relaxed);
    if (!start) {
        window.store(now, std::memory_order_relaxed);
    } else if (now - start >= 5 && window.compare_exchange_strong(start, now)) {
        std::printf("Refreshes of GPU-written images over %lld s: %llu\n",
                    static_cast<long long>(now - start),
                    static_cast<unsigned long long>(count.exchange(0)));
    }
}
} // namespace

void TextureCache::NoteFreeImage(ImageId image_id, u32 line) {
    const Image& image = slot_images[image_id];
    if (PoolLogging(image.info.guest_address)) {
        char what[32];
        std::snprintf(what, sizeof(what), "free@%u", line);
        PoolLog(what, image.info, 0, image_id.index, &image.info);
    }
}

// g2-arm64 diagnosis (BB_ZERO_UPLOAD_LOG=1): an image about to be uploaded from guest memory
// whose first page is all zeros - a texture whose bytes only ever reached the GPU (a copy made
// there), uploaded again from memory the guest never received them in?
static void NoteZeroUpload(const Image& image) {
    static std::atomic<u32> lines{0};
    const size_t size = std::min<size_t>(image.info.guest_size, 4096);
    const u8* addr = std::bit_cast<const u8*>(image.info.guest_address);
    for (size_t i = 0; i < size; ++i) {
        if (addr[i] != 0) {
            return;
        }
    }
    if (lines.fetch_add(1, std::memory_order_relaxed) < 400) {
        std::printf("Zero upload: 0x%llx %ux%u %s %llu bytes, f%u\n",
                    static_cast<unsigned long long>(image.info.guest_address),
                    image.info.size.width, image.info.size.height,
                    vk::to_string(image.info.pixel_format).c_str(),
                    static_cast<unsigned long long>(image.info.guest_size),
                    VideoCore::g_guest_frames.load(std::memory_order_relaxed));
    }
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    BbStats::Timer timer{BbStats::t_refresh};

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        const u64 hash = MaybeDirtyHash(image);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);

    boost::container::small_vector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];

        // Protect GPU modified resources from accidental CPU reuploads.
        // g2-arm64 (from uncharted_Linux 4f5a95a, e0baa3b): every upload records the guest
        // memory it saw, not only uploads of images the GPU had already written. An image the
        // GPU writes after an upload from the buffer cache (GpuDirty: a storage image's first
        // binding) or from a plain texture otherwise had no reference, and the first CPU write
        // anywhere in its page replaced the GPU's contents with stale guest memory (Bloodborne:
        // a 1x1 exposure texture computed once, its character creation preview black).
        // Only for images the GPU writes or may write (small ones, targets, storage images): a
        // streamed texture hashed here cost the GPU thread its whole size again on every upload.
        const bool track = (is_gpu_modified && !is_gpu_dirty) || mip_size <= 64_KB ||
                           image.usage.storage || image.usage.render_target ||
                           image.usage.depth_target;
        if (track) {
            const u8* mip_addr = std::bit_cast<u8*>(image.info.guest_address) + mip_offset;
            const u64 mip_hash = XXH3_64bits(mip_addr, mip_size);
            if (is_gpu_modified && !is_gpu_dirty && image.mip_hashes[m] == mip_hash) {
                continue;
            }
            image.mip_hashes[m] = mip_hash;
        }

        const u32 extent_width = mip_pitch ? std::min(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }
    if (is_gpu_modified) {
        NoteGpuImageUpload(image, static_cast<u32>(image_copies.size()));
    }

    static const bool zero_log = std::getenv("BB_ZERO_UPLOAD_LOG") != nullptr;
    if (zero_log &&
        !buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size)) {
        NoteZeroUpload(image);
    }

    scheduler.EndRendering();

    // Use a smaller staging/dispatch window when only a subset of mips needs a copy.
    // Volume addressing and GPU-written buffers keep their original layout and lookup.
    std::optional<ImageInfo> window;
    if (BbSettings::Get().spider_man && !is_gpu_dirty && !image.info.props.is_volume &&
        image_copies.size() < num_mips) {
        const u32 first = image_copies.front().imageSubresource.mipLevel;
        const u32 last = image_copies.back().imageSubresource.mipLevel;
        const u32 begin = image.info.mips_layout[first].offset;
        const auto& final_mip = image.info.mips_layout[last];
        const u32 end = final_mip.offset + final_mip.size;
        const u32 bytes_per_texel = image.info.num_bits / 8;
        bool dense = begin < end && end <= image.info.guest_size;
        u32 expected = begin;
        for (u32 level = first; dense && level <= last; ++level) {
            const auto& mip = image.info.mips_layout[level];
            dense = mip.offset == expected && mip.size <= end - expected;
            expected += mip.size;
        }
        const bool complete_tiles = !image.info.props.is_tiled ||
                                    (bytes_per_texel && (end - begin) % (64 * bytes_per_texel) == 0);
        const bool smaller = end - begin < image.info.guest_size;
        if (dense && expected == end && complete_tiles && smaller &&
            !buffer_cache.IsRegionGpuModified(image.info.guest_address + begin, end - begin)) {
            window = image.info;
            window->guest_address += begin;
            window->guest_size = end - begin;
            window->resources.levels = last - first + 1;
            for (u32 level = first; level <= last; ++level) {
                auto& mip = window->mips_layout[level - first];
                mip = image.info.mips_layout[level];
                mip.offset -= begin;
            }
            for (auto& copy : image_copies) {
                copy.bufferOffset -= begin;
            }
            BbStats::image_upload_bytes_saved.fetch_add(image.info.guest_size - window->guest_size,
                                                        std::memory_order_relaxed);
        }
    }
    const auto& upload = window ? *window : image.info;
    BbStats::image_upload_bytes.fetch_add(upload.guest_size, std::memory_order_relaxed);
    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(upload.guest_address, upload.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, upload);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    const bool staged = buffer != in_buffer || in_buffer->mem_type == MemoryType::HostUncached;
    runtime.UploadImage(&image, buffer, image_copies, offset, staged ? upload.guest_size : 0);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias) {
    const u32 bias_bits = std::bit_cast<u32>(extra_lod_bias);
    const u64 variant = u64(is_depth) << 32 | bias_bits;

    std::scoped_lock lock{samplers_mutex};
    SamplerLookup* recent = nullptr;
    if (BbSettings::Get().spider_man) {
        const u64 mixed = (sampler.raw0 ^ std::rotl(sampler.raw1, 17) ^ variant) *
                          0x9E3779B97F4A7C15ull;
        recent = &recent_samplers[mixed >> (64 - 5)];
        if (recent->handle && recent->tick == gc_tick && recent->sharp0 == sampler.raw0 &&
            recent->sharp1 == sampler.raw1 && recent->variant == variant) {
            return recent->handle;
        }
    }

    // The fast lookup is exact. On a miss, use the existing sampler cache and lifetime rules.
    const u64 hash = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                 u64(bias_bits));
    const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                        is_depth, extra_lod_bias);
    if (new_sampler) {
        it.value().lru_id = sampler_lru_cache.Insert(hash, gc_tick);
    } else {
        sampler_lru_cache.Touch(it->second.lru_id, gc_tick);
    }

    const auto handle = it->second.Handle();
    if (recent) {
        *recent = {sampler.raw0, sampler.raw1, variant, gc_tick, handle};
    }
    return handle;
}

void TextureCache::RegisterImage(ImageId image_id) {
    BbStats::images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    image_registry.Change(image.info.guest_address, image.info.guest_size,
                          BbSettings::Get().spider_man);
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    registered_image_bytes += Common::AlignUp(image.info.guest_size, 1024);
    image.lru_id = lru_cache.Insert(image_id, gc_tick);
    image.lru_touched_tick = gc_tick;
    ForEachPage(image.info.guest_address, image.info.guest_size,
                [this, image_id](u64 page) { page_table[page].push_back(image_id); });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    image_registry.Change(image.info.guest_address, image.info.guest_size,
                          BbSettings::Get().spider_man);
    lru_cache.Free(image.lru_id);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    registered_image_bytes -= Common::AlignUp(image.info.guest_size, 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        if (page_it == nullptr) {
            UNREACHABLE_MSG("Unregistering unregistered page=0x{:x}", page << PageShift);
            return;
        }
        auto& image_ids = *page_it;
        const auto vector_it = std::ranges::find(image_ids, image_id);
        if (vector_it == image_ids.end()) {
            ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}", page << PageShift);
            return;
        }
        image_ids.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    if (!image.IsTracked()) {
        // Re-track the whole image
        image.track_addr = image_begin;
        image.track_addr_end = image_end;
        tracker.UpdatePageWatchers<1>(image_begin, image.info.guest_size);
    } else {
        if (image_begin < image.track_addr) {
            TrackImageHead(image_id);
        }
        if (image.track_addr_end < image_end) {
            TrackImageTail(image_id);
        }
    }
}

void TextureCache::TrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    if (image_begin == image.track_addr) {
        return;
    }
    ASSERT(image.track_addr != 0 && image_begin < image.track_addr);
    const auto size = image.track_addr - image_begin;
    image.track_addr = image_begin;
    tracker.UpdatePageWatchers<1>(image_begin, size);
}

void TextureCache::TrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_end == image.track_addr_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0 && image.track_addr_end < image_end);
    const auto addr = image.track_addr_end;
    const auto size = image_end - image.track_addr_end;
    image.track_addr_end = image_end;
    tracker.UpdatePageWatchers<1>(addr, size);
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!image.IsTracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    image.track_addr = 0;
    image.track_addr_end = 0;
    if (size != 0) {
        tracker.UpdatePageWatchers<false>(addr, size);
    }
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (!image.IsTracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(image_begin, size);
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (!image.IsTracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers<false>(addr, size);
}

void TextureCache::GarbageCollectImages() {
    const auto now = std::chrono::steady_clock::now();
#ifdef __ANDROID__
    const bool retain_recent = BbSettings::Get().spider_man && !BbGcBudget::Short();
    if (retain_recent) {
        if (now < gc_next_image_scan && total_used_memory < critical_gc_memory) {
            return;
        }
        gc_next_image_scan = now + std::chrono::milliseconds(100);
    }
#else
    constexpr bool retain_recent = false;
#endif
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // bbport: on integrated GPUs (Steam Deck) the usage covers system-memory heaps holding
        // much more than images (buffers backing guest memory), and the startup budget left
        // ~1 GB after its 8 GB system reserve: usage stayed above the critical mark, so the
        // collector evicted images used two or three frames ago on every submission and wrote
        // GPU-written ones back. Compare with the driver's current budget instead.
        // BB_GC_BUDGET_MB=N: this rule with a fixed budget on any GPU (tests on a desktop).
#ifdef __ANDROID__
        const u64 forced_budget=BbGcBudget::Bytes();
        BbGcBudget::ReportUsage(total_used_memory);
#else
        static const u64 forced_budget=[] {const char* env=std::getenv("BB_GC_BUDGET_MB");return env?std::strtoull(env,nullptr,10)<<20:0;}();
#endif
        if (instance.IsIntegrated() || forced_budget) {
            const u64 budget = forced_budget ? forced_budget : instance.GetDeviceMemoryBudgetNow();
            if (budget != 0) {
                trigger_gc_memory = budget / 10 * 7;
                pressure_gc_memory = budget / 100 * 85;
                critical_gc_memory = budget / 100 * 95;
            }
        }
    }
    // From uncharted-android 0.2.5: use seconds below pressure, not a handful of
    // GPU submissions. Briefly off-screen textures remain warm instead of re-uploading.
    const u64 second = u64(std::chrono::duration_cast<std::chrono::seconds>(
                               now.time_since_epoch()).count());
    if (second != gc_second) {
        const u64 history = gc_tick_at_second.size();
        const u64 elapsed = std::min(second - gc_second, history);
        for (u64 i = 0; i < elapsed; ++i) {
            gc_tick_at_second[(second - i) % history] = gc_tick;
        }
        gc_second = second;
    }
    static const u64 base_idle=[]{const char* v=std::getenv("BB_GC_IDLE_SECONDS");return std::clamp<u64>(v?std::strtoull(v,nullptr,10):20,1,63);}();
#ifdef __ANDROID__
    const u64 idle_seconds=BbGcBudget::Short()?std::min<u64>(base_idle,5):base_idle;
#else
    const u64 idle_seconds=base_idle;
#endif
    const u64 idle_tick=gc_tick_at_second[(second-idle_seconds)%gc_tick_at_second.size()];
    const u64 recent_tick = gc_tick_at_second[(second - 8) % gc_tick_at_second.size()];
    if (retain_recent && total_used_memory >= pressure_gc_memory) {
        // Keep reusable staging allocations until the driver reports that more memory is
        // needed. Recheck after trimming, and keep the full reclaim at critical pressure.
        constexpr u64 headroom = 32_MB;
        const u64 target = total_used_memory >= critical_gc_memory
                               ? std::numeric_limits<u64>::max()
                               : total_used_memory - pressure_gc_memory + headroom;
        const u64 reclaimed = runtime.GetStagingPool().TrimForTexturePressure(target);
        if (reclaimed != 0) {
            BbStats::pressure_staging_bytes_freed.fetch_add(reclaimed, std::memory_order_relaxed);
            total_used_memory = instance.CanReportMemoryUsage() ? instance.GetDeviceMemoryUsage()
                                                                 : total_used_memory;
        }
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    // Keep an older publication ahead of a synchronous eviction download or untracking.
    scheduler.WaitGuestReadbackSignals();
    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;
    u32 visited=0;
    u64 below_tick=0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        // bbport: critical used 160 ticks, longer than pressure's 80, so the aggressive pass
        // never freed more than the first one (#256).
        ticks_to_destroy = aggresive ? 40 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
        below_tick=gc_tick-ticks_to_destroy;
        if(!pressured && !aggresive)below_tick=std::min(below_tick,idle_tick);
        if (retain_recent && pressured && total_used_memory < critical_gc_memory) {
            below_tick = std::min(below_tick, recent_tick);
        }
        visited=0;
    };
    const auto clean_up = [&](ImageId image_id) {
        if (num_deletions == 0 || ++visited>256) {
            return true;
        }
        auto& image = slot_images[image_id];
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        // An ineligible old image must not consume a deletion slot or starve the LRU.
        if((tiled && download) || (download && !pressured)){
            lru_cache.Touch(image.lru_id,gc_tick);return false;
        }
        --num_deletions;
        if (download) {
            // bbport: synchronously, while the image still protects its pages. A deferred
            // write-back landed after FreeImage had unprotected them, over whatever the game
            // had meanwhile stored there (e.g. its heap after unloading an area).
            DownloadImageMemory(image_id, true);
            ++gc_downloads;
        }
        ++gc_evictions;
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    lru_cache.ForEachItemBelow(below_tick, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        lru_cache.ForEachItemBelow(below_tick, clean_up);
    }
    // bbport: evictions under memory pressure, at most every 5 s (BB_FRAME_STATS or not).
    if (pressured || gc_downloads != 0) {
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: memory pressure, %llu of %llu MiB (critical %llu): "
                        "%llu images evicted, %llu written back since the last report "
                        "(registered images: %llu MiB guest size)\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20),
                        (unsigned long long)gc_evictions, (unsigned long long)gc_downloads,
                        (unsigned long long)(registered_image_bytes >> 20));
            gc_report_time = now;
            gc_evictions = gc_downloads = 0;
        }
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;
    bool evicted = false;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](u64 hash) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        const size_t lru_id = samplers.at(hash).lru_id;
        samplers.erase(hash);
        evicted = true;
        sampler_lru_cache.Free(lru_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }

    if (evicted) {
        recent_samplers.fill({});
    }
}

void TextureCache::RunGarbageCollector() {
    SCOPE_EXIT {
        ++gc_tick;
    };

    GarbageCollectImages();
    GarbageCollectSamplers();
}

void TextureCache::TouchImage(const Image& image) {
    if (image.lru_touched_tick == gc_tick) {
        return;
    }
    image.lru_touched_tick = gc_tick;
    lru_cache.Touch(image.lru_id, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(!image.IsTracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        surface_metas.erase(meta_info.cmask_addr);
    }
    if (meta_info.fmask_addr) {
        surface_metas.erase(meta_info.fmask_addr);
    }
    if (meta_info.htile_addr) {
        surface_metas.erase(meta_info.htile_addr);
    }

    {
        std::unique_lock lk{download_images_mutex};
        RemoveSpiderDemandReadback(image_id);
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
        tiny_download_images.erase(image_id);
    }

    // g2-arm64 experiment (BB_NO_FREE_IMAGES=1): the Vulkan images of deleted cache entries are
    // kept (leaked), to rule out GPU work still using them.
    static const bool no_free_images = std::getenv("BB_NO_FREE_IMAGES") != nullptr;
    if (no_free_images) {
        return;
    }
    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.erase(image_view_id);
            }
        }
        slot_images.erase(image_id);
    });
}

} // namespace VideoCore
