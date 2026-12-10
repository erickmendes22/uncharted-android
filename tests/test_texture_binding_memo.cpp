// SPDX-License-Identifier: GPL-2.0-or-later
// Tests the production memo-maintenance helper with the real ImageDesc and ViewMemo.
// Image resolution / refresh / barriers are observed boundaries, not a Vulkan emulator.
// Optional timings cover CPU descriptor copying and memo bookkeeping only.
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/renderer_vulkan/texture_binding_memo.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

using Desc = VideoCore::TextureCache::ImageDesc;
using ImageId = VideoCore::ImageId;

// Same field types/order as Rasterizer::ImageDescCacheEntry. The descriptor and
// view memo are production types; no substitute byte blob is timed.
struct MemoEntry {
    std::array<u64, 4> sharp{};
    u32 flags = ~0u;
    Desc desc{};
    u64 found_generation = ~0ULL;
    ImageId found_id{};
    Desc found_desc{};
    u64 pinned = 0;
    u64 last_use = 0;
    VideoCore::TextureCache::ViewMemo view_memo{};
};

Desc MakeDesc(u32 i) {
    Desc d{};
    d.info.type = AmdGpu::ImageType::Color2D;
    d.info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    d.info.guest_address = 0x100000000ULL + u64(i) * 0x100000;
    d.info.size = {64u << (i % 4), 64u << ((i / 4) % 4), 1};
    d.info.guest_size = d.info.size.width * d.info.size.height * 4;
    d.info.resources = {1u + i % 9, 1u + (i % 3)};
    d.info.num_bits = 32;
    d.info.pitch = d.info.size.width;
    d.info.props.is_tiled = 1;
    d.info.props.is_pow2 = 1;
    u32 offset = 0;
    for (u32 mip = 0; mip < d.info.mips_layout.size(); ++mip) {
        const u32 w = std::max(1u, d.info.size.width >> mip);
        const u32 h = std::max(1u, d.info.size.height >> mip);
        d.info.mips_layout[mip] = {w * h * 4, w, h, offset};
        offset += w * h * 4;
    }
    d.view_info.range.extent = d.info.resources;
    return d;
}

bool SameDesc(const Desc& a, const Desc& b) {
    return a.type == b.type && a.view_info == b.view_info &&
           EldenPerf::SameLayout(a.info, b.info) &&
           a.info.meta_info.cmask_addr == b.info.meta_info.cmask_addr &&
           a.info.meta_info.fmask_addr == b.info.meta_info.fmask_addr &&
           a.info.meta_info.htile_addr == b.info.meta_info.htile_addr &&
           a.info.meta_info.htile_clear_mask == b.info.meta_info.htile_clear_mask &&
           a.info.stencil_addr == b.info.stencil_addr &&
           a.info.stencil_size == b.info.stencil_size;
}

bool SameViewMemo(const VideoCore::TextureCache::ViewMemo& a,
                  const VideoCore::TextureCache::ViewMemo& b) {
    return a.image_id == b.image_id && a.backing == b.backing && a.view_id == b.view_id;
}

// Exact pre-change maintenance block from BindTextures (b2b81de3 and c1d35a29).
template <class Cache>
ImageId LegacyFindImage(Cache& cache, MemoEntry& entry, Desc& desc, u64 bind_epoch,
                        bool plain_binding) {
    const u64 generation = cache.RegistryGeneration();
    const auto image_id = cache.FindImage(desc);
    if (plain_binding && generation == cache.RegistryGeneration() &&
        entry.pinned != bind_epoch) {
        entry.found_generation = generation;
        entry.found_id = image_id;
        entry.found_desc = desc;
        entry.view_memo = {};
    }
    return image_id;
}

struct Event {
    u32 kind;
    u32 id;
    VideoCore::ImageViewInfo view;
    bool operator==(const Event&) const = default;
};

struct ResolutionBoundary {
    u64 generation = 1;
    u64 generation_reads = 0;
    bool churn = false;
    u32 alias_mip = 0;
    u32 alias_layer = 0;
    std::vector<Event> events;

    u64 RegistryGeneration() {
        ++generation_reads;
        return generation;
    }
    ImageId FindImage(Desc& desc) {
        const ImageId id{u32((desc.info.guest_address >> 20) % 4096)};
        events.push_back({0, id.index, desc.view_info});
        if (churn) ++generation;
        if (alias_mip) desc.view_info.range.base.level = alias_mip;
        if (alias_layer) desc.view_info.range.base.layer = alias_layer;
        return id;
    }
    void Observe(u32 kind, ImageId id, const Desc& desc) {
        events.push_back({kind, id.index, desc.view_info});
    }
};

struct BoundImage {
    ImageId id;
    Desc desc;
};

template <bool Optimized>
BoundImage Bind(ResolutionBoundary& cache, MemoEntry& entry, const Desc& input,
                u64 epoch, bool identity_enabled, bool plain, bool rebind) {
    // The caller's memo-hit condition, including the changed short-circuit order.
    const bool hit = Optimized
        ? identity_enabled && plain && entry.found_generation == cache.RegistryGeneration()
        : plain && entry.found_generation == cache.RegistryGeneration() && identity_enabled;
    BoundImage out{};
    if (hit) {
        entry.pinned = epoch;
        out = {entry.found_id, entry.found_desc};
        cache.Observe(1, out.id, out.desc); // MarkFound
    } else {
        out.desc = input;
        if constexpr (Optimized) {
            out.id = TextureBindingMemo::FindImage(cache, entry, out.desc, epoch,
                                                  identity_enabled, plain);
        } else {
            out.id = LegacyFindImage(cache, entry, out.desc, epoch, plain);
        }
    }
    if (rebind) {
        cache.Observe(2, out.id, out.desc); // second-pass rebind
        out.id = cache.FindImage(out.desc); // deliberately still resolves the image
    }
    cache.Observe(3, out.id, out.desc); // UpdateImage
    cache.Observe(4, out.id, out.desc); // FindView
    cache.Observe(5, out.id, out.desc); // Transit
    return out;
}

void Correctness() {
    u64 cases = 0;
    static const int backing_cookie = 0;
    for (bool identity_enabled : {false, true}) {
        std::array<MemoEntry, 31> legacy_entries{}, new_entries{};
        ResolutionBoundary legacy{}, optimized{};
        for (u32 i = 0; i < 12000; ++i) {
            const u32 slot = (i * 17) % legacy_entries.size();
            auto& before = legacy_entries[slot];
            auto& after = new_entries[slot];
            const u64 epoch = 1 + i / 7;
            // Reuse, descriptor churn, storage/depth descriptors, mip overrides,
            // alias subresources, registry churn, pinned entries and rebinds.
            auto desc = MakeDesc(slot + (i / 63) * 31);
            if (i % 11 == 0) {
                desc.type = VideoCore::TextureCache::BindingType::Storage;
                desc.view_info.is_storage = true;
            }
            if (i % 17 == 0) desc.info.props.is_depth = 1;
            const bool plain = i % 5 != 0;
            if (!plain) {
                desc.view_info.range.base.level = i % desc.info.resources.levels;
                desc.view_info.range.extent.levels = 1;
            }
            if (i % 9 == 0) before.pinned = after.pinned = epoch;
            if (i % 13 == 0) {
                before.view_memo = after.view_memo = {ImageId{3}, &backing_cookie, ImageId{7}};
            }
            if (i % 23 == 0) { // decoded T# cache replacement invalidates identity
                before.found_generation = after.found_generation = ~0ULL;
            }
            legacy.churn = optimized.churn = i % 37 == 0;
            legacy.alias_mip = optimized.alias_mip = (i % 3 == 0 ? i % 4 : 0);
            legacy.alias_layer = optimized.alias_layer = (i % 7 == 0 ? 1 : 0);
            legacy.events.clear();
            optimized.events.clear();
            const auto saved_memo = after;
            const auto a = Bind<false>(legacy, before, desc, epoch, identity_enabled, plain,
                                       i % 19 == 0);
            const auto b = Bind<true>(optimized, after, desc, epoch, identity_enabled, plain,
                                      i % 19 == 0);
            assert(a.id == b.id && SameDesc(a.desc, b.desc));
            assert(legacy.events == optimized.events);
            assert(legacy.generation == optimized.generation);
            if (identity_enabled) {
                assert(before.found_id == after.found_id);
                assert(before.found_generation == after.found_generation);
                assert(before.pinned == after.pinned);
                assert(SameDesc(before.found_desc, after.found_desc));
                assert(SameViewMemo(before.view_memo, after.view_memo));
                assert(legacy.generation_reads == optimized.generation_reads);
            } else {
                assert(after.found_id == saved_memo.found_id);
                assert(after.found_generation == saved_memo.found_generation);
                assert(after.pinned == saved_memo.pinned);
                assert(SameDesc(after.found_desc, saved_memo.found_desc));
                assert(SameViewMemo(after.view_memo, saved_memo.view_memo));
                assert(optimized.generation_reads == 0);
            }
            ++cases;
        }
    }
    std::printf("PASS: %llu differential bindings; actual ImageDesc=%zu bytes, memo entry=%zu; "
                "same resolution/rebind/refresh/view/barrier callbacks and final descriptors; "
                "non-Elden memo/pinning unchanged\n", (unsigned long long)cases,
                sizeof(Desc), sizeof(MemoEntry));
}

struct BenchBoundary {
    std::atomic<u64> generation{1};
    u64 RegistryGeneration() const { return generation.load(std::memory_order_acquire); }
    [[gnu::noinline]] ImageId FindImage(Desc& desc) const {
        // Opaque external boundary, as the real non-inline FindImage is to this
        // caller. It observes the entire production descriptor without adding
        // synthetic lookup costs or pretending to execute GPU/cache work.
        asm volatile("" : : "g"(&desc) : "memory");
        return ImageId{u32(desc.info.guest_address >> 20)};
    }
};

template <bool Optimized>
[[gnu::noinline]] u64 Lookup(BenchBoundary& cache, MemoEntry& entry, u64 epoch,
                            bool identity_enabled, bool plain) {
    const bool hit = Optimized
        ? identity_enabled && plain && entry.found_generation == cache.RegistryGeneration()
        : plain && entry.found_generation == cache.RegistryGeneration() && identity_enabled;
    if (hit) return entry.found_id.index;
    auto desc = entry.desc;
    ImageId id;
    if constexpr (Optimized) {
        id = TextureBindingMemo::FindImage(cache, entry, desc, epoch, identity_enabled, plain);
    } else {
        id = LegacyFindImage(cache, entry, desc, epoch, plain);
    }
    // Keep every memo store observable. The production entry survives calls and
    // is visible to non-Elden consumers; no LTO or dead-store benchmark shortcut.
    asm volatile("" : : "g"(&entry) : "memory");
    return id.index + desc.view_info.range.base.level + desc.info.guest_size;
}

u64 CpuNs() {
    timespec ts{};
    const int rc = clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    assert(rc == 0);
    return u64(ts.tv_sec) * 1000000000ULL + u64(ts.tv_nsec);
}

struct Measurement {
    double total_cpu_ms;
    std::vector<double> frame_cpu_us;
    u64 checksum;
};

template <bool Optimized>
Measurement Measure(u32 bindings, u32 frames, bool plain) {
    constexpr u32 WorkingSet = 768; // sensitivity fixture, not inferred addresses
    std::vector<MemoEntry> entries(WorkingSet);
    for (u32 i = 0; i < WorkingSet; ++i) entries[i].desc = MakeDesc(i);
    BenchBoundary cache{};
    Measurement m{};
    m.frame_cpu_us.reserve(frames);
    for (u32 frame = 0; frame < frames + 8; ++frame) {
        const u64 start = CpuNs();
        u64 sum = 0;
        for (u32 i = 0; i < bindings; ++i) {
            auto& entry = entries[(i * 17 + frame * 7) % WorkingSet];
            sum += Lookup<Optimized>(cache, entry, frame + 1, false, plain);
        }
        const u64 elapsed = CpuNs() - start;
        if (frame >= 8) {
            m.total_cpu_ms += double(elapsed) / 1e6;
            m.frame_cpu_us.push_back(double(elapsed) / 1e3);
            m.checksum += sum;
        }
    }
    return m;
}

double Percentile(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    const double index = q * (values.size() - 1);
    const auto lo = std::size_t(index);
    const auto hi = std::min(values.size() - 1, lo + 1);
    return values[lo] + (values[hi] - values[lo]) * (index - lo);
}

void Benchmark(u32 frames, u32 repeats, std::span<const u32> binding_counts) {
    std::puts("SYNTHETIC_CPU_ONLY: real helper/descriptor; opaque FindImage boundary; "
              "768-descriptor fixture; 0/100% plain sensitivity; no Vulkan/GPU/FPS claim");
    for (const auto bindings : binding_counts) {
        const auto profile = "bindings_" + std::to_string(bindings);
        for (bool plain : {false, true}) {
            std::array<std::vector<double>, 2> totals, frame_times;
            u64 reference_checksum = 0;
            // ABBA ordering per pair avoids treating all baseline runs as one time period.
            for (u32 repeat = 0; repeat < repeats; ++repeat) {
                const bool optimized_first = repeat % 2;
                for (u32 step = 0; step < 2; ++step) {
                    const bool opt = optimized_first != bool(step);
                    auto m = opt ? Measure<true>(bindings, frames, plain)
                                 : Measure<false>(bindings, frames, plain);
                    if (!reference_checksum) reference_checksum = m.checksum;
                    assert(reference_checksum == m.checksum);
                    totals[opt].push_back(m.total_cpu_ms);
                    frame_times[opt].insert(frame_times[opt].end(),
                                           m.frame_cpu_us.begin(), m.frame_cpu_us.end());
                    std::printf("TRIAL profile=%s plain=%u repeat=%u variant=%s frames=%u "
                                "cpu_ms=%.6f checksum=%llu\n", profile.c_str(), unsigned(plain), repeat,
                                opt ? "optimized" : "baseline", frames, m.total_cpu_ms,
                                (unsigned long long)m.checksum);
                }
            }
            const auto a = Percentile(totals[0], 0.5), b = Percentile(totals[1], 0.5);
            std::printf("SUMMARY profile=%s bindings=%u plain=%u frames=%u repeats=%u "
                        "descriptor_bytes_per_frame=%llu->0 registry_reads_per_frame=%llu->0 "
                        "median_trial_cpu_ms=%.6f->%.6f change_percent=%.3f "
                        "median_frame_cpu_us=%.3f->%.3f p99_frame_cpu_us=%.3f->%.3f\n",
                        profile.c_str(), bindings, unsigned(plain), frames, repeats,
                        (unsigned long long)(plain ? u64(bindings) * sizeof(Desc) : 0),
                        (unsigned long long)(u64(bindings) * (plain ? 3 : 1)), a, b,
                        (b / a - 1) * 100, Percentile(frame_times[0], 0.5),
                        Percentile(frame_times[1], 0.5), Percentile(frame_times[0], 0.99),
                        Percentile(frame_times[1], 0.99));
        }
    }
}

int main(int argc, char** argv) {
    Correctness();
    if (argc > 1 && std::string_view(argv[1]) == "--benchmark") {
        const u32 frames = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 128;
        const u32 repeats = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 8;
        assert(frames > 0 && repeats > 0);
        // Generic defaults. Captured workload counts can be supplied privately
        // as: --benchmark <frames> <repeats> [bindings-per-frame ...].
        std::vector<u32> binding_counts{4096, 6144, 8192};
        if (argc > 4) {
            binding_counts.clear();
            for (int i = 4; i < argc; ++i) {
                const auto bindings = std::strtoul(argv[i], nullptr, 10);
                assert(bindings > 0 && bindings <= UINT32_MAX);
                binding_counts.push_back(static_cast<u32>(bindings));
            }
        }
        Benchmark(frames, repeats, binding_counts);
    }
}
