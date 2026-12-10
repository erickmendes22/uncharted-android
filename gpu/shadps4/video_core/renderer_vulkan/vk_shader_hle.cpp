// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include "core/memory.h"
#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/host_shaders/buffer_multi_copy_comp.h"
#include "bbport_toggles.h"
#include "bbport_settings.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/elden_copy.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Vulkan {

static constexpr u64 COPY_SHADER_HASH = 0xfefebf9f;

// bbport: the copy shader runs ~57 times per frame with ~1024 small ranges each. As one
// vkCmdCopyBuffer with that many regions it cost ~37 ns of GPU time per range (~2.1 ms per
// frame) plus the recording; buffer_multi_copy.comp copies all ranges in one dispatch.
static bool MultiCopy(Rasterizer& rasterizer, const VideoCore::Buffer* src,
                      const VideoCore::Buffer* dst, std::span<const vk::BufferCopy> copies) {
    if (copies.size() < 8 || BbToggle::Disabled(BbToggle::MultiCopyShader)) {
        return false;
    }
    u64 src_min = ~0ull, src_max = 0, dst_min = ~0ull, dst_max = 0;
    for (const auto& copy : copies) {
        if ((copy.srcOffset | copy.dstOffset | copy.size) & 3) {
            return false; // dword copies only
        }
        src_min = std::min(src_min, copy.srcOffset);
        src_max = std::max(src_max, copy.srcOffset + copy.size);
        dst_min = std::min(dst_min, copy.dstOffset);
        dst_max = std::max(dst_max, copy.dstOffset + copy.size);
    }
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    const auto& instance = runtime.GetInstance();
    const u64 align = instance.StorageMinAlignment();
    src_min = Common::AlignDown(src_min, align);
    dst_min = Common::AlignDown(dst_min, align);

    struct Pipeline {
        vk::UniqueDescriptorSetLayout set_layout;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
    };
    static Pipeline pipe = [&] {
        const auto device = instance.GetDevice();
        Pipeline p;
        std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
        for (u32 i = 0; i < 3; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eStorageBuffer,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        p.set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = sizeof(u32)};
        p.layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*p.set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(BUFFER_MULTI_COPY_COMP, device);
        p.pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *p.layout,
                }));
        device.destroyShaderModule(module);
        return p;
    }();

    // The region table goes into the stream buffer (host writes, visible at submission).
    thread_local std::vector<u32> regions;
    regions.resize(copies.size() * 4);
    for (size_t i = 0; i < copies.size(); ++i) {
        regions[i * 4 + 0] = static_cast<u32>((copies[i].srcOffset - src_min) / 4);
        regions[i * 4 + 1] = static_cast<u32>((copies[i].dstOffset - dst_min) / 4);
        regions[i * 4 + 2] = static_cast<u32>(copies[i].size / 4);
        regions[i * 4 + 3] = 0;
    }
    auto& stream = rasterizer.GetBufferCache().GetStreamBuffer();
    const u64 table_size = regions.size() * sizeof(u32);
    const u64 table_offset = stream.Copy(regions.data(), table_size, align);

    if (auto* profiler = GpuProfiler::Get()) {
        profiler->Mark(0xC0B1ull, [] { return std::string{"copy shader HLE: barrier + dispatch"}; });
    }
    scheduler.EndRendering();
    const u64 src_size = src_max - src_min, dst_size = dst_max - dst_min;
    if (runtime.IsBufferAccessed(src, src_min, src_size) ||
        runtime.IsBufferAccessed(dst, dst_min, dst_size, true)) {
        runtime.FlushBarriers();
    }
    const u32 count = static_cast<u32>(copies.size());
    scheduler.Record([src = src->Handle(), dst = dst->Handle(), table = stream.Handle(), src_min,
                      src_size, dst_min, dst_size, table_offset, table_size,
                      count](vk::CommandBuffer cmdbuf) {
        const std::array<vk::DescriptorBufferInfo, 3> infos{{
            {src, src_min, src_size},
            {dst, dst_min, dst_size},
            {table, table_offset, table_size},
        }};
        std::array<vk::WriteDescriptorSet, 3> writes{};
        for (u32 i = 0; i < 3; ++i) {
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &infos[i]};
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipe.pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipe.layout, 0, writes);
        cmdbuf.pushConstants(*pipe.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(count),
                             &count);
        cmdbuf.dispatch(count, 1, 1);
    });
    runtime.AccessBuffer(src, src_min, src_size, vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderRead);
    runtime.AccessBuffer(dst, dst_min, dst_size, vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderWrite);
    return true;
}

static bool ExecuteCopyShaderHLE(const Shader::Info& info, const AmdGpu::ComputeProgram& cs_program,
                                 Rasterizer& rasterizer) {
    auto& runtime = rasterizer.GetRuntime();
    auto& buffer_cache = rasterizer.GetBufferCache();

    // Copy shader defines three formatted buffers as inputs: control, source, and destination.
    const auto ctl_buf_sharp = info.buffers[0].GetSharp(info);
    const auto src_buf_sharp = info.buffers[1].GetSharp(info);
    const auto dst_buf_sharp = info.buffers[2].GetSharp(info);
    const auto buf_stride = src_buf_sharp.GetStride();
    ASSERT(buf_stride == dst_buf_sharp.GetStride());

    struct CopyShaderControl {
        u32 dst_idx;
        u32 src_idx;
        u32 end;
    };
    static_assert(sizeof(CopyShaderControl) == 12);
    ASSERT(ctl_buf_sharp.GetStride() == sizeof(CopyShaderControl));
    const auto ctl_buf = reinterpret_cast<const CopyShaderControl*>(ctl_buf_sharp.base_address);

    static std::vector<vk::BufferCopy> copies;
    copies.clear();
    copies.reserve(cs_program.dim_x);

    for (u32 i = 0; i < cs_program.dim_x; i++) {
        const auto& [dst_idx, src_idx, end] = ctl_buf[i];
        const u32 local_dst_offset = dst_idx * buf_stride;
        const u32 local_src_offset = src_idx * buf_stride;
        const u32 local_size = (end + 1) * buf_stride;
        copies.emplace_back(local_src_offset, local_dst_offset, local_size);
    }

    // bbport: 64 KiB instead of 64 MiB. The copies are a few KiB spread over up to 57 MiB, and
    // each batch synchronizes (uploads, marks GPU-modified) its whole range: GPU time of the copy
    // shader 1.5 -> 0.6 ms/frame, GPU busy 85% -> 77%, frame rate no lower.
    // BB_COPY_MERGE_KB overrides it.
    static const vk::DeviceSize MaxDistanceForMerge = [] {
        const char* env = std::getenv("BB_COPY_MERGE_KB");
        return env ? vk::DeviceSize(std::strtoull(env, nullptr, 10)) * 1024 : vk::DeviceSize(64_KB);
    }();
    u32 batch_start = 0;
    u32 batch_end = 0;

    while (batch_end < copies.size()) {
        // Place first copy into the current batch
        const auto& copy = copies[batch_start];
        auto src_offset_min = copy.srcOffset;
        auto src_offset_max = copy.srcOffset + copy.size;
        auto dst_offset_min = copy.dstOffset;
        auto dst_offset_max = copy.dstOffset + copy.size;

        for (++batch_end; batch_end < copies.size(); batch_end++) {
            // Compute new src and dst bounds if we were to batch this copy
            const auto& [src_offset, dst_offset, size] = copies[batch_end];
            auto new_src_offset_min = std::min(src_offset_min, src_offset);
            auto new_src_offset_max = std::max(src_offset_max, src_offset + size);
            if (new_src_offset_max - new_src_offset_min > MaxDistanceForMerge) {
                break;
            }

            auto new_dst_offset_min = std::min(dst_offset_min, dst_offset);
            auto new_dst_offset_max = std::max(dst_offset_max, dst_offset + size);
            if (new_dst_offset_max - new_dst_offset_min > MaxDistanceForMerge) {
                break;
            }

            // We can batch this copy
            src_offset_min = new_src_offset_min;
            src_offset_max = new_src_offset_max;
            dst_offset_min = new_dst_offset_min;
            dst_offset_max = new_dst_offset_max;
        }

        // Obtain buffers for the total source and destination ranges.
        const auto [src_buf, src_buf_offset] = buffer_cache.ObtainBuffer(
            src_buf_sharp.base_address + src_offset_min, src_offset_max - src_offset_min, false);
        const auto [dst_buf, dst_buf_offset] = buffer_cache.ObtainBuffer(
            dst_buf_sharp.base_address + dst_offset_min, dst_offset_max - dst_offset_min, true);

        // Apply found buffer base.
        const auto vk_copies = std::span{copies}.subspan(batch_start, batch_end - batch_start);
        for (auto& copy : vk_copies) {
            copy.srcOffset = copy.srcOffset - src_offset_min + src_buf_offset;
            copy.dstOffset = copy.dstOffset - dst_offset_min + dst_buf_offset;
        }

        // Execute buffer copies.
        LOG_TRACE(Render_Vulkan, "HLE buffer copy: src_size = {}, dst_size = {}",
                  src_offset_max - src_offset_min, dst_offset_max - dst_offset_min);
        if (!MultiCopy(rasterizer, src_buf, dst_buf, vk_copies)) {
            runtime.CopyBuffer(src_buf, dst_buf, vk_copies);
        }
        batch_start = batch_end;
    }

    return true;
}

// bbport: Uncharted's engine fills small constant blocks (effect material parameters, e.g. of
// the blood) with a compute shader that copies one dword per workgroup: dst[i] = src[i] while
// i < count (user data SGPR6). Run on the GPU, the copy never reaches guest memory, and the SRT
// walker reads those blocks there for the shaders that use them: zeros (blood drawn as solid
// discs). While neither side holds GPU-written data the copy is done in guest memory instead.
static constexpr u64 SCALAR_COPY_SHADER_HASH = 0x2d215c3b;    // one dword per workgroup
static constexpr u64 SCALAR_COPY64_SHADER_HASH = 0x6a6422a9;  // 64 dwords per workgroup (U2)

static bool ExecuteScalarCopyHLE(const Shader::Info& info, const AmdGpu::ComputeProgram& cs_program,
                                 Rasterizer& rasterizer, u64 group_size) {
    if (info.buffers.size() != 2 || BbToggle::Disabled(BbToggle::MultiCopyShader)) {
        return false;
    }
    const auto ud = info.UserData();
    if (ud.size() <= 6) {
        return false;
    }
    const auto src = info.buffers[0].GetSharp(info);
    const auto dst = info.buffers[1].GetSharp(info);
    if (src.GetStride() != 4 || dst.GetStride() != 4 || !src.base_address || !dst.base_address) {
        return false;
    }
    const u64 count =
        std::min<u64>({u64(cs_program.dim_x) * group_size, ud[6], src.num_records, dst.num_records});
    if (count == 0) {
        return true;
    }
    const u64 size = count * 4;
    // BB_COPY_SHADER_LOG=1: the large copies (depth surfaces among them).
    static const bool copy_log = std::getenv("BB_COPY_SHADER_LOG") != nullptr;
    if (copy_log && size >= 65536) {
        std::printf("Copy shader %llx: 0x%llx -> 0x%llx (%llu bytes, groups %u, ud6 %u, records %u/%u)\n",
                    static_cast<unsigned long long>(info.pgm_hash),
                    static_cast<unsigned long long>(src.base_address),
                    static_cast<unsigned long long>(dst.base_address),
                    static_cast<unsigned long long>(size), cs_program.dim_x, ud[6],
                    src.num_records, dst.num_records);
    }
    auto& buffer_cache = rasterizer.GetBufferCache();
    // Uncharted copies depth surfaces this way (the scene depth into the copies its depth of
    // field and effects read). The image of the source lives on the GPU only: its contents go
    // into the source memory first, so the copy (and the image refreshed from the destination)
    // get them. Without it the depth of field saw stale depth and blurred the whole picture.
    static const bool depth_sync = [] {
        const char* env = std::getenv("BB_DEPTH_COPY_SYNC"); // 0: off (A/B tests)
        return !(env && env[0] == '0');
    }();
    if (depth_sync && size >= 1_MB && !BbToggle::Disabled(BbToggle::MultiCopyShader)) {
        buffer_cache.SyncImageToBuffer(src.base_address, static_cast<u32>(size));
    }
    auto* memory = Core::Memory::Instance();
    const bool src_gpu = buffer_cache.IsRegionGpuModified(src.base_address, size);
    const bool dst_gpu = buffer_cache.IsRegionGpuModified(dst.base_address, size);
    if (src_gpu || dst_gpu) {
        // Copied on the GPU, which keeps the GPU's view right. The SRT walker reads the
        // destination in guest memory, though: character constant blocks among them (in U3
        // Sully's cloth shirt exploded into screen-size triangles for single frames). The page
        // tracker flags whole pages, so most of these sources were never written by the GPU:
        // their guest memory is current and small copies are made there as well.
        // BB_SCALAR_COPY_BOTH=0: GPU copy only (A/B). BB_SCALAR_COPY_SYNC=1: sources the GPU did
        // write are read back first (waits for the GPU).
        static const bool both = [] {
            const char* env = std::getenv("BB_SCALAR_COPY_BOTH");
            return !(env && env[0] == '0');
        }();
        static const bool sync = [] {
            const char* env = std::getenv("BB_SCALAR_COPY_SYNC");
            return env && env[0] == '1';
        }();
        const bool src_written = src_gpu && buffer_cache.IsRangeGpuWritten(src.base_address, size);
        static const bool small_sync = [] {
            const char* env = std::getenv("BB_SCALAR_COPY_SMALL_SYNC");
            return env && env[0] == '1';
        }();
        if (small_sync && size < 1_MB) {
            // Both sides into guest memory first, then the copy is made there (below): the
            // destination stops being GPU data, so the next copy from it needs no read back.
            if (src_gpu) {
                buffer_cache.ReadMemory(src.base_address, size, false, true);
            }
            if (dst_gpu) {
                buffer_cache.ReadMemory(dst.base_address, size, false, true);
            }
        } else if (both && size < 1_MB) {
            if (src_written && sync) {
                buffer_cache.ReadMemory(src.base_address, size, false, true);
            }
            if ((!src_written || sync) && memory->IsValidGpuMapping(src.base_address, size) &&
                memory->IsValidGpuMapping(dst.base_address, size)) {
                memory->TryWriteBacking(reinterpret_cast<void*>(dst.base_address),
                                        reinterpret_cast<const void*>(src.base_address), size);
            }
        }
        static std::atomic<u32> total{0}, written{0};
        const u32 count = total.fetch_add(1, std::memory_order_relaxed) + 1;
        const u32 written_count = written.fetch_add(src_written, std::memory_order_relaxed) + src_written;
        if (count <= 4 || (count & 4095) == 0) {
            std::printf("Scalar copy: 0x%llx -> 0x%llx (%llu bytes) next to GPU data: copied on the "
                        "GPU%s (%u so far, %u with GPU-written sources)\n",
                        static_cast<unsigned long long>(src.base_address),
                        static_cast<unsigned long long>(dst.base_address),
                        static_cast<unsigned long long>(size),
                        both && size < 1_MB ? " and in guest memory" : "", count, written_count);
        }
        if (!small_sync || size >= 1_MB) {
            // g2-arm64 diagnosis (BB_COPY_SHADER_LOG=1): the large ones, with addresses - the
            // destination's guest memory never gets these bytes.
            if (copy_log && size >= 65536) {
                std::printf("Scalar copy on the GPU only: 0x%llx -> 0x%llx (%llu bytes%s)\n",
                            static_cast<unsigned long long>(src.base_address),
                            static_cast<unsigned long long>(dst.base_address),
                            static_cast<unsigned long long>(size),
                            src_written ? ", GPU-written source" : "");
            }
            // The dispatch only flags an image starting at the destination; textures the
            // engine moves this way can sit anywhere in it (#38: blue/white until re-uploaded).
            rasterizer.GetTextureCache().InvalidateMemoryFromGPU(dst.base_address, size, true);
            return false;
        }
    }
    if (!memory->IsValidGpuMapping(src.base_address, size) ||
        !memory->IsValidGpuMapping(dst.base_address, size) ||
        !memory->TryWriteBacking(reinterpret_cast<void*>(dst.base_address),
                                 reinterpret_cast<const void*>(src.base_address), size)) {
        return false;
    }
    // The GPU's copy of the destination is refreshed from guest memory when next used; so are
    // the textures in it (the backing write raises no fault that would tell the texture cache).
    buffer_cache.InvalidateMemory(dst.base_address, size, true);
    // Only the images overlapping the exact range: the uploads read guest memory here.
    rasterizer.GetTextureCache().InvalidateMemoryFromGPU(dst.base_address, size, true);
    return true;
}

bool IsGuestMemoryShaderHLE(unsigned long long pgm_hash) {
    return pgm_hash == SCALAR_COPY_SHADER_HASH || pgm_hash == SCALAR_COPY64_SHADER_HASH;
}

// bbport: the scalar copy decides between a copy in guest memory and one on the GPU from the
// buffer cache's state, so the GPU thread drained the draw pipe before each one (U1: ~190 a
// second, its waits ~40% of the GPU thread's time). Nearly all of them copy GPU-written data
// (a copy on the GPU, guest memory untouched): when the source's pages are already GPU-modified
// the copy goes down the pipe and the recording thread runs the same HLE in order, with the
// exact state. Only a source that turns out not to be GPU-written then gets its guest memory
// copy later than the GPU thread's next SRT walks. The check reads the page bits unlocked (a
// hint; a stale bit only picks the drain or the pipe). BB_SCALAR_COPY_PIPELINE=0: always drain.
bool PipelineGuestMemoryShaderHLE(const Shader::Info& info,
                                  const AmdGpu::ComputeProgram& cs_program, Rasterizer& rasterizer) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SCALAR_COPY_PIPELINE");
        return !(env && env[0] == '0');
    }();
    if (!enabled || info.buffers.size() != 2) {
        return false;
    }
    const u64 group_size = info.pgm_hash == SCALAR_COPY64_SHADER_HASH ? 64 : 1;
    const auto ud = info.UserData();
    if (ud.size() <= 6) {
        return false;
    }
    const auto src = info.buffers[0].GetSharp(info);
    const auto dst = info.buffers[1].GetSharp(info);
    if (src.GetStride() != 4 || dst.GetStride() != 4 || !src.base_address || !dst.base_address) {
        return false;
    }
    const u64 count =
        std::min<u64>({u64(cs_program.dim_x) * group_size, ud[6], src.num_records, dst.num_records});
    const bool pipe =
        count != 0 && rasterizer.GetBufferCache().IsRegionGpuModified(src.base_address, count * 4);
    static std::atomic<u32> total{0}, piped{0};
    const u32 n = total.fetch_add(1, std::memory_order_relaxed) + 1;
    const u32 p = piped.fetch_add(pipe, std::memory_order_relaxed) + pipe;
    if ((n & 8191) == 0) {
        std::printf("Scalar copy: %u of %u down the draw pipe\n", p, n);
    }
    return pipe;
}


static void RecordEldenScatterCopy(Rasterizer& rasterizer,
                                  std::span<const EldenCopy::CopyRange> ranges, u32 groups) {
    auto& cache = rasterizer.GetBufferCache();
    auto& runtime = rasterizer.GetRuntime();
    auto& textures = rasterizer.GetTextureCache();
    // This runs on the ordered recording thread, not on the producer.
    // Preserve all original ranges when their source can alias an image/meta
    // or GPU-written bytes. Only reorder disjoint, CPU-backed stream copies.
    std::vector<EldenCopy::CopyRange> merged;
    const auto original_count = ranges.size();
    BbStats::scatter_ranges.fetch_add(original_count, std::memory_order_relaxed);
    if (ranges.size() >= 8) {
        BbStats::scatter_candidates.fetch_add(1, std::memory_order_relaxed);
        u64 src_begin = ~0ull, src_end = 0, dst_begin = ~0ull, dst_end = 0;
        for (const auto& range : ranges) {
            src_begin = std::min(src_begin, range.src);
            src_end = std::max(src_end, range.src + range.size);
            dst_begin = std::min(dst_begin, range.dst);
            dst_end = std::max(dst_end, range.dst + range.size);
        }
        if (src_end - src_begin <= 1024 * 1024 &&
            EldenPerf::SeparatePages(src_begin, src_end, dst_begin, dst_end) &&
            !cache.IsRegionGpuModified(src_begin, src_end - src_begin) &&
            !textures.HasImageOrMetadataInRange(src_begin, src_end - src_begin)) {
            BbStats::scatter_eligible.fetch_add(1, std::memory_order_relaxed);
            merged.assign(ranges.begin(), ranges.end());
            std::ranges::sort(merged, {}, &EldenCopy::CopyRange::dst);
            merged.resize(EldenPerf::CoalesceSorted(std::span{merged},
                VideoCore::BufferCache::STREAM_THRESHOLD));
            if (merged.size() < ranges.size()) ranges = merged;
        }
    }
    if (ranges.size() < original_count) {
        BbStats::scatter_saved.fetch_add(original_count - ranges.size(), std::memory_order_relaxed);
        static unsigned reports = 0;
        if (reports++ < 8)
            std::printf("Elden scatter coalesced: %zu -> %zu ranges\n",
                        original_count, ranges.size());
    }
    u64 written = 0;
    for (const auto& range : ranges) {
        const u32 size = static_cast<u32>(range.size);
        const auto [source, so] = cache.ObtainBuffer(range.src, size, false, true);
        const auto [target, doff] = cache.ObtainBuffer(range.dst, size, true);
        const vk::BufferCopy copy{so, doff, size};
        runtime.CopyBuffer(source, target, std::span{&copy, 1});
        textures.InvalidateMemoryFromGPU(range.dst, size, true);
        written += range.size;
    }
    if (FrameCapture::Active()) {
        FrameCapture::Dispatch(EldenCopy::ShaderHash, groups, 1, 1);
        FrameCapture::Note(fmt::format(" exact scatter copy: {} ranges, {} bytes", ranges.size(),
                                       written).c_str());
    }
}

struct EldenScatterPacket {
    u32 groups;
    u32 count;
    std::array<EldenCopy::CopyRange, 64> ranges;
};

static void RunEldenScatterCopy(Rasterizer& rasterizer, const u8* data) {
    EldenScatterPacket packet;
    constexpr auto header = offsetof(EldenScatterPacket, ranges);
    std::memcpy(&packet, data, header);
    std::memcpy(packet.ranges.data(), data + header, packet.count * sizeof(packet.ranges[0]));
    FrameCapture::Poll();
    rasterizer.GetRuntime().GetScheduler().PopPendingOperations();
    RecordEldenScatterCopy(rasterizer, std::span{packet.ranges}.first(packet.count), packet.groups);
}

/* Elden Ring's scatter copy has the same XYZ control records as COPY_SHADER_HASH.
 * Unlike a bounding descriptor, the actual writes can be separated by gigabytes.
 * Validate every region before issuing any writes. Do not mark intervening pages
 * GPU-owned or allocate them as part of a single writable arena. */
static bool ExecuteEldenScatterCopy(const Shader::Info& info,
                                    const AmdGpu::ComputeProgram& cs,
                                    Rasterizer& rasterizer, bool queue = false) {
    if (!BbSettings::Get().elden_ring) return false;
    const auto code = AmdGpu::GetParams(cs).code;
    const auto reject = [&](const char* why) {
        static unsigned count = 0;
        if (!queue && count++ < 16)
            std::printf("Elden scatter fallback: %s, groups=%u user=%u tgid=%u code=%zu\n",
                        why, cs.dim_x, u32(cs.settings.num_user_regs),
                        u32(cs.settings.tgid_enable), code.size());
        return false;
    };
    if (code.size() < EldenCopy::ShaderCode.size() ||
        !std::equal(EldenCopy::ShaderCode.begin(), EldenCopy::ShaderCode.end(), code.begin()))
        return reject("instruction signature");
    if (cs.start_x || cs.start_y || cs.start_z || cs.dim_y != 1 || cs.dim_z != 1 ||
        cs.num_thread_y.full != 1 || cs.num_thread_z.full != 1 ||
        !cs.num_thread_x.full || cs.num_thread_x.full > 1024 || !cs.dim_x ||
        cs.dim_x > EldenCopy::MaxGroups)
        return reject("dispatch shape");
    AmdGpu::Buffer ctl{}, src{}, dst{};
    u32 control_count=0, source_count=0, destination_count=0;
    for (const auto& res : info.buffers) {
        if (res.IsSpecial()) continue;
        const auto b = res.GetSharp(info);
        if (!res.is_formatted || !b.Valid() || b.swizzle_enable || b.cache_swizzle ||
            !b.base_address || (b.base_address & 3))
            return reject("buffer descriptor");
        if (res.is_written && b.GetStride() == 4) { dst=b; ++destination_count; }
        else if (!res.is_written && b.GetStride() == 12) { ctl=b; ++control_count; }
        else if (!res.is_written && b.GetStride() == 4) { src=b; ++source_count; }
        else return reject("buffer role");
    }
    if (control_count != 1 || source_count != 1 || destination_count != 1 ||
        ctl.GetNumberFmt() != AmdGpu::NumberFormat::Uint ||
        ctl.GetDataFmt() != AmdGpu::DataFormat::Format32_32_32 ||
        src.GetNumberFmt() != AmdGpu::NumberFormat::Uint ||
        dst.GetNumberFmt() != AmdGpu::NumberFormat::Uint ||
        src.GetDataFmt() != AmdGpu::DataFormat::Format32 ||
        dst.GetDataFmt() != AmdGpu::DataFormat::Format32 ||
        !EldenCopy::IsLinearU32Word(std::bit_cast<std::array<u32,4>>(src)[3]) ||
        !EldenCopy::IsLinearU32Word(std::bit_cast<std::array<u32,4>>(dst)[3]) ||
        !EldenCopy::IsLinearU32XYZWord(std::bit_cast<std::array<u32,4>>(ctl)[3]))
        return reject("formatted XYZ/R32 roles");
    u32 first=0, groups=cs.dim_x;
    if (cs.settings.num_user_regs == 12 && (u32(cs.settings.tgid_enable) & 1)) {
        // s12 is workgroup X.
    } else if (cs.settings.num_user_regs >= 13 && groups == 1 && info.UserData().size() > 12) {
        first=info.UserData()[12];
    } else return reject("workgroup parameter register");
    if (!EldenCopy::FitsParameterWindow(first, groups, ctl.num_records, 3))
        return reject("control window");
    auto* memory = Core::Memory::Instance();
    auto& cache = rasterizer.GetBufferCache();
    auto& runtime = rasterizer.GetRuntime();
    const u64 ctl_offset=u64(first)*12, ctl_size=u64(groups)*12;
    const VAddr ctl_addr=ctl.base_address+ctl_offset;
    if (!memory->IsValidGpuMapping(ctl_addr, ctl_size)) return reject("control mapping");
    if (queue && !rasterizer.CanSnapshotScatterControl(ctl_addr, ctl_size)) {
        return false;
    }
    std::vector<u32> table(groups*3);
    if (!queue && cache.IsRegionGpuModified(ctl_addr, ctl_size)) {
        const auto [buf, offset] = cache.ObtainBuffer(ctl_addr, static_cast<u32>(ctl_size), false);
        auto scratch = runtime.GetStagingPool().Request(ctl_size, VideoCore::MemoryType::HostCached, 16);
        const vk::BufferCopy copy{offset, scratch.offset, ctl_size};
        runtime.CopyBuffer(buf, scratch.buffer, std::span{&copy,1});
        runtime.GetScheduler().Finish();
        scratch.Invalidate();
        std::memcpy(table.data(), scratch.mapped, ctl_size);
    } else {
        if (!memory->IsHostMapped(ctl_addr, ctl_size)) return reject("control host mapping");
        std::memcpy(table.data(), reinterpret_cast<const void*>(ctl_addr), ctl_size);
    }
    std::vector<EldenCopy::CopyRange> ranges;
    ranges.reserve(groups);
    u64 written=0;
    for (u32 i=0;i<groups;++i) {
        const auto* xyz=table.data()+i*3;
        // Do not replace an out-of-range access: the guest shader's robust
        // buffer semantics must be kept in that case.
        const u64 count=std::min(u64(xyz[2])+1,u64(cs.num_thread_x.full));
        if (u64(xyz[0])+count > dst.num_records || u64(xyz[1])+count > src.num_records)
            return reject("record out of bounds");
        auto range=EldenCopy::RecordRange(xyz[0],xyz[1],xyz[2],cs.num_thread_x.full,
                                          src.num_records,dst.num_records);
        if (!range.size) continue;
        range.src += src.base_address;
        range.dst += dst.base_address;
        if (!memory->IsValidGpuMapping(range.src,range.size) ||
            !memory->IsValidGpuMapping(range.dst,range.size) ||
            EldenCopy::Overlaps(range.dst,range.size,ctl_addr,ctl_size))
            return reject("copy mapping");
        written+=range.size;
        if (!ranges.empty() && EldenCopy::Contiguous(ranges.back(),range))
            ranges.back().size+=range.size;
        else ranges.push_back(range);
    }
    if (!EldenCopy::ValidateDisjointWrites(ranges)) {
        return reject("scatter range alias");
    }
    if (queue) {
        EldenScatterPacket packet;
        if (ranges.size() > packet.ranges.size()) {
            return false;
        }
        packet.groups = groups;
        packet.count = static_cast<u32>(ranges.size());
        std::ranges::copy(ranges, packet.ranges.begin());
        const u32 bytes = offsetof(EldenScatterPacket, ranges) + packet.count * sizeof(ranges[0]);
        if (rasterizer.RunInOrder(&RunEldenScatterCopy, &packet, bytes)) {
            for (const auto& range : ranges) {
                rasterizer.NotePendingGpuWrite(range.dst, range.size);
            }
        }
        static unsigned queued_reports = 0;
        static bool reported_large_queue = false;
        const bool first_large_queue = ranges.size() > 16 && !reported_large_queue;
        reported_large_queue |= first_large_queue;
        if (queued_reports++ < 8 || first_large_queue) {
            std::printf("Elden scatter queued: groups=%u ranges=%zu actual=%llu\n", groups,
                        ranges.size(), static_cast<unsigned long long>(written));
        }
        return true;
    }

    RecordEldenScatterCopy(rasterizer, ranges, groups);
    static unsigned reports=0;
    if (reports++ < 24)
        std::printf("Elden scatter HLE: groups=%u ranges=%zu actual=%llu advertised=%llu\n",
                    groups,ranges.size(),static_cast<unsigned long long>(written),
                    static_cast<unsigned long long>(u64(dst.num_records)*4));
    return true;
}

bool TryQueueEldenScatterCopy(const Shader::Info& info, const AmdGpu::ComputeProgram& cs,
                              Rasterizer& rasterizer) {
    static const bool enabled = [] {
        const auto* env = std::getenv("BB_ELDEN_SCATTER_QUEUE");
        return !env || env[0] != '0';
    }();
    return enabled && !BbToggle::Disabled(BbToggle::PipelinedTasks) &&
           ExecuteEldenScatterCopy(info, cs, rasterizer, true);
}

// Keep the volume resource initialized even when the effect is disabled.
// RGB is in-scattered light; alpha is transmittance. Neutral is (0,0,0,1).
static bool ExecuteEldenNeutralVolume(const Shader::Info& info,
                                     const AmdGpu::ComputeProgram& cs,
                                     Rasterizer& rasterizer) {
    if (!BbSettings::Get().elden_ring || cs.dim_z != 1) return false;
    auto& cache=rasterizer.GetTextureCache();
    const Shader::ImageResource* output=nullptr;
    for (const auto& res:info.images) {
        if (!res.is_written) continue;
        if (output || res.table_count || res.is_atomic) return false;
        output=&res;
    }
    if (!output) return false;
    const auto sharp=output->GetSharp(info);
    VideoCore::TextureCache::ImageDesc desc{sharp,*output};
    const auto& image=desc.info;
    if (!image.guest_address || !image.props.is_volume ||
        image.pixel_format!=vk::Format::eR16G16B16A16Sfloat ||
        image.size.width!=96 || image.size.height!=56 || image.size.depth!=26 ||
        image.resources.levels!=1 || image.resources.layers!=1 || image.num_samples!=1)
        return false;
    const auto id=cache.FindImage(desc,true);
    auto& resolved=cache.GetImage(id);
    if (resolved.info.guest_address!=image.guest_address ||
        resolved.info.pixel_format!=image.pixel_format ||
        resolved.info.size.width!=96 || resolved.info.size.height!=56 ||
        resolved.info.size.depth!=26) return false;
    cache.UpdateImage(id);
    vk::ClearValue clear{};
    clear.color=vk::ClearColorValue(std::array<float,4>{0.f,0.f,0.f,1.f});
    rasterizer.GetRuntime().ClearImage(&resolved,desc.view_info.range,clear);
    if (FrameCapture::Active()) {
        FrameCapture::Sampled(resolved.info,true);
        FrameCapture::Dispatch(info.pgm_hash,cs.dim_x,cs.dim_y,cs.dim_z);
        FrameCapture::Note(" neutral fog volume RGB=0 alpha=1");
    }
    static bool reported=false;
    if (!reported) {
        reported=true;
        std::printf("Elden Ring: neutralized fog volume producer 41db471c (96x56x26 RGBA16F)\n");
    }
    return true;
}

bool ExecuteShaderHLE(const Shader::Info& info, const AmdGpu::Regs& regs,
                      const AmdGpu::ComputeProgram& cs_program, Rasterizer& rasterizer) {
    switch (info.pgm_hash) {
    case EldenCopy::ShaderHash:
        return ExecuteEldenScatterCopy(info, cs_program, rasterizer);
    case 0x41db471c:
        return ExecuteEldenNeutralVolume(info, cs_program, rasterizer);
    case COPY_SHADER_HASH:
        return ExecuteCopyShaderHLE(info, cs_program, rasterizer);
    case SCALAR_COPY_SHADER_HASH:
        return ExecuteScalarCopyHLE(info, cs_program, rasterizer, 1);
    case SCALAR_COPY64_SHADER_HASH:
        return ExecuteScalarCopyHLE(info, cs_program, rasterizer, 64);
    default:
        return false;
    }
}

} // namespace Vulkan
