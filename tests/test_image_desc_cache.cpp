// SPDX-License-Identifier: GPL-2.0-or-later
// Real descriptor constructors and the production decode-cache algorithm.
// Optional timings stop before image resolution, descriptor copying and Vulkan.
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/renderer_vulkan/image_desc_cache.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "core/libraries/kernel/process.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

// The Android implementation also returns constant zero. These are the only
// platform boundaries supplied here; all descriptor/tiling/format code is real.
namespace Libraries::Kernel {
s32 PS4_SYSV_ABI sceKernelIsNeoMode() { return 0; }
}
void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }

using Desc = VideoCore::TextureCache::ImageDesc;
using ImageId = VideoCore::ImageId;
using ViewMemo = VideoCore::TextureCache::ViewMemo;
namespace Decode = Vulkan::ImageDescCache;

// Same layout/field types as Rasterizer::ImageDescCacheEntry, which is private.
// No descriptor/constructor stand-in or fake decode delay is used.
struct Entry {
    std::array<u64, 4> sharp{};
    u32 flags = ~0u;
    Desc desc{};
    u64 found_generation = ~0ULL;
    ImageId found_id{};
    Desc found_desc{};
    u64 pinned = 0;
    u64 last_use = 0;
    ViewMemo view_memo{};
};
struct State {
    std::vector<Entry> entries;
    boost::container::static_vector<Entry, Shader::NUM_IMAGES> overflow;
    u64 epoch = 1;
    u64 uses = 0;
    explicit State(size_t capacity = 4096) : entries(capacity) {}
};
struct TimedState {
    // Production has a fixed std::array<4096>. Keep its compile-time modulo
    // and contiguous entry stride; heap ownership only avoids a large stack.
    std::unique_ptr<std::array<Entry, 4096>> storage =
        std::make_unique<std::array<Entry, 4096>>();
    std::array<Entry, 4096>& entries = *storage;
    boost::container::static_vector<Entry, Shader::NUM_IMAGES> overflow;
    u64 epoch = 1;
    u64 uses = 0;
};
struct Input {
    AmdGpu::Image sharp;
    Shader::ImageResource resource;
};

// Independent copy of the original CachedImageDescEntry algorithm. In timed
// trials it retains only the existing decode counters, with no new observer.
template <class CacheState>
Entry& Legacy(CacheState& state, const Input& input, u64 hash, bool elden, bool toggle_disabled) {
    const auto& sharp = input.sharp;
    const auto& res = input.resource;
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2;
    auto* set = &state.entries[(hash % (state.entries.size() / 2)) * 2];
    const auto matches = [&](const Entry& e) { return e.flags == flags && e.sharp == key; };
    const bool plain = !res.is_written && !res.is_depth && !res.is_array && !res.table_count &&
                       sharp.GetBaseType() == AmdGpu::ImageType::Color2D;
    const bool disabled = (elden && !plain) || toggle_disabled;
    Entry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == state.epoch) slot = slot == &set[0] ? &set[1] : &set[0];
        if (slot->pinned == state.epoch) slot = &state.overflow.emplace_back();
    }
    slot->last_use = ++state.uses;
    auto& entry = *slot;
    if (elden) {
        (disabled || !matches(entry) ? BbStats::desc_decode_misses : BbStats::desc_decode_hits)
            .fetch_add(1, std::memory_order_relaxed);
    }
    if (entry.flags != flags || entry.sharp != key || disabled) {
        entry.desc = Desc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.view_memo = {};
    }
    return entry;
}
template <class CacheState>
Entry& Optimized(CacheState& state, const Input& input, u64 hash, bool elden, bool disabled) {
    return Decode::FindOrDecode(input.sharp, input.resource, hash, state.entries,
                                state.overflow, state.epoch, state.uses, elden, disabled);
}

bool SameDesc(const Desc& a, const Desc& b) {
    // Never compare padding or unused trailing mip slots.
    return a.type == b.type && a.view_info == b.view_info &&
           EldenPerf::SameLayout(a.info, b.info) &&
           a.info.meta_info.cmask_addr == b.info.meta_info.cmask_addr &&
           a.info.meta_info.fmask_addr == b.info.meta_info.fmask_addr &&
           a.info.meta_info.htile_addr == b.info.meta_info.htile_addr &&
           a.info.meta_info.htile_clear_mask == b.info.meta_info.htile_clear_mask &&
           a.info.stencil_addr == b.info.stencil_addr && a.info.stencil_size == b.info.stencil_size;
}
bool SameViewMemo(const ViewMemo& a, const ViewMemo& b) {
    return a.image_id == b.image_id && a.backing == b.backing && a.view_id == b.view_id;
}
void SameState(const State& a, const State& b) {
    assert(a.uses == b.uses && a.overflow.size() == b.overflow.size());
    const auto compare = [](const Entry& x, const Entry& y) {
        assert(x.sharp == y.sharp && x.flags == y.flags && x.pinned == y.pinned &&
               x.last_use == y.last_use && x.found_generation == y.found_generation &&
               x.found_id == y.found_id && SameViewMemo(x.view_memo, y.view_memo));
        if (x.flags != ~0u) assert(SameDesc(x.desc, y.desc));
    };
    for (size_t i = 0; i < a.entries.size(); ++i) compare(a.entries[i], b.entries[i]);
    for (size_t i = 0; i < a.overflow.size(); ++i) compare(a.overflow[i], b.overflow[i]);
}

Input MakeInput(u32 seed, u32 flags, AmdGpu::ImageType type, u32 levels = 8) {
    Input out{AmdGpu::Image::Null(bool(flags & 2)), {}};
    auto& s = out.sharp;
    auto& r = out.resource;
    r.is_written = flags & 1;
    r.is_depth = flags & 2;
    r.is_array = flags & 4;
    s.base_address = 0x10000000ULL + u64(seed) * 0x2000;
    s.width = s.pitch = (64u << (seed % 3)) - 1;
    s.height = (64u << ((seed / 3) % 3)) - 1;
    s.type = u64(type);
    s.depth = type == AmdGpu::ImageType::Color3D ? 7 : (seed % 4);
    if (type == AmdGpu::ImageType::Color1D || type == AmdGpu::ImageType::Color1DArray) s.height = 0;
    const bool msaa = type == AmdGpu::ImageType::Color2DMsaa ||
                      type == AmdGpu::ImageType::Color2DMsaaArray;
    s.last_level = msaa ? 1 + seed % 3 : levels - 1;
    s.base_level = msaa ? 0 : seed % levels;
    s.base_array = seed % (s.depth + 1);
    s.last_array = s.depth;
    s.min_lod = (seed % 4) * 256;
    s.pow2pad = seed % 2;
    s.alt_tile_mode = seed % 2;
    if (seed % 3 == 0) s.tiling_index = u64(AmdGpu::TileMode::DisplayLinearAligned);
    if (r.is_depth && seed % 2 == 0) {
        s.data_format = u64(AmdGpu::DataFormat::Format16);
        s.num_format = u64(AmdGpu::NumberFormat::Unorm);
    } else if (!r.is_depth && seed % 3 == 1) {
        s.num_format = u64(AmdGpu::NumberFormat::Srgb);
    }
    return out;
}

void Correctness() {
    constexpr AmdGpu::ImageType types[]{AmdGpu::ImageType::Color1D, AmdGpu::ImageType::Color2D,
        AmdGpu::ImageType::Color3D, AmdGpu::ImageType::Cube, AmdGpu::ImageType::Color1DArray,
        AmdGpu::ImageType::Color2DArray, AmdGpu::ImageType::Color2DMsaa,
        AmdGpu::ImageType::Color2DMsaaArray};
    u64 cases = 0;
    for (bool elden : {false, true}) {
        for (bool disabled : {false, true}) {
            State old{64}, now{64};
            for (u32 i = 0; i < 1536; ++i) {
                if (i % 16 == 0) {
                    ++old.epoch; ++now.epoch;
                    old.overflow.clear(); now.overflow.clear();
                }
                auto in = MakeInput(i / 3, i % 8, types[(i / 8) % std::size(types)],
                                    1 + (i / 64) % 8);
                // Every resource option excluded from the key is varied here.
                in.resource.is_atomic = i % 2;
                in.resource.is_r128 = i % 3;
                in.resource.needs_native = i % 5;
                in.resource.constant_mip_index = i % 8;
                in.resource.mip_fallback_mode = Shader::MipStorageFallbackMode(i % 3);
                in.resource.post_op = (i % 2) ? Shader::SharpFetchPostOp::None
                    : Shader::SharpFetchPostOp::ConvertCubeTo2DArray;
                in.resource.table_count = i % 4;
                in.resource.table_stride_dw = 8 + i % 3;
                in.resource.sharp_fetch.load_mask = u8(i);
                in.resource.sharp_fetch.immediates.fill(i);
                in.resource.sharp_fetch.offsets.fill(u16(i));
                const auto hash = Vulkan::ImageDescHash(in.sharp, in.resource);
                const Desc expected{in.sharp, in.resource};
                for (u32 reuse = 0; reuse < 3; ++reuse) {
                    auto& a = Legacy(old, in, hash, elden, disabled);
                    auto& b = Optimized(now, in, hash, elden, disabled);
                    assert(SameDesc(a.desc, expected) && SameDesc(b.desc, expected));
                    // Caller adjustments operate on a copy, including mip/alias rebinds.
                    auto copy = b.desc;
                    copy.view_info.range.base.level ^= 1;
                    copy.info.guest_address += 256;
                    assert(!SameDesc(copy, b.desc));
                    assert(SameDesc(b.desc, expected));
                    if (!elden || disabled) SameState(old, now);
                    ++cases;
                }
            }
        }
    }
    // Each of the 32 raw bytes is part of the key, including reserved bits.
    // Choose safe bit flips, preserving valid formats/types/tile modes.
    constexpr std::array<u8, 32> masks{1,1,1,1,1,1,1,64,1,1,1,1,1,16,1,4,
                                      1,1,1,1,1,1,1,128,1,1,1,128,1,1,1,1};
    for (size_t byte = 0; byte < masks.size(); ++byte) {
        State s{4};
        auto a = MakeInput(1, 1, AmdGpu::ImageType::Color2D);
        auto b = a;
        auto* raw = reinterpret_cast<u8*>(&b.sharp);
        raw[byte] ^= masks[byte];
        Optimized(s, a, 0, true, false);
        const auto misses = BbStats::desc_decode_misses.load();
        auto& entry = Optimized(s, b, 0, true, false); // deliberate hash collision
        assert(BbStats::desc_decode_misses.load() == misses + 1);
        assert(SameDesc(entry.desc, Desc{b.sharp, b.resource}));
    }
    // The three key flags vary independently on the same valid 32-bit-float T#.
    State flags{32};
    auto fixed = MakeInput(1, 2, AmdGpu::ImageType::Color2DArray);
    for (u32 f = 0; f < 8; ++f) {
        fixed.resource.is_written = f & 1;
        fixed.resource.is_depth = f & 2;
        fixed.resource.is_array = f & 4;
        auto& entry = Optimized(flags, fixed, 0, true, false);
        assert(SameDesc(entry.desc, Desc{fixed.sharp, fixed.resource}));
    }
    // Non-key resource flags do not change constructors; the hit preserves
    // identity metadata. A disabled cache rebuild still clears it as before.
    State isolated{4};
    auto input = MakeInput(3, 1, AmdGpu::ImageType::Color2D);
    auto& first = Optimized(isolated, input, 0, true, false);
    static const int backing = 1;
    first.found_generation = 123;
    first.view_memo = {ImageId{7}, &backing, ImageId{9}};
    const auto memo = first.view_memo;
    for (u32 i = 0; i < 64; ++i) {
        input.resource.table_count = i % 4;
        input.resource.table_stride_dw = u8(8 + i);
        input.resource.is_atomic = i % 2;
        input.resource.is_r128 = i % 3;
        input.resource.needs_native = i % 5;
        input.resource.constant_mip_index = i % 8;
        input.resource.mip_fallback_mode = Shader::MipStorageFallbackMode(i % 3);
        input.resource.post_op = (i % 2) ? Shader::SharpFetchPostOp::None
            : Shader::SharpFetchPostOp::ConvertCubeTo2DArray;
        auto& reused = Optimized(isolated, input, 0, true, false);
        assert(&reused == &first && reused.found_generation == 123);
        assert(SameViewMemo(reused.view_memo, memo));
        assert(SameDesc(reused.desc, Desc{input.sharp, input.resource}));
    }
    auto& disabled = Optimized(isolated, input, 0, true, true);
    assert(disabled.found_generation == ~0ULL && SameViewMemo(disabled.view_memo, {}));
    // Same set, both ways pinned: overflow must preserve previously returned
    // descriptors and never replace a binding's pinned storage.
    for (bool elden : {false, true}) {
        State old{4}, now{4};
        auto a = MakeInput(1, 0, AmdGpu::ImageType::Color2D);
        auto b = MakeInput(2, 0, AmdGpu::ImageType::Color2D);
        auto c = MakeInput(3, 0, AmdGpu::ImageType::Color2D);
        auto& oa = Legacy(old, a, 0, elden, false);
        auto& na = Optimized(now, a, 0, elden, false);
        oa.pinned = old.epoch; na.pinned = now.epoch;
        auto& ob = Legacy(old, b, 0, elden, false);
        auto& nb = Optimized(now, b, 0, elden, false);
        ob.pinned = old.epoch; nb.pinned = now.epoch;
        auto& oc = Legacy(old, c, 0, elden, false);
        auto& nc = Optimized(now, c, 0, elden, false);
        assert(&oc == &old.overflow[0] && &nc == &now.overflow[0]);
        assert(SameDesc(na.desc, Desc{a.sharp,a.resource}));
        assert(SameDesc(nb.desc, Desc{b.sharp,b.resource}));
        assert(SameDesc(nc.desc, Desc{c.sharp,c.resource}));
        SameState(old, now);
    }
    // The additional counters reflect only the newly admitted classes and
    // disappear when diagnostics are disabled. Existing totals still apply.
    State diagnostic{4};
    auto d = MakeInput(1, 1, AmdGpu::ImageType::Color2D);
    const auto h = BbStats::desc_decode_extended_hits.load();
    const auto m = BbStats::desc_decode_extended_misses.load();
    Optimized(diagnostic, d, 0, true, false);
    Optimized(diagnostic, d, 0, true, false);
    assert(BbStats::desc_decode_extended_hits.load() - h == u64(BbStats::Enabled()));
    assert(BbStats::desc_decode_extended_misses.load() - m == u64(BbStats::Enabled()));
    std::printf("PASS: %llu constructor/cache differential cases; raw 32B key, three flags, "
                "all image types, mip/table options, disabled, collision, pinning/overflow, "
                "isolated copies and real diagnostics; ImageDesc=%zu Entry=%zu\n",
                (unsigned long long)cases, sizeof(Desc), sizeof(Entry));
}

struct Scenario {
    const char* name;
    u32 extended_bp, cold_bp, levels;
    bool collisions = false;
    bool disabled = false;
    bool all_cold = false;
};
struct Workload {
    std::vector<Input> plain, extended;
    explicit Workload(const Scenario& s) {
        std::array<u32, 2048> occupancy{};
        for (u32 seed = 1; plain.size() < (s.collisions ? 3u : 256u) || extended.size() < 256; ++seed) {
            const bool ext = plain.size() >= (s.collisions ? 3u : 256u);
            auto in = MakeInput(seed, ext ? (1u << (seed % 3)) : 0,
                                ext && seed % 4 == 0 ? AmdGpu::ImageType::Color3D
                                                    : AmdGpu::ImageType::Color2D,
                                s.levels);
            if (ext && seed % 4 == 1) in.resource.table_count = 4;
            const auto set = Vulkan::ImageDescHash(in.sharp, in.resource) % 2048;
            if (s.collisions && !ext) {
                if (set != 0) continue; // actual hash collision, no fake hash
            } else if (occupancy[set] >= 1) {
                continue;
            }
            ++occupancy[set];
            (ext ? extended : plain).push_back(in);
        }
    }
    Input Get(const Scenario& s, u64 sequence) const {
        const u32 score = u32((sequence * 7919) % 10000);
        const bool ext = score < s.extended_bp;
        const auto& list = ext ? extended : plain;
        auto in = list[(sequence * 17) % list.size()];
        const bool cold = s.all_cold || (!ext && score < s.extended_bp + s.cold_bp);
        if (cold) in.sharp.base_address = 0x200000000ULL + sequence * 0x2000;
        return in;
    }
};
struct Counts {
    u64 hits, misses, extended_hits, extended_misses;
};
Counts ReadCounts() {
    return {BbStats::desc_decode_hits.load(), BbStats::desc_decode_misses.load(),
            BbStats::desc_decode_extended_hits.load(), BbStats::desc_decode_extended_misses.load()};
}
Counts Difference(const Counts& a, const Counts& b) {
    return {a.hits-b.hits, a.misses-b.misses, a.extended_hits-b.extended_hits,
            a.extended_misses-b.extended_misses};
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
    Counts counts{};
    u64 checksum = 0;
};
template <bool New>
[[gnu::noinline]] u64 Bind(TimedState& state, const Input& in, bool disabled) {
    const u64 hash = Vulkan::ImageDescHash(in.sharp, in.resource);
    auto& entry = New ? Optimized(state, in, hash, true, disabled)
                      : Legacy(state, in, hash, true, disabled);
    // Make the returned real descriptor observable to a caller. No added work
    // pretending to be FindImage, refresh, binding copies or GPU barriers.
    asm volatile("" : : "g"(&entry.desc) : "memory");
    const auto& d = entry.desc;
    return d.info.guest_address + d.info.guest_size + d.view_info.range.base.level +
           d.info.mips_layout[d.info.resources.levels - 1].offset + u32(d.view_info.format);
}
template <bool New>
Measurement Measure(const Scenario& s, const Workload& work, u32 bindings, u32 frames) {
    TimedState state;
    Measurement out;
    out.frames_us.reserve(frames);
    Counts before{};
    for (u32 frame = 0; frame < frames + 4; ++frame) {
        ++state.epoch;
        if (frame == 4) before = ReadCounts();
        u64 checksum = 0;
        const auto start = CpuNs();
        for (u32 i = 0; i < bindings; ++i) {
            const auto input = work.Get(s, u64(frame) * bindings + i);
            checksum += Bind<New>(state, input, s.disabled);
        }
        const auto elapsed = CpuNs() - start;
        if (frame >= 4) {
            out.cpu_ms += double(elapsed) / 1e6;
            out.frames_us.push_back(double(elapsed) / 1e3);
            out.checksum += checksum;
        }
    }
    out.counts = Difference(ReadCounts(), before);
    assert(out.counts.hits + out.counts.misses == u64(bindings) * frames);
    return out;
}
double Percentile(std::vector<double> values, double q) {
    std::sort(values.begin(), values.end());
    const double at = q * (values.size() - 1);
    const auto lo = size_t(at), hi = std::min(values.size() - 1, lo + 1);
    return values[lo] + (values[hi] - values[lo]) * (at - lo);
}
void Benchmark(u32 frames, u32 repeats, std::span<const u32> loads, u32 reference_miss_bp) {
    const u32 quarter = reference_miss_bp / 4, half = reference_miss_bp / 2;
    const Scenario scenarios[]{
        {"plain_hot", 0, 0, 8}, {"extended_hot_1mip", 10000, 0, 1},
        {"extended_hot_8mip", 10000, 0, 8},
        {"reference_ban0", 0, reference_miss_bp, 8},
        {"reference_ban25", quarter, reference_miss_bp-quarter, 8},
        {"reference_ban50", half, reference_miss_bp-half, 8},
        {"reference_ban100", reference_miss_bp, 0, 8},
        {"all_cold", 5000, 0, 8, false, false, true},
        {"plain_collision3", 0, 0, 8, true},
        {"extended_disabled", 10000, 0, 8, false, true}};
    std::printf("SYNTHETIC_CPU_ONLY: production decode cache, hash, ImageInfo/ImageViewInfo "
                "constructors, counters; no identity lookup/Vulkan/GPU/FPS; reference_miss_bp=%u\n",
                reference_miss_bp);
    for (const auto load : loads) {
        for (const auto& s : scenarios) {
            const Workload work{s};
            std::array<std::vector<double>, 2> totals, frame_times;
            std::array<Counts, 2> observed{};
            u64 expected_checksum = 0;
            for (u32 repeat = 0; repeat < repeats; ++repeat) {
                for (u32 step = 0; step < 2; ++step) {
                    const bool opt = bool(repeat % 2) != bool(step);
                    auto m = opt ? Measure<true>(s, work, load, frames)
                                 : Measure<false>(s, work, load, frames);
                    if (!repeat && !step) expected_checksum = m.checksum;
                    assert(m.checksum == expected_checksum);
                    observed[opt] = m.counts;
                    totals[opt].push_back(m.cpu_ms);
                    frame_times[opt].insert(frame_times[opt].end(), m.frames_us.begin(), m.frames_us.end());
                    std::printf("TRIAL scenario=%s bindings=%u repeat=%u variant=%s frames=%u "
                                "cpu_ms=%.6f hits=%llu misses=%llu extended_hits=%llu "
                                "extended_misses=%llu checksum=%llu\n", s.name, load, repeat,
                                opt ? "optimized" : "baseline", frames, m.cpu_ms,
                                (unsigned long long)m.counts.hits, (unsigned long long)m.counts.misses,
                                (unsigned long long)m.counts.extended_hits,
                                (unsigned long long)m.counts.extended_misses,
                                (unsigned long long)m.checksum);
                }
            }
            const auto a = Percentile(totals[0], .5), b = Percentile(totals[1], .5);
            std::printf("SUMMARY scenario=%s bindings=%u frames=%u repeats=%u extended_bp=%u "
                        "cold_bp=%u baseline_hits=%llu baseline_misses=%llu new_hits=%llu new_misses=%llu "
                        "median_trial_cpu_ms=%.6f->%.6f change_percent=%.3f "
                        "median_frame_cpu_us=%.3f->%.3f p99_frame_cpu_us=%.3f->%.3f\n",
                        s.name, load, frames, repeats, s.extended_bp, s.cold_bp,
                        (unsigned long long)observed[0].hits, (unsigned long long)observed[0].misses,
                        (unsigned long long)observed[1].hits, (unsigned long long)observed[1].misses,
                        a, b, (b/a-1)*100, Percentile(frame_times[0], .5), Percentile(frame_times[1], .5),
                        Percentile(frame_times[0], .99), Percentile(frame_times[1], .99));
        }
    }
}
u32 ParseU32(const char* text, u32 minimum, u32 maximum, const char* name) {
    errno = 0;
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0' || text[0] == '-' ||
        value < minimum || value > maximum) {
        std::fprintf(stderr, "Invalid %s: %s (expected %u..%u)\n", name, text, minimum, maximum);
        std::exit(2);
    }
    return static_cast<u32>(value);
}
int main(int argc, char** argv) {
    if (!std::getenv("BB_FRAME_STATS")) setenv("BB_FRAME_STATS", "1", 1);
    Correctness();
    if (argc > 1 && std::string_view(argv[1]) == "--benchmark") {
        const u32 frames = argc > 2 ? ParseU32(argv[2], 1, UINT32_MAX, "frames") : 32;
        const u32 repeats = argc > 3 ? ParseU32(argv[3], 1, UINT32_MAX, "repeats") : 4;
        std::vector<u32> loads;
        u32 miss_bp = 1000; // generic 10% reference; caller supplies measured proportions
        for (int i = 4; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--reference-miss-bp") {
                if (++i >= argc) {
                    std::fputs("Missing --reference-miss-bp value\n", stderr);
                    return 2;
                }
                miss_bp = ParseU32(argv[i], 0, 10000, "reference miss basis points");
            } else {
                loads.push_back(ParseU32(argv[i], 1, UINT32_MAX, "bindings"));
            }
        }
        if (loads.empty()) loads = {4096, 6144};
        assert(frames > 0 && repeats > 0 && miss_bp <= 10000);
        Benchmark(frames, repeats, loads, miss_bp);
    }
}
