// SPDX-License-Identifier: GPL-2.0-or-later
// Differential tests and optional CPU measurements of the production image
// collection + perfect-match algorithm. No Vulkan calls or fabricated costs.
#include "video_core/multi_level_page_table.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_lookup.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

using namespace VideoCore;
using ImageIds = boost::container::small_vector<ImageId, 16>;
struct Traits {
    using Entry = ImageIds;
    static constexpr size_t AddressSpaceBits = 40;
    static constexpr size_t FirstLevelBits = 10;
    static constexpr size_t PageBits = 20;
};
using PageTable = MultiLevelPageTable<Traits>;
constexpr u64 PageSize = u64{1} << Traits::PageBits;

// The GPU-owning Image cannot be instantiated without a device. Use its real
// ImageInfo/flags, their actual offsets and the actual image stride, with inert
// storage for fields this algorithm never reads. PageTable, SlotVector and
// small_vector are the same production implementations, not substitutes.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
constexpr size_t InfoOffset = offsetof(Image, info);
constexpr size_t BeginOffset = offsetof(Image, guest_begin);
constexpr size_t EndOffset = offsetof(Image, guest_end);
#pragma GCC diagnostic pop
struct alignas(Image) LookupImage {
    ImageFlagBits flags = ImageFlagBits::Registered;
    std::array<std::byte, BeginOffset - sizeof(ImageFlagBits)> unused_before_bounds{};
    VAddr guest_begin;
    VAddr guest_end;
    std::array<std::byte, InfoOffset - EndOffset - sizeof(VAddr)> unused_after_bounds{};
    ImageInfo info;
    std::array<std::byte, sizeof(Image) - InfoOffset - sizeof(ImageInfo)> unused_backing{};
    explicit LookupImage(const ImageInfo& value)
        : guest_begin{value.guest_address}, guest_end{value.guest_address + value.guest_size},
          info{value} {}
};
static_assert(offsetof(LookupImage, guest_begin) == BeginOffset);
static_assert(offsetof(LookupImage, guest_end) == EndOffset);
static_assert(offsetof(LookupImage, info) == InfoOffset);
static_assert(sizeof(LookupImage) == sizeof(Image));

struct Query {
    ImageInfo info;
    AmdGpu::ImageType view_type = AmdGpu::ImageType::Color2D;
    bool exact_fmt = false;
};

ImageInfo MakeInfo(VAddr address, u32 bytes, u32 seed = 0) {
    ImageInfo info{};
    info.guest_address = address;
    info.guest_size = bytes;
    info.size = {256u + seed % 4, 256, 1};
    info.type = AmdGpu::ImageType::Color2D;
    info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    info.num_bits = 32;
    info.pitch = info.size.width;
    info.mips_layout[0] = {bytes, info.pitch, info.size.height, 0};
    return info;
}

struct Registry {
    PageTable pages;
    Common::SlotVector<LookupImage> images;
    std::vector<ImageId> live;
    ImageId Register(const ImageInfo& info) {
        const auto id = images.insert(info);
        live.push_back(id);
        for (u64 p = info.guest_address >> Traits::PageBits;
             p <= (info.guest_address + info.guest_size - 1) >> Traits::PageBits; ++p) {
            pages[p].push_back(id);
        }
        return id;
    }
    void Unregister(ImageId id) {
        const auto& info = images[id].info;
        for (u64 p = info.guest_address >> Traits::PageBits;
             p <= (info.guest_address + info.guest_size - 1) >> Traits::PageBits; ++p) {
            auto* ids = pages.find(p);
            assert(ids);
            const auto it = std::ranges::find(*ids, id);
            assert(it != ids->end());
            ids->erase(it);
        }
        live.erase(std::ranges::find(live, id));
        images.erase(id);
    }
};

// Independent reference: the original ForEachImageInRegion collection,
// temporary Picked cleanup, then the original FindImage perfect-match loop.
template <bool CountEntries>
ImageLookup::Result LegacyCollect(Registry& registry, const Query& q, ImageIds& ids) {
    ImageLookup::Result result;
    ImageIds picked;
    const auto& info = q.info;
    for (u64 page = info.guest_address >> Traits::PageBits;
         page <= (info.guest_address + info.guest_size - 1) >> Traits::PageBits; ++page) {
        const auto* entry = registry.pages.find(page);
        if (!entry) continue;
        if constexpr (CountEntries) result.page_entries += entry->size();
        for (const auto id : *entry) {
            auto& image = registry.images[id];
            if (image.flags & ImageFlagBits::Picked) continue;
            if (!(image.info.guest_address < info.guest_address + info.guest_size &&
                  info.guest_address < image.info.guest_address + image.info.guest_size)) continue;
            image.flags |= ImageFlagBits::Picked;
            picked.push_back(id);
            ids.push_back(id);
        }
    }
    for (const auto id : picked) registry.images[id].flags &= ~ImageFlagBits::Picked;
    for (const auto id : ids) {
        const auto& current = registry.images[id].info;
        if (current.guest_address != info.guest_address) continue;
        if (current.guest_size != info.guest_size) continue;
        if (current.size != info.size) continue;
        if (!current.resources.Contains(info.resources) ||
            (info.props.is_volume && !SameVolumeTiling(current, info))) continue;
        if (!IsVulkanFormatCompatible(current.pixel_format, info.pixel_format) ||
            current.type != info.type || current.num_samples != info.num_samples ||
            !IsViewTypeCompatible(q.view_type, current.type)) continue;
        if (q.exact_fmt && info.pixel_format != current.pixel_format) continue;
        result.exact = id;
    }
    return result;
}

void Check(Registry& registry, const Query& q) {
    std::vector<ImageFlagBits> flags;
    for (const auto id : registry.live) flags.push_back(registry.images[id].flags);
    ImageIds reference, actual, unsampled;
    const auto a = LegacyCollect<true>(registry, q, reference);
    const auto b = ImageLookup::Collect<Traits::PageBits, true>(
        q.info, q.view_type, q.exact_fmt, registry.pages, registry.images, actual);
    assert(reference == actual); // order matters to downstream ResolveOverlap
    assert(a.exact == b.exact && a.page_entries == b.page_entries);
    const auto c = ImageLookup::Collect<Traits::PageBits, false>(
        q.info, q.view_type, q.exact_fmt, registry.pages, registry.images, unsampled);
    assert(reference == unsampled && a.exact == c.exact && c.page_entries == 0);
    assert((bool(a.exact) && reference.size() == 1) == (bool(b.exact) && actual.size() == 1));
    for (size_t i = 0; i < registry.live.size(); ++i) {
        assert(flags[i] == registry.images[registry.live[i]].flags);
    }
}

void Correctness() {
    Registry registry;
    // Cross both 4 GiB and the page table's 1 GiB first-level boundary.
    const auto wide = MakeInfo(0xfffff000ULL, u32(PageSize * 3 + 8192));
    const auto first = registry.Register(wide);
    const auto second = registry.Register(wide);
    const auto tiny = registry.Register(MakeInfo(0x100001000ULL, 4096));
    for (const VAddr start : {0xffffe000ULL, 0xfffff000ULL, 0x100000000ULL,
                             0x100001000ULL, 0x100100000ULL, 0x100300000ULL}) {
        for (u32 bytes : {0u, 1u, 4096u, u32(PageSize), u32(PageSize * 4)}) {
            Check(registry, {MakeInfo(start, bytes)});
        }
    }
    Check(registry, {wide});
    registry.images[second].flags |= ImageFlagBits::Picked;
    Check(registry, {wide});
    registry.images[first].flags |= ImageFlagBits::Picked;
    Check(registry, {wide});
    registry.images[first].flags &= ~ImageFlagBits::Picked;
    registry.images[second].flags &= ~ImageFlagBits::Picked;
    registry.Unregister(second);
    const auto recycled = registry.Register(MakeInfo(0x1200000000ULL, 65536));
    assert(recycled == second); // exercise slot recycling after unlinking all pages
    Check(registry, {wide});
    Check(registry, {registry.images[recycled].info});
    registry.Unregister(tiny);

    // Same address with compatible/different formats, mip/layer coverage,
    // samples, view types and volume tiling changes. Last perfect match wins.
    auto image = MakeInfo(0x10a1000000ULL, 65536);
    image.resources = {4, 3};
    const auto compatible = registry.Register(image);
    image.pixel_format = vk::Format::eR8G8B8A8Srgb;
    registry.Register(image);
    for (u32 mode = 0; mode < 10; ++mode) {
        Query q{registry.images[compatible].info};
        if (mode == 1) q.exact_fmt = true;
        if (mode == 2) q.info.resources.levels = 5;
        if (mode == 3) q.info.resources.layers = 4;
        if (mode == 4) q.info.num_samples = 4;
        if (mode == 5) q.info.pixel_format = vk::Format::eR8Unorm;
        if (mode == 6) q.view_type = AmdGpu::ImageType::Color3D;
        if (mode == 7) q.info.size.width += 1;
        if (mode == 8) { q.info.props.is_volume = 1; q.info.pitch += 1; }
        if (mode == 9) q.info.props.is_depth = 1;
        Check(registry, q);
    }

    std::mt19937 rng(0x13ab97);
    for (u32 i = 0; i < 384; ++i) {
        const VAddr base = 0x1100000000ULL + u64(rng() % 32) * PageSize * 16;
        registry.Register(MakeInfo(base + (rng() % 256) * 4096,
                                  (1u + rng() % 768) * 4096, rng()));
    }
    for (u32 i = 0; i < 12000; ++i) {
        if (i % 13 == 0) {
            const auto id = registry.live[rng() % registry.live.size()];
            auto info = registry.images[id].info;
            registry.Unregister(id);
            if (i % 26 == 0) info.guest_address += 4096;
            registry.Register(info);
        }
        const auto id = registry.live[rng() % registry.live.size()];
        Query q{registry.images[id].info};
        if (i % 3 == 0) {
            q.info.guest_address += (rng() % 1024) * 4096;
            q.info.guest_size = (rng() % 1024) * 4096;
        }
        if (i % 5 == 0) q.info.size.width += 1;
        if (i % 7 == 0) q.exact_fmt = true;
        if (i % 11 == 0) registry.images[id].flags |= ImageFlagBits::Picked;
        Check(registry, q);
        registry.images[id].flags &= ~ImageFlagBits::Picked;
    }
    const Query sample_query{registry.images[registry.live.front()].info};
    ImageIds sample_ids;
    const auto expected = LegacyCollect<true>(registry, sample_query, sample_ids);
    const auto samples_before = BbStats::find_image_region_samples.load();
    const auto entries_before = BbStats::find_image_region_entries.load();
    const auto overlaps_before = BbStats::find_image_region_overlaps.load();
    const auto exact_before = BbStats::find_image_region_exact.load();
    const auto aliased_before = BbStats::find_image_region_aliased_exact.load();
    u64 sample_sequence = 0;
    for (u32 i = 0; i < 128; ++i) {
        ImageIds ids;
        const auto result = ImageLookup::CollectWithDiagnostics<Traits::PageBits>(
            sample_query.info, sample_query.view_type, sample_query.exact_fmt,
            registry.pages, registry.images, ids, sample_sequence);
        assert(ids == sample_ids && result.exact == expected.exact);
    }
    const u64 samples = BbStats::Enabled() ? 2 : 0;
    assert(BbStats::find_image_region_samples.load() - samples_before == samples);
    assert(BbStats::find_image_region_entries.load() - entries_before == samples * expected.page_entries);
    assert(BbStats::find_image_region_overlaps.load() - overlaps_before == samples * sample_ids.size());
    assert(BbStats::find_image_region_exact.load() - exact_before == samples * bool(expected.exact));
    assert(BbStats::find_image_region_aliased_exact.load() - aliased_before ==
           samples * (bool(expected.exact) && sample_ids.size() > 1));
    std::printf("PASS: ordered collection/perfect-match equivalence; 12000 churn queries; "
                "pre-Picked flags, duplicate pages, slot recycle, >4GiB addresses, empty ranges, "
                "formats/mips/layers/volume guards; real ImageInfo=%zu Image stride=%zu\n",
                sizeof(ImageInfo), sizeof(Image));
}

struct Scenario {
    const char* name;
    u32 records;
    u32 overlapping;
    u32 pages;
    bool perfect_match = true;
};

struct Workload {
    Registry registry;
    std::vector<Query> queries;
    u64 sample_sequence = 0;
    explicit Workload(const Scenario& s) {
        for (u32 group = 0; group < 32; ++group) {
            const VAddr base = 0x1000000000ULL + u64(group) * 32 * PageSize;
            const u32 bytes = s.pages == 1 ? 16384 : u32(s.pages * PageSize - 8192);
            Query q{MakeInfo(base + 4096, bytes)};
            for (u32 n = 0; n < s.records; ++n) {
                if (n < s.overlapping) {
                    auto info = q.info;
                    // Multiple exact alternatives preserve the last-match rule;
                    // others remain overlaps that a fallback would receive.
                    if (s.perfect_match) {
                        if (n % 3 == 1) info.size.width += 1;
                    } else if (n % 3 == 0) {
                        info.size.width += 1;
                    } else if (n % 3 == 1) {
                        info.guest_size -= 256;
                    } else {
                        info.pixel_format = vk::Format::eR16G16B16A16Sfloat;
                    }
                    registry.Register(info);
                } else {
                    registry.Register(MakeInfo(base + 65536 + u64(n) * 4096, 2048, n));
                }
            }
            queries.push_back(q);
        }
    }
};

struct Observation { u64 checksum, entries, overlaps, exact; };
template <bool Optimized>
[[gnu::noinline]] Observation Lookup(Workload& work, const Query& q) {
    ImageIds ids;
    ImageLookup::Result result;
    if constexpr (Optimized) {
        result = ImageLookup::CollectWithDiagnostics<Traits::PageBits>(
            q.info, q.view_type, q.exact_fmt, work.registry.pages, work.registry.images, ids,
            work.sample_sequence);
    } else {
        result = LegacyCollect<false>(work.registry, q, ids);
    }
    // Make the complete candidate list observable, as it is to ResolveOverlap,
    // without injecting a synthetic lookup/resolution delay into either version.
    asm volatile("" : : "g"(ids.data()), "g"(ids.size()) : "memory");
    return {u64(result.exact.index) + ids.size() * 257 +
                (ids.empty() ? 0 : ids.front().index + ids.back().index),
            result.page_entries, ids.size(), bool(result.exact)};
}

u64 CpuNs() {
    timespec ts{};
    const int rc = clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    assert(rc == 0);
    return u64(ts.tv_sec) * 1000000000ULL + u64(ts.tv_nsec);
}
struct Measurement {
    double cpu_ms = 0;
    std::vector<double> frames_us;
    Observation total{};
};
template <bool Optimized>
Measurement Measure(const Scenario& s, u32 lookups, u32 frames) {
    Workload work{s};
    Measurement out;
    out.frames_us.reserve(frames);
    for (u32 frame = 0; frame < frames + 4; ++frame) {
        Observation total{};
        const auto start = CpuNs();
        for (u32 i = 0; i < lookups; ++i) {
            const auto result = Lookup<Optimized>(work, work.queries[(i * 7 + frame) % 32]);
            total.checksum += result.checksum;
            total.entries += result.entries;
            total.overlaps += result.overlaps;
            total.exact += result.exact;
        }
        const auto elapsed = CpuNs() - start;
        if (frame >= 4) {
            out.cpu_ms += double(elapsed) / 1e6;
            out.frames_us.push_back(double(elapsed) / 1e3);
            out.total.checksum += total.checksum;
            out.total.entries += total.entries;
            out.total.overlaps += total.overlaps;
            out.total.exact += total.exact;
        }
    }
    return out;
}
double Percentile(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    const double index = q * (values.size() - 1);
    const auto lo = size_t(index), hi = std::min(values.size() - 1, lo + 1);
    return values[lo] + (values[hi] - values[lo]) * (index - lo);
}
void Benchmark(u32 frames, u32 repeats, std::span<const u32> loads, bool no_exact_only) {
    constexpr Scenario scenarios[]{{"empty_pages", 0, 0, 1},
                                    {"zero_overlap", 16, 0, 1},
                                    {"one_small", 16, 1, 1},
                                    {"eight_overlaps", 8, 8, 1},
                                    {"thirtytwo_overlaps", 32, 32, 1},
                                    {"multipage_one", 1, 1, 8},
                                    {"multipage_thirtytwo", 32, 32, 8},
                                    {"large_tail", 128, 128, 2},
                                    {"eight_no_exact", 8, 8, 1, false},
                                    {"thirtytwo_no_exact", 32, 32, 1, false},
                                    {"multipage_thirtytwo_no_exact", 32, 32, 8, false},
                                    {"large_tail_no_exact", 128, 128, 2, false}};
    std::puts("SYNTHETIC_CPU_ONLY: production collector/predicate/containers; real metadata "
              "and image stride; unknown overlap density swept; no Vulkan/GPU/FPS claim");
    for (const auto load : loads) {
        for (const auto& s : scenarios) {
            if (no_exact_only && s.perfect_match) continue;
            // Count real visits outside the timed baseline. Its original code
            // did not have a per-page counter; only the new production path's
            // 1/64 diagnostics are executed during timed queries.
            Workload preflight{s};
            Observation work_per_query{};
            for (const auto& q : preflight.queries) {
                ImageIds ids;
                const auto seen = LegacyCollect<true>(preflight.registry, q, ids);
                Check(preflight.registry, q);
                if (!s.perfect_match) assert(!seen.exact && ids.size() == s.overlapping);
                work_per_query.entries += seen.page_entries;
                work_per_query.overlaps += ids.size();
                work_per_query.exact += bool(seen.exact);
            }
            std::array<std::vector<double>, 2> totals, frame_times;
            Observation reference{};
            for (u32 repeat = 0; repeat < repeats; ++repeat) {
                for (u32 step = 0; step < 2; ++step) {
                    const bool opt = bool(repeat % 2) != bool(step);
                    auto m = opt ? Measure<true>(s, load, frames) : Measure<false>(s, load, frames);
                    if (!repeat && !step) reference = m.total;
                    assert(m.total.checksum == reference.checksum);
                    assert(m.total.overlaps == reference.overlaps);
                    assert(m.total.exact == reference.exact);
                    totals[opt].push_back(m.cpu_ms);
                    frame_times[opt].insert(frame_times[opt].end(), m.frames_us.begin(), m.frames_us.end());
                    std::printf("TRIAL scenario=%s lookups=%u repeat=%u variant=%s frames=%u "
                                "cpu_ms=%.6f checksum=%llu\n", s.name, load, repeat,
                                opt ? "optimized" : "baseline", frames, m.cpu_ms,
                                (unsigned long long)m.total.checksum);
                }
            }
            const double queries = double(preflight.queries.size());
            const double a = Percentile(totals[0], .5), b = Percentile(totals[1], .5);
            std::printf("SUMMARY scenario=%s lookups=%u frames=%u repeats=%u "
                        "entries_per_query=%.3f overlaps_per_query=%.3f exact_fraction=%.6f "
                        "temporary_flag_writes=%llu->%llu candidate_vector_pushes=%llu->%llu "
                        "median_trial_cpu_ms=%.6f->%.6f change_percent=%.3f "
                        "median_frame_cpu_us=%.3f->%.3f p99_frame_cpu_us=%.3f->%.3f\n",
                        s.name, load, frames, repeats, work_per_query.entries / queries,
                        work_per_query.overlaps / queries, work_per_query.exact / queries,
                        (unsigned long long)(reference.overlaps * 2),
                        (unsigned long long)(s.pages > 1 ? reference.overlaps * 2 : 0),
                        (unsigned long long)(reference.overlaps * 2),
                        (unsigned long long)reference.overlaps, a, b, (b / a - 1) * 100,
                        Percentile(frame_times[0], .5), Percentile(frame_times[1], .5),
                        Percentile(frame_times[0], .99), Percentile(frame_times[1], .99));
        }
    }
}
int main(int argc, char** argv) {
    // Captures use these counters; include their real production sampling cost.
    // Honor an explicit BB_FRAME_STATS=0 for the counter-disabled control.
    if (!std::getenv("BB_FRAME_STATS")) setenv("BB_FRAME_STATS", "1", 1);
    Correctness();
    if (argc > 1 && std::string_view(argv[1]) == "--benchmark") {
        const u32 frames = argc > 2 ? std::strtoul(argv[2], nullptr, 10) : 32;
        const u32 repeats = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 4;
        assert(frames > 0 && repeats > 0);
        std::vector<u32> loads{2048, 4096};
        bool no_exact_only = false;
        if (argc > 4) {
            loads.clear();
            for (int i = 4; i < argc; ++i) {
                if (std::string_view(argv[i]) == "--no-exact") {
                    no_exact_only = true;
                    continue;
                }
                const auto load = std::strtoul(argv[i], nullptr, 10);
                assert(load > 0 && load <= UINT32_MAX);
                loads.push_back(static_cast<u32>(load));
            }
        }
        if (loads.empty()) loads = {2048, 4096};
        Benchmark(frames, repeats, loads, no_exact_only);
    }
}
