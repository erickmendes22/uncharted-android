// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/texture_cache/elden_coherence.h"
#include <cstdlib>
#include <chrono>
#include <boost/container/small_vector.hpp>
#include "video_core/renderer_vulkan/elden_delivery.h"
#include "video_core/renderer_vulkan/elden_candidate.h"
#include "video_core/renderer_vulkan/elden210.h"
#include <boost/container/static_vector.hpp>
#include <xxhash.h>
#include "video_core/texture_cache/elden_tiles.h"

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
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/elden_image_cache.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/image_lookup.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"
#include "video_core/texture_cache/volume_image.h"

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
                                const Vulkan::StagingBufferRef& download, u64 offset = 0) {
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
    runtime.DownloadImage(&image, download.buffer, std::span{&copy, 1});
}

void TextureCache::QueueExposureReadback(ImageId image_id) {
    const auto& info = slot_images[image_id].info;
    if (!info.guest_address || info.pixel_format != vk::Format::eR32G32Sfloat ||
        info.type != AmdGpu::ImageType::Color2D || info.size != Extent3D{1, 1, 1} ||
        info.resources != SubresourceExtent{} || info.num_samples != 1 ||
        info.guest_size < sizeof(float) * 2 ||
        (info.props.is_tiled && info.array_mode != AmdGpu::ArrayMode::Array1DTiledThin1)) {
        return;
    }
    std::scoped_lock lock{download_images_mutex};
    download_images.erase(image_id);
    tiny_download_images.erase(image_id);
    std::erase(exposure_downloads, image_id);
    exposure_downloads.push_back(image_id);
}

void TextureCache::DownloadExposureSamples() {
    if (exposure_downloads.empty()) {
        return;
    }
    constexpr u64 stride = 16;
    constexpr u32 max_exposure_age = 4;
    const u32 frame = g_guest_frames.load(std::memory_order_relaxed);
    const bool needs_sample = !completed_exposure ||
                              frame - completed_exposure->frame > max_exposure_age;
    std::erase_if(exposure_downloads, [&](ImageId id) { return !slot_images[id].SafeToDownload(); });
    if (exposure_downloads.empty()) return;
    const auto first = EldenDelivery::FirstCopy(exposure_downloads.size(), needs_sample,
                                                 EldenCandidate::Enabled());
    const auto staging = runtime.GetStagingPool().Request(
        (exposure_downloads.size() - first) * stride, MemoryType::HostCached, stride, !needs_sample);
    boost::container::small_vector<VAddr, 4> addresses;
    addresses.reserve(exposure_downloads.size());
    for (const auto id : exposure_downloads) {
        auto& image = slot_images[id];
        addresses.push_back(image.info.guest_address);
        if (addresses.size() <= first) continue;
        const vk::BufferImageCopy copy{
            .bufferOffset = staging.offset + (addresses.size() - 1 - first) * stride,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {1, 1, 1},
        };
        runtime.DownloadImage(&image, staging.buffer, std::span{&copy, 1});
    }
    exposure_downloads.clear();
    using Clock = std::chrono::steady_clock;
    struct Stats {
        Clock::time_point start = Clock::now();
        unsigned batches{}, copies{}, skipped{}, waits{}, failures{};
        double wait_ms{};
    };
    static thread_local Stats stats;
    ++stats.batches;
    stats.copies += static_cast<unsigned>(addresses.size() - first);
    stats.skipped += static_cast<unsigned>(first);
    const u64 sequence = ++exposure_sequence;
    const auto read_sample = [staging, frame, sequence](size_t i) {
        ExposureSample sample{.value = {}, .frame = frame, .sequence = sequence};
        std::memcpy(sample.value.data(), staging.mapped + i * stride, sizeof(sample.value));
        return sample;
    };
    if (needs_sample) {
        const auto begin = Clock::now();
        scheduler.Finish();
        ++stats.waits;
        stats.wait_ms += std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        staging.Invalidate();
        completed_exposure = read_sample(addresses.size() - 1);
    } else {
        // Retire the sample on the draw scheduler after a normal submission. Publish the last
        // completed exposure before the guest fence and keep new readbacks away from freed guest
        // buffers. Only startup or a stale stream needs to wait for the current texel.
        scheduler.DeferOperation([this, staging, read_sample, last = addresses.size() - first - 1] {
            staging.Invalidate();
            const auto sample = read_sample(last);
            if (!completed_exposure || sample.sequence > completed_exposure->sequence) {
                completed_exposure = sample;
            }
            runtime.GetStagingPool().FreeDeferred(staging);
        });
    }

    auto* memory = Core::Memory::Instance();
    static unsigned reported = 0;
    for (size_t i = 0; i < addresses.size(); ++i) {
        const auto sample = needs_sample ? read_sample(i) : *completed_exposure;
        const auto& value = sample.value;
        const bool published = memory->TryWriteBacking(
            std::bit_cast<void*>(addresses[i]), value.data(), sizeof(value));
        if (!published) ++stats.failures;
        if (reported < 8) {
            ++reported;
            std::printf("Elden exposure readback: addr=%#llx, RG32F=(%g, %g), published=%d, frame age=%u, waited=%d\n",
                        static_cast<unsigned long long>(addresses[i]), value[0], value[1],
                        published, frame - sample.frame, needs_sample);
        }
    }
    const auto now = Clock::now();
    if (now - stats.start >= std::chrono::seconds(5)) {
        std::printf("ER224 exposure seconds=%.3f batches=%u copies=%u skipped=%u waits=%u wait-ms=%.3f failures=%u\n",
                    std::chrono::duration<double>(now - stats.start).count(), stats.batches,
                    stats.copies, stats.skipped, stats.waits, stats.wait_ms, stats.failures);
        stats = {};
    }
}

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    DownloadExposureSamples();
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
            const auto download =
                runtime.GetStagingPool().Request(size_bytes, MemoryType::HostCached, alignment);
            for (const auto& copy : pending) {
                RecordImageDownload(runtime, slot_images[copy.id], download, copy.offset);
            }
            {
                BbStats::WaitTimer timer{BbStats::linear_readback_wait_ns};
                scheduler.Finish();
            }
            BbStats::linear_readback_batches.fetch_add(1, std::memory_order_relaxed);
            BbStats::linear_readback_bytes.fetch_add(size_bytes, std::memory_order_relaxed);
            download.Invalidate();
            for (const auto& copy : pending) {
                const auto address = slot_images[copy.id].info.guest_address;
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(address),
                                                          download.mapped + copy.offset, copy.size);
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

void TextureCache::CheckEldenAtlas(ImageId id) {
    std::scoped_lock lock{mutex};
    auto& im=slot_images[id];
    const auto& info=im.info;
    const auto frame=g_guest_frames.load(std::memory_order_relaxed);
    if (im.er_atlas_frame==frame || info.num_samples!=1 || info.props.is_depth ||
        !Er210::Atlas(info.props.is_block, im.usage.render_target || im.usage.storage ||
            True(im.flags & (ImageFlagBits::GpuModified | ImageFlagBits::GpuDirty)),info.guest_size)) return;
    const auto addr=info.guest_address;
    const auto size=info.guest_size;
    if (!Core::Memory::Instance()->IsHostMapped(addr,size) ||
        buffer_cache.IsRegionGpuModified(addr,size) || buffer_cache.IsRangeGpuWritten(addr,size)) return;
    // Limit full scans of static atlases. Page write tracking stays active between scans.
    if (im.er_atlas_frame!=~0u && frame-im.er_atlas_frame<16) return;
    ++Er210::stats.checks;
    Er210::stats.hashed+=size;
    const auto hash=MaybeDirtyHash(im);
    if (Er210::Refresh(im.er_atlas_frame,im.er_atlas_hash,hash)) {
        if (im.er_atlas_frame!=~0u) ++Er210::stats.changed;
        im.flags &= ~ImageFlagBits::MaybeCpuDirty;
        im.flags |= ImageFlagBits::CpuDirty;
    }
    im.er_atlas_hash=hash;
    im.er_atlas_frame=frame;
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0 || (BbSettings::Get().elden_ring &&
        False(image.flags & ImageFlagBits::MaybeCpuDirty))) {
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
        } else if (BbSettings::Get().elden_ring && !image.info.props.is_depth && image.info.num_samples == 1 &&
                   (image.info.props.is_block || image.info.guest_size <= 2_MB) &&
                   False(image.flags & (ImageFlagBits::GpuModified | ImageFlagBits::CpuDirty)) &&
                   image.IsTracked() &&
                   Core::Memory::Instance()->IsHostMapped(image_begin, image.info.guest_size)) {
            // Losing protection on even one shared edge lets later writes bypass
            // the fault handler. Revalidate all mip bytes before sampling again.
            MarkAsMaybeDirty(image_id, image);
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
    if (!max_size) {
        return;
    }
    if (whole_range) {
        ForEachImageInRegion(address, max_size, [&](ImageId, Image& image) {
            image.flags |= ImageFlagBits::GpuDirty;
        });
        return;
    }

    // shadPS4: follow consecutive images written through a single buffer descriptor
    // (for example luma/chroma planes). Do not mark unrelated images in an oversized V#.
    const VAddr end = address + max_size;
    VAddr next = address;
    while (next < end) {
        VAddr next_end = next;
        ForEachImageInRegion(next, 1, [&](ImageId, Image& image) {
            if (image.info.guest_address != next) {
                if (next == address && BbSettings::Get().elden_ring &&
                    EldenCoherence::InteriorWrite(image.info.guest_address, image.info.guest_size,
                        address, max_size, image.usage.texture && image.info.num_samples == 1 &&
                        !image.info.props.is_depth, image.usage.storage || image.usage.render_target ||
                        image.usage.depth_target || True(image.flags & ImageFlagBits::GpuModified))) {
                    image.flags |= ImageFlagBits::GpuDirty;
                    static unsigned partial;
                    if ((++partial & 255u) == 1)
                        std::printf("ER209 interior texture writes=%u BC=%u bytes=%zu\n",
                                    partial, unsigned(image.info.props.is_block), max_size);
                }
                return;
            }
            image.flags |= ImageFlagBits::GpuDirty;
            next_end = std::max<VAddr>(next_end, next + image.info.guest_size);
        });
        if (next_end == next) {
            break;
        }
        next = next_end;
    }
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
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
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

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
        new_info.resources = {
            std::max(requested_info.resources.levels, cache_image.info.resources.levels),
            std::max(requested_info.resources.layers, cache_image.info.resources.layers),
        };
        new_info.UpdateSize();
        const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // g2-arm64 (from uncharted_Linux fddcf62): insert() may have grown slot_images and moved
        // every image, leaving `cache_image` in freed storage: look it up again.
        auto& old_image = slot_images[cache_image_id];

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = old_image.usage;
        RefreshImage(old_image);
        // As in upstream shadPS4, the overlap copy only supplies shared subresources.
        // Initialize additional shadow or depth layers and mips from guest memory.
        if (new_info.num_samples == 1 &&
            !old_image.info.resources.Contains(new_info.resources)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&old_image, &new_image);

        if (BbSettings::Get().elden_ring) {
            static unsigned reported = 0;
            if (reported < 8) {
                ++reported;
                std::printf("Elden depth alias: addr=%#llx, %s %u mips/%u layers -> "
                            "%s %u mips/%u layers\n",
                            static_cast<unsigned long long>(new_info.guest_address),
                            vk::to_string(old_image.info.pixel_format).c_str(),
                            old_image.info.resources.levels, old_image.info.resources.layers,
                            vk::to_string(new_info.pixel_format).c_str(),
                            new_info.resources.levels, new_info.resources.layers);
            }
        }
        // A descriptor prepared earlier in the same draw must follow the new backing.
        if (old_image.binding.is_bound || old_image.binding.is_target) {
            old_image.binding.needs_rebind = 1u;
        }
        FreeImage(cache_image_id);
        TrackImage(new_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

ImageId TextureCache::ResolveDimensionOverlap(const ImageInfo& requested, ImageId old_id) {
    using enum AmdGpu::ImageType;
    const auto& cached = slot_images[old_id].info;
    const bool changes_dimension =
        (cached.type == Color1D && requested.type == Color2D) ||
        (cached.type == Color2D && requested.type == Color1D);
    if (!changes_dimension || !requested.IsSingleRowAliasOf(cached)) {
        return {};
    }

    // core024 preserves the producer when a guest addresses a single row through a view of a
    // different dimension. Vulkan requires separate images, so copy via a device-local buffer.
    const ImageInfo new_info = requested;
    const u64 size = u64(new_info.size.width) * (new_info.num_bits / 8);
    const ImageId id = slot_images.insert(instance, runtime, slot_image_views, new_info);
    RegisterImage(id);
    auto& src = slot_images[old_id];
    auto& dst = slot_images[id];
    dst.usage = src.usage;
    RefreshImage(src);
    // The guest memory range and layout are identical across the two views.
    dst.hash = src.hash;
    dst.mip_hashes = src.mip_hashes;
    static u32 reports = 0;
    const bool log_copy = BbSettings::Get().elden_ring && reports < 8;
    const bool inspect_row = log_copy && src.SafeToDownload() &&
                             src.info.pixel_format == vk::Format::eR16Sfloat &&
                             src.info.size.width == 1024;
    const auto scratch = runtime.GetStagingPool().Request(
        size, inspect_row ? MemoryType::HostCached : MemoryType::DeviceLocal, 4, inspect_row);
    runtime.CopyImageWithBuffer(&src, &dst, scratch.buffer, scratch.offset);
    if (inspect_row) {
        scheduler.DeferPriorityOperation([this, address = new_info.guest_address, scratch] {
            scratch.Invalidate();
            const auto row = std::span(reinterpret_cast<const u16*>(scratch.mapped), 1024u);
            const auto nonzero = std::ranges::count_if(row, [](u16 x) { return (x & 0x7fff) != 0; });
            const auto nonfinite =
                std::ranges::count_if(row, [](u16 x) { return (x & 0x7c00) == 0x7c00; });
            std::printf("Image row data: addr=%#llx, nonzero=%zu/1024, nonfinite=%zu, hash=%016llx\n",
                        static_cast<unsigned long long>(address), size_t(nonzero), size_t(nonfinite),
                        static_cast<unsigned long long>(XXH3_64bits(row.data(), row.size_bytes())));
            runtime.GetStagingPool().FreeDeferred(scratch);
        });
    }

    if (src.binding.is_bound || src.binding.is_target) {
        src.binding.needs_rebind = 1u;
    }
    if (log_copy) {
        ++reports;
        std::printf("Image dimension copy: addr=%#llx, %s -> %s, %s %ux1, GPU-written=%d\n",
                    static_cast<unsigned long long>(dst.info.guest_address),
                    src.info.type == Color1D ? "1D" : "2D",
                    dst.info.type == Color1D ? "1D" : "2D",
                    vk::to_string(dst.info.pixel_format).c_str(), dst.info.size.width,
                    int(src.SafeToDownload()));
    }
    FreeImage(old_id);
    TrackImage(id);
    return id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last >
        NumFramesBeforeRemoval(cache_image.info);

    if (BbSettings::Get().elden_ring && binding == BindingType::Texture &&
        image_info.guest_address == cache_image.info.guest_address &&
        (image_info.props.is_block || cache_image.info.props.is_block) &&
        !cache_image.SafeToDownload() && !EldenTiles::SameLayout(cache_image.info, image_info)) {
        // A recycled atlas can have a different pitch, format or mip tail.
        // Do not mutate an in-flight view or copy stale texels into the new one.
        return {merged_image_id, -1, -1};
    }

    // An incompatible Vulkan view dimension needs another backing.
    if (!IsViewTypeCompatible(image_info.type, cache_image.info.type) &&
        !IsViewTypeCompatible(cache_image.info.type, image_info.type)) {
        if (const auto recreated = ResolveDimensionOverlap(image_info, cache_image_id)) {
            return {recreated, -1, -1};
        }
        return {merged_image_id, -1, -1};
    }

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        if (image_info.props.is_volume && cache_image.info.props.is_volume &&
            (image_info.size != cache_image.info.size ||
             !SameVolumeTiling(cache_image.info, image_info))) {
            // The extent of a Vulkan 3D image is part of its sampling coordinates. A
            // descriptor for another extent needs its own backing, even at the same address.
            if (CanCopyVolumeAlias(cache_image.info, image_info)) {
                return {ExpandImage(image_info, cache_image_id), -1, -1};
            }
            if (safe_to_delete && !cache_image.SafeToDownload()) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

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
        const bool contains_resources =
            cache_image.info.resources.Contains(image_info.resources);
        if (contains_resources && (image_info.pixel_format != cache_image.info.pixel_format ||
                                   image_info.guest_size <= cache_image.info.guest_size ||
                                   pow2_padding_only)) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type && !contains_resources) {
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

        // A pool can reuse the same address for incompatible descriptors. Keep a
        // backing with outstanding GPU data and let FindImage allocate the requested layout.
        if (safe_to_delete && !cache_image.SafeToDownload()) {
            FreeImage(cache_image_id);
        }
        return {merged_image_id, -1, -1};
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

    const bool volume_alias = src_image.info.size != new_image.info.size &&
                              CanCopyVolumeAlias(src_image.info, new_image.info);
    const bool retain_source = volume_alias &&
                               VolumeCopyExtent(src_image.info.size, new_image.info.size, 0) !=
                                   src_image.info.size;
    const bool upload_is_authoritative =
        !volume_alias && BbSettings::Get().spider_man &&
        UploadCoversExpandedLayers(src_image, new_image) &&
        !buffer_cache.IsRegionGpuModified(new_image.info.guest_address, new_image.info.guest_size);
    if (volume_alias) {
        new_image.usage = src_image.usage;
        if (True(src_image.flags & ImageFlagBits::GpuModified)) {
            RefreshImage(src_image);
        }
    }
    RefreshImage(new_image);
    // The upload supplies the requested extent. Only preserve the old texels when
    // the cached image owns GPU-written data that the guest upload cannot recover.
    if (src_image.SafeToDownload()) {
        runtime.CopyImage(&src_image, &new_image);
    } else if (upload_is_authoritative && False(new_image.flags & ImageFlagBits::Dirty)) {
        BbStats::image_expand_copy_bytes_saved.fetch_add(src_image.info.guest_size,
                                                         std::memory_order_relaxed);
    }

    if (!retain_source) {
        if (src_image.binding.is_bound || src_image.binding.is_target) {
            src_image.binding.needs_rebind = 1u;
        }
        FreeImage(image_id);
    }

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

ImageId TextureCache::ReuseTarget(const TargetProof& proof, const ImageDesc& desc,
                                  std::unique_lock<std::mutex>* batch) {
    std::unique_lock<std::mutex> local;
    auto& guard = batch ? *batch : local;
    if (!guard.owns_lock()) guard = std::unique_lock<std::mutex>{mutex};
    ASSERT(guard.mutex() == &mutex);
    const u64 epoch = image_epochs.Get(desc.info.guest_address, desc.info.guest_size,
                                       registry_generation.load(std::memory_order_relaxed));
    if (!ImageIdentity::KeyMatches(proof, desc, false) ||
        !ImageIdentity::CanReuseExact(proof, desc, slot_images, epoch)) return {};
    auto& image = slot_images[proof.image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);
    return proof.image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt, TargetProof* proof) {
    if (proof) *proof = {};
    const auto& info = desc.info;
    const auto view_type = desc.view_info.type;
    ASSERT(info.guest_address != 0);

    std::scoped_lock lock{mutex};

    const u64 key_hash = ImageIdentity::Hash(desc, exact_fmt);
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // Reject hash collisions before visiting the backing image and its mip layout.
    const bool key_matches = ImageIdentity::KeyMatches(cached, desc, exact_fmt) &&
        !BbToggle::Disabled(BbToggle::FindImageCache);
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    const auto still_exact = [&] { return ImageIdentity::StillExact(cached, desc, slot_images); };
    const u64 generation = registry_generation.load(std::memory_order_relaxed);
    const bool elden = BbSettings::Get().elden_ring;
    const u64 local_epoch = elden && key_matches
        ? image_epochs.Get(info.guest_address, info.guest_size, generation) : generation;
    // The exact scan already selects one image without resolving its aliases.
    // Reuse that choice while the regional registry and exact-match inputs agree.
    // Texture and target callers still refresh contents, views and metadata.
    const bool elden_exact = elden && key_matches &&
        ImageIdentity::CanReuseExact(cached, desc, slot_images, local_epoch);
    const auto compatible_tiles = [&](ImageId id) {
        if (!elden || desc.type != BindingType::Texture) return true;
        const auto& prev = slot_images[id].info;
        if (!info.props.is_block && !prev.props.is_block) return true;
        return EldenTiles::SameLayout(slot_images[id].info, info);
    };
    if (key_matches && (elden ? elden_exact :
            (cached.generation == generation || still_exact())) &&
        compatible_tiles(cached.image_id) &&
        (!info.props.is_volume || SameVolumeTiling(slot_images[cached.image_id].info, info))) {
        BbStats::find_image_hits.fetch_add(1, std::memory_order_relaxed);
        if (elden) {
            ImageIdentity::RecordExtendedHit(desc);
        }
        if (elden && desc.type == BindingType::RenderTarget && BbStats::Enabled()) {
            BbStats::find_image_target_hits.fetch_add(1, std::memory_order_relaxed);
        }
        if (elden && cached.aliased_exact && BbStats::Enabled()) {
            BbStats::find_image_alias_hits.fetch_add(1, std::memory_order_relaxed);
            if (desc.type == BindingType::RenderTarget) {
                BbStats::find_image_target_alias_hits.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (proof && elden_exact && !info.props.is_volume) *proof = cached;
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

    BbStats::find_image_misses.fetch_add(1, std::memory_order_relaxed);
    if (elden && desc.type == BindingType::RenderTarget && BbStats::Enabled()) {
        BbStats::find_image_target_misses.fetch_add(1, std::memory_order_relaxed);
    }
    ImageIds image_ids;
    ImageId image_id{};

    if (elden) {
        const auto result = ImageLookup::CollectWithDiagnostics<Traits::PageBits>(
            info, view_type, exact_fmt, page_table, slot_images, image_ids,
            image_lookup_sample_sequence);
        image_id = result.exact;
        if (image_id && !compatible_tiles(image_id)) {
            image_id = {};
            for (auto id : image_ids)
                if (compatible_tiles(id) && ImageLookup::IsPerfectMatch(
                        slot_images[id].info, info, view_type, exact_fmt)) image_id = id;
        }
    } else {
        ForEachImageInRegion(info.guest_address, info.guest_size,
                             [&](ImageId id, Image&) { image_ids.push_back(id); });
        for (const auto& id : image_ids) {
            if (ImageLookup::IsPerfectMatch(slot_images[id].info, info, view_type, exact_fmt)) {
                image_id = id;
            }
        }
    }

    const bool exact_candidate = bool(image_id);
    const bool aliased_exact = exact_candidate && image_ids.size() > 1;
    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                // An unrelated overlapping pool allocation can return the already
                // selected parent without a subresource. Keep the original mip/layer.
                if (overlap_image_id != image_id || overlap_view_mip >= 0) {
                    view_mip = overlap_view_mip;
                    view_slice = overlap_view_slice;
                }
                image_id = overlap_image_id;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (!IsViewTypeCompatible(view_type, image_resolved.info.type) ||
            (exact_fmt && info.pixel_format != image_resolved.info.pixel_format)) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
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

    cached = ImageIdentity::Remember(desc, exact_fmt, image_id,
        elden ? image_epochs.Get(info.guest_address, info.guest_size,
                                      registry_generation.load(std::memory_order_relaxed))
                            : registry_generation.load(std::memory_order_relaxed),
        view_mip, view_slice, exact_candidate && !created, aliased_exact);
    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid,
                                         bool* registered_at_address) {
    ImageIds image_ids;
    bool registered = false;
    ForEachImageInRegion(address, size, [&](ImageId image_id, Image& image) {
        if (image.info.guest_address != address) {
            return;
        }
        registered = true;
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (registered_at_address) {
        *registered_at_address = registered;
    }
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        auto& image = slot_images[image_ids.back()];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                image.tick_accessed_last = scheduler.CurrentTick();
                TouchImage(image);
                return image_ids[i];
            }
        }
        // A transfer can name a prefix of a GPU-written texture. A smaller pool alias
        // cannot satisfy it. Leave ambiguous ranges with multiple covering images alone.
        ImageId covering{};
        if (ensure_valid) {
            for (const auto id : image_ids) {
                if (slot_images[id].info.guest_size < size) {
                    continue;
                }
                if (covering) {
                    covering = {};
                    break;
                }
                covering = id;
            }
            if (covering) {
                auto& image = slot_images[covering];
                image.tick_accessed_last = scheduler.CurrentTick();
                TouchImage(image);
                return covering;
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}, "
                    "requires GPU data={}", address, size, ensure_valid);
        static unsigned reported = 0;
        if (reported < 4) {
            ++reported;
            for (const auto id : image_ids) {
                const auto& info = slot_images[id].info;
                LOG_WARNING(Render_Vulkan, "Copy candidate: size={:#x}, extent={}x{}x{}, "
                            "type={}, format={}, pitch={}, mips={}, layers={}",
                            info.guest_size, info.size.width, info.size.height, info.size.depth,
                            static_cast<u64>(info.type), vk::to_string(info.pixel_format),
                            info.pitch, info.resources.levels,
                            info.resources.layers);
            }
        }
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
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

void TextureCache::RebindMeta(VAddr& old_address, VAddr new_address, MetaDataInfo info) {
    std::scoped_lock lock{metadata_mutex};
    if (old_address != new_address) {
        RemoveMetaLocked(old_address, info.owner_uid);
        old_address = new_address;
    }
    if (!new_address) {
        return;
    }
    auto it = surface_metas.find(new_address);
    if (it == surface_metas.end()) {
        surface_metas.emplace(new_address, info);
    } else if (it->second.owner_uid != info.owner_uid || it->second.type != info.type) {
        it.value() = info;
    } else {
        it.value().num_samples = info.num_samples;
    }
}

void TextureCache::RemoveMetaLocked(VAddr address, u64 owner_uid) {
    const auto it = surface_metas.find(address);
    if (it != surface_metas.end() && it->second.owner_uid == owner_uid) {
        surface_metas.erase(it);
    }
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    } else if (TinyReadback(image)) {
        std::unique_lock lk{download_images_mutex};
        tiny_download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    RebindMeta(image.info.meta_info.cmask_addr, desc.info.meta_info.cmask_addr,
               {MetaType::CMask, image.image_uid, desc.info.num_samples});
    RebindMeta(image.info.meta_info.fmask_addr, desc.info.meta_info.fmask_addr,
               {MetaType::FMask, image.image_uid, desc.info.num_samples});

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    RebindMeta(image.info.meta_info.htile_addr, desc.info.meta_info.htile_addr,
               {MetaType::HTile, image.image_uid, desc.info.num_samples,
                static_cast<u32>(image.info.meta_info.htile_clear_mask)});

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

    if (CanCheckMaybeCpuDirty(image.flags)) {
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
    // Elden: reuse the partial upload path only for simple linear or micro-tiled
    // color images. Macro tiling, volume, MSAA, compressed and depth stay unchanged.
    const bool elden_window = BbSettings::Get().elden_ring && !image.info.props.is_depth &&
        !image.info.props.has_stencil && !image.info.props.is_block &&
        image.info.num_samples == 1 &&
        (!image.info.props.is_tiled || !AmdGpu::IsMacroTiled(image.info.array_mode));
    if ((BbSettings::Get().spider_man || elden_window) && !is_gpu_dirty &&
        !image.info.props.is_volume && image_copies.size() < num_mips) {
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
        const bool elden_dense = !elden_window || EldenPerf::DenseMipWindow(
            std::span<const ImageInfo::MipInfo>{image.info.mips_layout}, first, last,
            image.info.guest_size, image.info.props.is_tiled ? 64ull * bytes_per_texel : 1ull).has_value();
        if (dense && expected == end && complete_tiles && smaller && elden_dense &&
            !buffer_cache.IsRegionGpuModified(image.info.guest_address + begin, end - begin)) {
            window = image.info;
            window->guest_address += begin;
            window->guest_size = end - begin;
            window->resources.levels = last - first + 1;
            window->micro_tiled_mips = image.info.micro_tiled_mips >> first;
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
    // Snapshot and linearize CPU-owned microtiles directly into transfer memory.
    // All other layouts and data with pending GPU writes keep the device path.
    if (BbSettings::Get().elden_ring && upload.tile_mode == AmdGpu::TileMode::Thin1DThin &&
        !is_gpu_modified && upload.props.is_tiled && !upload.props.is_depth &&
        !upload.props.is_volume && !upload.props.has_stencil && upload.num_samples == 1 &&
        upload.guest_size && upload.guest_size <= 2_MB &&
        !buffer_cache.IsRegionGpuModified(upload.guest_address, upload.guest_size) &&
        !buffer_cache.IsRangeGpuWritten(upload.guest_address, upload.guest_size) &&
        Core::Memory::Instance()->IsHostMapped(upload.guest_address, upload.guest_size)) {
        const u32 div = upload.props.is_block ? 4 : 1;
        const u32 bytes = upload.num_bits / 8;
        u64 end = 0;
        bool valid = true;
        for (u32 i=0; i<upload.resources.levels; ++i) {
            const auto& m = upload.mips_layout[i];
            valid &= m.offset == end && !(m.pitch%div) && !(m.height%div) &&
                EldenTiles::Packed(m.pitch/div, m.height/div, upload.resources.layers, bytes, m.size);
            end += m.size;
        }
        if (valid && end == upload.guest_size) {
            const auto stage = runtime.GetStagingPool().Request(end, MemoryType::HostUncached, 16);
            for (u32 i=0; i<upload.resources.levels; ++i) {
                const auto& m = upload.mips_layout[i];
                const auto* src = reinterpret_cast<const unsigned char*>(upload.guest_address + m.offset);
                auto* dst = reinterpret_cast<unsigned char*>(stage.mapped + m.offset);
                const u32 w = m.pitch/div, h = (m.height/div)*upload.resources.layers;
                if (bytes == 16) EldenTiles::Linearize<16>(src,dst,w,h);
                else if (bytes == 8) EldenTiles::Linearize<8>(src,dst,w,h);
                else EldenTiles::Linearize<4>(src,dst,w,h);
            }
            stage.Flush();
            for (auto& copy : image_copies) copy.bufferOffset += stage.offset;
            runtime.UploadImage(&image, stage.buffer, image_copies);
            static unsigned direct_count;
            if ((++direct_count & 255u) == 1)
                std::printf("ER208 direct texture uploads=%u bytes=%u BC=%u\n",
                            direct_count, upload.guest_size, unsigned(upload.props.is_block));
            return;
        }
    }
    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(upload.guest_address, upload.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, upload);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias) {
    // Compare and plain uses of one S# need separate samplers; so do extra LOD biases.
    const u64 hash = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                 u64(std::bit_cast<u32>(extra_lod_bias)));

    std::scoped_lock lock{samplers_mutex};
    const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                        is_depth, extra_lod_bias);
    if (new_sampler) {
        samplers.at(hash).lru_id = sampler_lru_cache.Insert(hash, gc_tick);
    } else {
        sampler_lru_cache.Touch(it->second.lru_id, gc_tick);
    }

    return it->second.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    BbStats::images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    const u64 epoch = ++registry_generation;
    if (BbSettings::Get().elden_ring)
        image_epochs.Change(image.info.guest_address, image.info.guest_size, epoch);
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
    const u64 epoch = ++registry_generation;
    if (BbSettings::Get().elden_ring)
        image_epochs.Change(image.info.guest_address, image.info.guest_size, epoch);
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
        const u64 reclaimed = runtime.GetStagingPool().TrimForTexturePressure();
        if (reclaimed != 0) {
            BbStats::pressure_staging_bytes_freed.fetch_add(reclaimed, std::memory_order_relaxed);
            total_used_memory = instance.CanReportMemoryUsage() ? instance.GetDeviceMemoryUsage()
                                                                 : total_used_memory;
        }
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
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

    {
        std::scoped_lock lock{metadata_mutex};
        const auto& meta_info = image.info.meta_info;
        RemoveMetaLocked(meta_info.cmask_addr, image.image_uid);
        RemoveMetaLocked(meta_info.fmask_addr, image.image_uid);
        RemoveMetaLocked(meta_info.htile_addr, image.image_uid);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
        tiny_download_images.erase(image_id);
        std::erase(exposure_downloads, image_id);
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
