// SPDX-License-Identifier: GPL-2.0-or-later
// Differential tests of the production exact-identity helpers and collector.
// Optional benchmark stops before ResolveOverlap, image creation, TouchImage,
// content refresh, metadata rebinding and Vulkan. It models an ordered query
// mixture, not a capture replay or an estimate of device frame time.
#include "video_core/renderer_vulkan/vk_scheduler.h"
// Unused TextureCache methods have existing atomic_ref enum casts. Suppress
// that header-only diagnostic; this fixture never calls those methods.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#include "video_core/texture_cache/texture_cache.h"
#pragma GCC diagnostic pop
#include "video_core/texture_cache/image_lookup.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <time.h>
#include <tuple>
#include <vector>

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }

using namespace VideoCore;
using Desc = TextureCache::ImageDesc;
using Binding = TextureCache::BindingType;
using Entry = ImageIdentity::Entry<Binding>;
using ImageIds = boost::container::small_vector<ImageId, 16>;
struct Traits {
    using Entry = ImageIds;
    static constexpr size_t AddressSpaceBits = 40;
    static constexpr size_t FirstLevelBits = 10;
    static constexpr size_t PageBits = 20;
};
using PageTable = MultiLevelPageTable<Traits>;
constexpr u64 PageSize = u64{1} << Traits::PageBits;
constexpr size_t CacheSize = 4096;

// Real offsets/stride, with inert bytes in GPU-owning fields never accessed by
// these helpers. Do not instantiate a Vulkan Image without a device. The image
// descriptors, registry containers, SlotIds and production algorithms are real.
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

struct Registry {
    PageTable pages;
    Common::SlotVector<LookupImage> images;
    EldenWorkload::ImageEpochs epochs;
    u64 generation = 0;

    u64 Epoch(const Desc& desc) const {
        return epochs.Get(desc.info.guest_address, desc.info.guest_size, generation);
    }
    void Change(const ImageInfo& info) {
        epochs.Change(info.guest_address, info.guest_size, ++generation);
    }
    ImageId Register(const ImageInfo& info) {
        assert(info.guest_size);
        const auto id = images.insert(info);
        Change(info);
        for (u64 page = info.guest_address >> Traits::PageBits;
             page <= (info.guest_address + info.guest_size - 1) >> Traits::PageBits; ++page) {
            pages[page].push_back(id);
        }
        return id;
    }
    void Unregister(ImageId id, bool erase = true) {
        auto& image = images[id];
        Change(image.info); // production invalidates before unlinking/deferred deletion
        for (u64 page = image.guest_begin >> Traits::PageBits;
             page <= (image.guest_end - 1) >> Traits::PageBits; ++page) {
            auto* ids = pages.find(page);
            assert(ids);
            const auto it = std::ranges::find(*ids, id);
            assert(it != ids->end());
            ids->erase(it);
        }
        image.flags &= ~ImageFlagBits::Registered;
        if (erase) images.erase(id);
    }
};

Desc MakeDesc(VAddr address, u32 bytes = 65536, Binding binding = Binding::Texture) {
    Desc desc{};
    auto& info = desc.info;
    info.guest_address = address;
    info.guest_size = bytes;
    info.size = {128, 128, 1};
    info.type = AmdGpu::ImageType::Color2D;
    info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    info.num_bits = 32;
    info.pitch = info.size.width;
    info.mips_layout = {};
    info.mips_layout[0] = {bytes, info.pitch, info.size.height, 0};
    desc.type = binding;
    return desc;
}

struct Query {
    Desc desc;
    bool exact_fmt = false;
};
struct Outcome {
    ImageId exact{};
    u64 fallback_digest = 0;
    size_t overlaps = 0;
    bool hit = false;
    u64 Digest() const {
        return exact ? u64(exact.index) + 1 : fallback_digest ^ 0xd49f5a822b37ad01ULL;
    }
};

Outcome CollectedOutcome(ImageId exact, const ImageIds& ids) {
    Outcome result{.exact = exact, .overlaps = ids.size()};
    if (!exact) {
        // Keep a fallback as a fallback. Preserve the ordered candidate list in
        // the checksum; do not synthesize ResolveOverlap/a replacement image.
        for (const auto id : ids) result.fallback_digest =
            result.fallback_digest * 0x100000001b3ULL + id.index + 1;
    }
    return result;
}

Outcome FullCollect(Registry& registry, const Query& query, ImageIds* out = nullptr) {
    ImageIds ids;
    const auto result = ImageLookup::Collect<Traits::PageBits, true>(
        query.desc.info, query.desc.view_info.type, query.exact_fmt,
        registry.pages, registry.images, ids);
    const auto outcome = CollectedOutcome(result.exact, ids);
    if (out) *out = ids;
    return outcome;
}

#ifdef IMAGE_IDENTITY_BASELINE_39
constexpr bool BaselineColorOnly = true;
constexpr const char* PolicyName = "color-only-0.1.39";
#else
constexpr bool BaselineColorOnly = false;
constexpr const char* PolicyName = "all-exact-selector";
#endif
template <class E>
constexpr bool HasVolumeKey = requires(E entry) { entry.is_volume; };
static_assert(HasVolumeKey<Entry> == !BaselineColorOnly,
              "historical label requires the historical header overlay");
struct Cache {
    std::unique_ptr<std::array<Entry, CacheSize>> entries =
        std::make_unique<std::array<Entry, CacheSize>>();
    u64 sample_sequence = 0;
    Entry& For(const Query& query) {
        return (*entries)[ImageIdentity::Hash(query.desc, query.exact_fmt) % CacheSize];
    }
};

// Each executable uses one actual production header. Historical comparisons
// compile this same harness with that header in an include overlay and define
// IMAGE_IDENTITY_BASELINE_39. Aliased exact reuse already exists in that baseline.
// The new executable includes the real new hit instrumentation. Both retain the
// outer volume-tiling check performed by FindImage after CanReuseExact.
Outcome Lookup(Cache& cache, Registry& registry, const Query& query) {
    auto& entry = cache.For(query);
    const bool key_matches = ImageIdentity::KeyMatches(entry, query.desc, query.exact_fmt);
    const u64 epoch = key_matches ? registry.Epoch(query.desc) : registry.generation;
    const bool reuse = key_matches &&
        ImageIdentity::CanReuseExact(entry, query.desc, registry.images, epoch) &&
        (!query.desc.info.props.is_volume ||
         SameVolumeTiling(registry.images[entry.image_id].info, query.desc.info));
    if (reuse) {
        BbStats::find_image_hits.fetch_add(1, std::memory_order_relaxed);
#ifndef IMAGE_IDENTITY_BASELINE_39
        ImageIdentity::RecordExtendedHit(query.desc);
#endif
        if (query.desc.type == Binding::RenderTarget && BbStats::Enabled()) {
            BbStats::find_image_target_hits.fetch_add(1, std::memory_order_relaxed);
        }
        if (entry.aliased_exact && BbStats::Enabled()) {
            BbStats::find_image_alias_hits.fetch_add(1, std::memory_order_relaxed);
            if (query.desc.type == Binding::RenderTarget) {
                BbStats::find_image_target_alias_hits.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return {.exact = entry.image_id, .hit = true};
    }
    BbStats::find_image_misses.fetch_add(1, std::memory_order_relaxed);
    if (query.desc.type == Binding::RenderTarget && BbStats::Enabled()) {
        BbStats::find_image_target_misses.fetch_add(1, std::memory_order_relaxed);
    }
    ImageIds ids;
    const auto result = ImageLookup::CollectWithDiagnostics<Traits::PageBits>(
        query.desc.info, query.desc.view_info.type, query.exact_fmt,
        registry.pages, registry.images, ids, cache.sample_sequence);
    entry = ImageIdentity::Remember(query.desc, query.exact_fmt, result.exact,
        registry.Epoch(query.desc), -1, -1, bool(result.exact),
        bool(result.exact) && ids.size() > 1);
    return CollectedOutcome(result.exact, ids);
}

size_t checks = 0;
// Two independent cache histories are each compared with the full collector.
// They use the same executable's policy; the A/B comparison uses two binaries.
void CheckBoth(Registry& registry, Cache& old_cache, Cache& new_cache, const Query& query) {
    ImageIds reference_ids;
    const auto reference = FullCollect(registry, query, &reference_ids);
    const auto old = Lookup(old_cache, registry, query);
    const auto now = Lookup(new_cache, registry, query);
    assert(old.exact == reference.exact && now.exact == reference.exact);
    assert(old.Digest() == reference.Digest() && now.Digest() == reference.Digest());
    if (!reference.exact) {
        assert(!old.hit && !now.hit);
        assert(old.overlaps == reference_ids.size() && now.overlaps == reference_ids.size());
    }
    for (const auto id : reference_ids) {
        assert(False(registry.images[id].flags & ImageFlagBits::Picked));
    }
    ++checks;
}

void Correctness() {
    Registry registry;
    Cache old_cache, new_cache;
    const Query query{MakeDesc(0x100010000ULL, 65536, Binding::RenderTarget)};
    const auto first = registry.Register(query.desc.info);
    CheckBoth(registry, old_cache, new_cache, query);
    assert(Lookup(old_cache, registry, query).hit);
    assert(Lookup(new_cache, registry, query).hit);

    // Persistent aliases and multiple exact matches: the LAST one must win.
    auto overlap = query.desc.info;
    overlap.size.width += 1;
    const auto partial = registry.Register(overlap);
    const auto last = registry.Register(query.desc.info);
    for (int i = 0; i < 8; ++i) CheckBoth(registry, old_cache, new_cache, query);
    assert(new_cache.For(query).image_id == last);
    assert(Lookup(old_cache, registry, query).hit);
    assert(Lookup(new_cache, registry, query).hit);
    const auto alias_before = BbStats::find_image_alias_hits.load();
    const auto rt_before = BbStats::find_image_target_alias_hits.load();
    Lookup(new_cache, registry, query);
    assert(BbStats::find_image_alias_hits.load() - alias_before == u64(BbStats::Enabled()));
    assert(BbStats::find_image_target_alias_hits.load() - rt_before == u64(BbStats::Enabled()));

    const Entry saved = new_cache.For(query);
    registry.Unregister(last, false); // deferred destruction leaves the SlotId allocated
    assert(registry.images.is_allocated(last));
    assert(!ImageIdentity::StillExact(saved, query.desc, registry.images));
    CheckBoth(registry, old_cache, new_cache, query);
    assert(new_cache.For(query).image_id == first);
    registry.images.erase(last);
    assert(!ImageIdentity::StillExact(saved, query.desc, registry.images));
    const auto recycled = registry.Register(query.desc.info);
    assert(recycled == last);
    assert(ImageIdentity::StillExact(saved, query.desc, registry.images));
    assert(!ImageIdentity::CanReuseExact(saved, query.desc, registry.images, registry.Epoch(query.desc)));
    CheckBoth(registry, old_cache, new_cache, query);
    assert(new_cache.For(query).image_id == recycled);
    registry.Unregister(partial);
    CheckBoth(registry, old_cache, new_cache, query);

    // Regional epoch hash collisions may invalidate conservatively. An unrelated
    // noncolliding registration must not needlessly discard a regional hit.
    auto remembered = new_cache.For(query);
    registry.Register(MakeDesc(query.desc.info.guest_address + PageSize * 2).info);
    assert(ImageIdentity::CanReuseExact(remembered, query.desc, registry.images, registry.Epoch(query.desc)));
    registry.Register(MakeDesc(query.desc.info.guest_address + PageSize * EldenWorkload::ImageEpochs::Limit).info);
    assert(!ImageIdentity::CanReuseExact(remembered, query.desc, registry.images, registry.Epoch(query.desc)));
    CheckBoth(registry, old_cache, new_cache, query);

    // Full-key rejection even when the hash is exactly equal (levels/layers are
    // deliberately not hashed), plus a real direct-mapped bucket collision.
    remembered = new_cache.For(query);
    Query changed = query;
    ++changed.desc.info.resources.levels;
    assert(ImageIdentity::Hash(changed.desc, false) == ImageIdentity::Hash(query.desc, false));
    assert(!ImageIdentity::KeyMatches(remembered, changed.desc, false));
    CheckBoth(registry, old_cache, new_cache, changed);
    Query collision = query;
    do {
        collision.desc.info.guest_address += PageSize;
    } while (ImageIdentity::Hash(collision.desc, false) % CacheSize !=
             ImageIdentity::Hash(query.desc, false) % CacheSize);
    registry.Register(collision.desc.info);
    CheckBoth(registry, old_cache, new_cache, collision);
    CheckBoth(registry, old_cache, new_cache, query);

    // Every cached key field is compared by the production helper, not a test copy.
    for (int field = 0; field < 12; ++field) {
        changed = query;
        bool exact_fmt = false;
        switch (field) {
        case 0: ++changed.desc.info.guest_address; break;
        case 1: ++changed.desc.info.guest_size; break;
        case 2: ++changed.desc.info.size.depth; break;
        case 3: changed.desc.info.pixel_format = vk::Format::eR8G8B8A8Srgb; break;
        case 4: changed.desc.info.type = AmdGpu::ImageType::Color2DArray; break;
        case 5: changed.desc.view_info.type = AmdGpu::ImageType::Color2DArray; break;
        case 6: ++changed.desc.info.num_samples; break;
        case 7: exact_fmt = true; break;
        case 8: changed.desc.type = Binding::Texture; break;
        case 9: ++changed.desc.info.resources.levels; break;
        case 10: ++changed.desc.info.resources.layers; break;
        case 11: ++changed.desc.info.size.width; break;
        }
        assert(!ImageIdentity::KeyMatches(remembered, changed.desc, exact_fmt));
    }
    // These nonvolume layout fields are absent from both the direct-mapped key
    // and the perfect-match predicate. The current selection-only cache can
    // reuse them; the historical full-layout guard rejected them. Every result
    // is still compared with a fresh full ordered scan below.
    CheckBoth(registry, old_cache, new_cache, query);
    remembered = new_cache.For(query);
    for (int field = 0; field < 13; ++field) {
        changed = query;
        auto& info = changed.desc.info;
        switch (field) {
        case 0: ++info.pitch; break;
        case 1: ++info.num_bits; break;
        case 2: info.tile_mode = AmdGpu::TileMode::Thin1DThin; break;
        case 3: info.array_mode = AmdGpu::ArrayMode::Array1DTiledThin1; break;
        case 4: ++info.bank_swizzle; break;
        case 5: info.alt_tile = !info.alt_tile; break;
        case 6: ++info.micro_tiled_mips; break;
        case 7: info.props.is_tiled = 1; break;
        case 8: info.props.is_pow2 = 1; break;
        case 9: ++info.mips_layout[0].offset; break;
        case 10: ++info.mips_layout[0].size; break;
        case 11: ++info.mips_layout[0].pitch; break;
        case 12: ++info.mips_layout[0].height; break;
        }
        assert(ImageIdentity::KeyMatches(remembered, changed.desc, false));
        assert(ImageLookup::IsPerfectMatch(registry.images[remembered.image_id].info,
            changed.desc.info, changed.desc.view_info.type, false));
        assert(ImageIdentity::CanReuseExact(remembered, changed.desc, registry.images,
            registry.Epoch(changed.desc)) == !BaselineColorOnly);
        CheckBoth(registry, old_cache, new_cache, changed);
        CheckBoth(registry, old_cache, new_cache, query);
    }

    // Every requested category is checked against the full ordered collector.
    // The historical overlay keeps its color-only guard; the new helper may
    // reuse all exact categories when the remaining safety guards hold.
    for (int mode = 0; mode < 11; ++mode) {
        Query q{MakeDesc(0x2000000000ULL + u64(mode) * 4 * PageSize)};
        if (mode == 1) q.desc.type = Binding::RenderTarget;
        if (mode == 2) q.desc.type = Binding::Storage;
        if (mode == 3) { q.desc.type = Binding::DepthTarget; q.desc.info.props.is_depth = 1; }
        if (mode == 4) q.desc.type = Binding::VideoOut;
        if (mode == 5) { q.desc.info.props.is_volume = 1; q.desc.info.type = AmdGpu::ImageType::Color3D;
                         q.desc.view_info.type = AmdGpu::ImageType::Color3D; }
        if (mode == 6) { q.desc.info.type = AmdGpu::ImageType::Color2DArray;
                         q.desc.view_info.type = AmdGpu::ImageType::Color2DArray; }
        if (mode == 7) q.desc.info.props.has_stencil = 1;
        if (mode == 8) q.desc.info.size.height = 1;
        if (mode == 9) q.desc.info.props.is_depth = 1;
        if (mode == 10) q.desc.info.props.is_volume = 1;
        registry.Register(q.desc.info);
        registry.Register(q.desc.info);
        CheckBoth(registry, old_cache, new_cache, q);
        const auto r = Lookup(new_cache, registry, q);
        assert(r.hit == (!BaselineColorOnly || mode < 2));
        CheckBoth(registry, old_cache, new_cache, q);
    }

    // Origins other than a pre-resolution perfect match cannot be promoted.
    const u64 epoch = registry.Epoch(query.desc);
    for (const auto& [mip, slice] : {std::pair{0, -1}, {-1, 0}, {1, 2}}) {
        auto entry = ImageIdentity::Remember(query.desc, false, recycled, epoch,
            mip, slice, true, true);
        assert(!ImageIdentity::CanReuseExact(entry, query.desc, registry.images, epoch));
    }
    auto resolved = ImageIdentity::Remember(query.desc, false, recycled, epoch,
        -1, -1, false, true);
    assert(!resolved.exact_candidate && !resolved.aliased_exact);
    assert(!ImageIdentity::CanReuseExact(resolved, query.desc, registry.images, epoch));
    Query no_match = query;
    no_match.desc.info.guest_address += 4096;
    no_match.desc.info.guest_size -= 8192;
    for (int i = 0; i < 4; ++i) CheckBoth(registry, old_cache, new_cache, no_match);

    // Cached image Picked is rejected. Other transient Picked candidates are
    // forbidden by FindImage's nonrecursive registry-lock/callback invariant;
    // an epoch alone cannot certify a lookup nested inside such a traversal.
    CheckBoth(registry, old_cache, new_cache, query);
    registry.images[recycled].flags |= ImageFlagBits::Picked;
    assert(!ImageIdentity::CanReuseExact(new_cache.For(query), query.desc,
        registry.images, registry.Epoch(query.desc)));
    registry.images[recycled].flags &= ~ImageFlagBits::Picked;

    // Multi-page deduplication and first-level page-table boundary crossing.
    Query wide{MakeDesc(0xfffff000ULL, u32(PageSize * 3 + 8192))};
    const auto wide_first = registry.Register(wide.desc.info);
    const auto wide_last = registry.Register(wide.desc.info);
    for (int i = 0; i < 4; ++i) CheckBoth(registry, old_cache, new_cache, wide);
    assert(new_cache.For(wide).image_id == wide_last);
    registry.Unregister(wide_last);
    CheckBoth(registry, old_cache, new_cache, wide);
    assert(new_cache.For(wide).image_id == wide_first);
    // Nine-page requests conservatively use the global generation.
    Query very_wide{MakeDesc(0x3000000000ULL, u32(PageSize * 9))};
    registry.Register(very_wide.desc.info);
    CheckBoth(registry, old_cache, new_cache, very_wide);
    const auto wide_saved = new_cache.For(very_wide);
    registry.Register(MakeDesc(0x4000000000ULL).info);
    assert(!ImageIdentity::CanReuseExact(wide_saved, very_wide.desc, registry.images,
                                        registry.Epoch(very_wide.desc)));

    // A bounded differential churn sequence, preserving production registration
    // order and invalidation. No mutating identity fields behind the registry.
    std::mt19937 random(0x42197);
    std::vector<Query> queries;
    std::vector<ImageId> churn_ids;
    for (u32 i = 0; i < 48; ++i) {
        queries.push_back({MakeDesc(0x5000000000ULL + u64(i) * 8 * PageSize,
            i % 3 == 0 ? u32(PageSize * 2) : 65536,
            i % 2 ? Binding::Texture : Binding::RenderTarget)});
        registry.Register(queries.back().desc.info);
        churn_ids.push_back(registry.Register(queries.back().desc.info));
    }
    for (u32 i = 0; i < 1200; ++i) {
        const size_t k = random() % queries.size();
        if (i % 7 == 0) {
            registry.Unregister(churn_ids[k]);
            auto info = queries[k].desc.info;
            if (i % 14 == 0) ++info.size.width;
            churn_ids[k] = registry.Register(info);
        }
        CheckBoth(registry, old_cache, new_cache, queries[k]);
    }
    std::fprintf(stderr, "PASS: %zu differential queries; exact identity/last match, eligibility, "
        "fallback, key+epoch collisions, layout, multi-page and SlotId reuse; stats=%d\n",
        checks, int(BbStats::Enabled()));
}

// These defaults are deliberately generic. Workload inputs, query ordering and
// reuse distances are supplied assumptions, not a reconstructed capture.
struct Config {
    u64 common = 4096, focus = 2048;
    double entries = 12, overlaps = 2, exact_pct = 90, aliased_pct = 25;
    u32 batches = 24, keys_per_kind = 16;
    std::string category = "storage", condition = "warm";
};

enum class Category { Color, Storage, DepthTarget, VideoOut, DepthTexture, Volume, Array, Row };
Category ParseCategory(std::string_view value) {
    if (value == "color") return Category::Color;
    if (value == "storage") return Category::Storage;
    if (value == "depth-target") return Category::DepthTarget;
    if (value == "video-out") return Category::VideoOut;
    if (value == "depth-texture") return Category::DepthTexture;
    if (value == "volume") return Category::Volume;
    if (value == "array") return Category::Array;
    if (value == "row") return Category::Row;
    throw std::string("unknown category");
}

Desc CategoryDesc(VAddr address, Category category) {
    auto desc = MakeDesc(address);
    auto& info = desc.info;
    switch (category) {
    case Category::Color: desc.type = Binding::RenderTarget; break;
    case Category::Storage: desc.type = Binding::Storage; break;
    case Category::DepthTarget:
        desc.type = Binding::DepthTarget;
        info.props.is_depth = 1;
        info.pixel_format = vk::Format::eD32Sfloat;
        break;
    case Category::VideoOut: desc.type = Binding::VideoOut; break;
    case Category::DepthTexture:
        info.props.is_depth = 1;
        info.pixel_format = vk::Format::eD32Sfloat;
        break;
    case Category::Volume:
        info.type = AmdGpu::ImageType::Color3D;
        info.props.is_volume = 1;
        info.size = {64, 64, 4};
        break;
    case Category::Array:
        // ImageInfo(AmdGpu::Image) normalizes an array through GetBaseType().
        // The array kind remains in the view. This is an already-eligible
        // control for the historical color guard, not a new cache category.
        info.type = AmdGpu::ImageType::Color2D;
        info.size = {64, 64, 1};
        info.resources.layers = 4;
        break;
    case Category::Row: info.size = {16384, 1, 1}; break;
    }
    info.pitch = info.size.width;
    info.mips_layout[0] = {info.guest_size / info.resources.layers,
                          info.pitch, info.size.height, 0};
    desc.view_info.type = category == Category::Array ? AmdGpu::ImageType::Color2DArray : info.type;
    desc.view_info.format = info.pixel_format;
    return desc;
}

enum class Kind { Common, Exact, Aliased, Fallback };
struct Specification {
    Kind kind;
    u32 entries, overlaps;
    auto operator<=>(const Specification&) const = default;
};
struct WorkQuery {
    Query query;
    bool focused = false;
    ImageId churn_id{};
};
struct Workload {
    Registry registry;
    std::vector<WorkQuery> queries;
    std::vector<size_t> order;
    u64 focus_entries = 0, focus_overlaps = 0, exact = 0, aliased = 0;
    u64 reference_checksum = 0, reference_fallbacks = 0;
    u64 input_digest = 0xcbf29ce484222325ULL;
};

// Nonperfect aliases keep the same byte range but a different coherent extent.
ImageInfo AliasInfo(ImageInfo info) {
    info.size.width /= 2;
    info.size.height *= 2;
    info.pitch = info.size.width;
    info.mips_layout[0].pitch = info.pitch;
    info.mips_layout[0].height = info.size.height;
    return info;
}

std::unique_ptr<Workload> MakeWorkload(const Config& config) {
    auto work = std::make_unique<Workload>();
    const auto category = ParseCategory(config.category);
    const bool fallback = config.condition == "fallback";
    const bool cold = config.condition == "cold";
    const bool collisions = config.condition == "collision";
    const u64 exact = fallback ? 0 : std::llround(config.focus * config.exact_pct / 100.0);
    const u64 aliased = fallback ? 0 : std::llround(config.focus * config.aliased_pct / 100.0);
    const u64 target_overlaps = std::llround(config.focus * config.overlaps);
    const u64 extra = target_overlaps - config.focus;
    const u64 extra_receivers = fallback ? config.focus : aliased;
    if ((extra_receivers == 0 && extra != 0) || (!fallback && extra < aliased)) {
        throw std::string("mean overlaps cannot be realized by this exact/aliased mixture");
    }
    std::map<Specification, std::vector<size_t>> pools;
    std::map<Specification, size_t> sequences;
    std::array<bool, CacheSize> used_buckets{};
    std::array<bool, EldenWorkload::ImageEpochs::Limit> used_epochs{};
    u64 next_page = 0x6000000000ULL / PageSize;
    u64 extra_index = 0;
    const u64 total = config.common + config.focus;
    for (u64 n = 0; n < total; ++n) {
        const bool focused = n >= config.common;
        Kind kind = Kind::Common;
        u32 overlaps = 1, entries = 1;
        if (focused) {
            const u64 m = n - config.common;
            kind = m < aliased ? Kind::Aliased : m < exact ? Kind::Exact : Kind::Fallback;
            entries = u32(std::llround((m + 1) * config.entries) -
                          std::llround(m * config.entries));
            if (fallback || m < aliased) {
                overlaps += u32(extra / extra_receivers + (extra_index < extra % extra_receivers));
                ++extra_index;
            }
        }
        if (entries < overlaps) throw std::string("entries must cover all overlaps");
        const Specification spec{kind, entries, overlaps};
        auto& pool = pools[spec];
        size_t query_index = 0;
        if ((cold && focused) || pool.size() < config.keys_per_kind) {
            const bool collision_partner = collisions && focused && pool.size() % 2 == 1;
            const size_t target_bucket = collision_partner
                ? ImageIdentity::Hash(work->queries[pool.back()].query.desc, false) % CacheSize : 0;
            Query query;
            bool found = false;
            // Address choices are synthetic. Pair collisions use the REAL hash;
            // all other working keys and regional epochs are disjoint. Trying
            // aligned offsets within a page avoids artificial epoch collisions.
            for (u64 attempts = 0; !found && attempts < (1u << 20); ++attempts, ++next_page) {
                if (next_page >= (u64{1} << Traits::AddressSpaceBits) / PageSize)
                    throw std::string("address space exhausted");
                if (used_epochs[next_page % used_epochs.size()]) continue;
                for (u64 offset = PageSize / 2; offset + 65536 <= PageSize; offset += 256) {
                    query = {CategoryDesc(next_page * PageSize + offset,
                                          focused ? category : Category::Color)};
                    if (!focused) query.desc.type = Binding::Texture;
                    const size_t bucket = ImageIdentity::Hash(query.desc, false) % CacheSize;
                    if (collision_partner ? bucket == target_bucket : !used_buckets[bucket]) {
                        used_buckets[bucket] = true;
                        used_epochs[next_page % used_epochs.size()] = true;
                        found = true;
                        break;
                    }
                }
            }
            if (!found) throw std::string("working set exceeds collision/epoch capacity");
            ImageId last{};
            for (u32 i = 0; i < overlaps; ++i) {
                auto info = query.desc.info;
                if (kind == Kind::Fallback || (i != 0 && i + 1 != overlaps)) info = AliasInfo(info);
                last = work->registry.Register(info);
            }
            for (u32 i = overlaps; i < entries; ++i) {
                auto filler = MakeDesc((query.desc.info.guest_address / PageSize) * PageSize +
                                      4096 * (i + 1), 2048).info;
                filler.size = {32, 16, 1};
                filler.pitch = 32;
                filler.mips_layout[0] = {2048, 32, 16, 0};
                work->registry.Register(filler);
            }
            if (focused && config.condition == "layout") {
                // This field is absent from both direct-mapped keys, and the
                // nonvolume perfect-match scan permits it. SameLayout still
                // fails, but the current selection-only cache may reuse it.
                query.desc.info.pitch += 16;
                query.desc.info.mips_layout[0].pitch += 16;
            }
            query_index = work->queries.size();
            work->queries.push_back({query, focused, last});
            pool.push_back(query_index);
            ImageIds ids;
            const auto actual = ImageLookup::Collect<Traits::PageBits, true>(query.desc.info,
                query.desc.view_info.type, false, work->registry.pages, work->registry.images, ids);
            assert(actual.page_entries == entries && ids.size() == overlaps);
            assert(bool(actual.exact) == (kind != Kind::Fallback));
            if (focused && config.condition == "layout" && actual.exact) {
                const auto memo = ImageIdentity::Remember(query.desc, false, actual.exact,
                    work->registry.Epoch(query.desc), -1, -1, true, ids.size() > 1);
                assert(ImageIdentity::KeyMatches(memo, query.desc, false));
                assert(!EldenPerf::SameLayout(work->registry.images[actual.exact].info, query.desc.info));
                assert(ImageIdentity::CanReuseExact(memo, query.desc, work->registry.images,
                    work->registry.Epoch(query.desc)) == !BaselineColorOnly);
            }
        } else {
            query_index = pool[sequences[spec]++ % pool.size()];
        }
        work->order.push_back(query_index);
        if (focused) {
            work->focus_entries += entries;
            work->focus_overlaps += overlaps;
            work->exact += kind != Kind::Fallback;
            work->aliased += kind == Kind::Aliased;
        }
    }
    // This order and reuse distance are assumptions, not inferred trace data.
    std::mt19937 random(0x19421);
    std::shuffle(work->order.begin(), work->order.end(), random);
    Cache first_cache, second_cache;
    std::vector<Outcome> references;
    for (const auto& q : work->queries) {
        references.push_back(FullCollect(work->registry, q.query));
        CheckBoth(work->registry, first_cache, second_cache, q.query);
        CheckBoth(work->registry, first_cache, second_cache, q.query);
    }
    for (const auto index : work->order) {
        const auto& q = work->queries[index].query;
        work->reference_checksum += references[index].Digest();
        work->reference_fallbacks += !references[index].exact;
        for (const u64 word : {u64(index), q.desc.info.guest_address,
             u64(q.desc.info.guest_size), u64(q.desc.info.pitch),
             ImageIdentity::Hash(q.desc, q.exact_fmt), u64(q.desc.info.props.is_volume)}) {
            work->input_digest = (work->input_digest ^ word) * 0x100000001b3ULL;
        }
    }
    return work;
}

double ClockMs(clockid_t clock) {
    timespec time{};
    if (clock_gettime(clock, &time) != 0) std::abort();
    return double(time.tv_sec) * 1000 + double(time.tv_nsec) / 1e6;
}
enum Counter : size_t {
    Hits, Misses, Aliases, TargetAliases, Samples, SampleEntries, SampleOverlaps,
    Extended, ExtTexture, ExtStorage, ExtTarget, ExtDepth, ExtVideo, CounterCount
};
using Counters = std::array<u64, CounterCount>;
Counters ReadCounters() {
    return {BbStats::find_image_hits.load(), BbStats::find_image_misses.load(),
        BbStats::find_image_alias_hits.load(), BbStats::find_image_target_alias_hits.load(),
        BbStats::find_image_region_samples.load(), BbStats::find_image_region_entries.load(),
        BbStats::find_image_region_overlaps.load(), BbStats::find_image_extended_hits.load(),
        BbStats::find_image_extended_texture_hits.load(), BbStats::find_image_extended_storage_hits.load(),
        BbStats::find_image_extended_render_target_hits.load(), BbStats::find_image_extended_depth_target_hits.load(),
        BbStats::find_image_extended_video_out_hits.load()};
}
struct BatchResult {
    u64 checksum = 0, fallbacks = 0, hits = 0, misses = 0, aliases = 0, extended = 0;
    u64 scan_entries = 0, scan_overlaps = 0;
};

void Prime(Cache& cache, Workload& work, bool common_only) {
    for (const auto index : work.order) {
        const auto& q = work.queries[index];
        if (!common_only || !q.focused) Lookup(cache, work.registry, q.query);
    }
    cache.sample_sequence = 0;
}

// Auditing runs separately, without timing. The measured loop adds only the
// common checksum/fallback sinks; no per-candidate counters or timer are added.
// Churn unregisters/re-registers the last relevant image, preserving SlotId and
// candidate order. Its real registry work is intentionally inside that control.
template <bool Churn, bool Audit>
BatchResult ExecuteBatch(Cache& cache, Workload& work) {
    BatchResult out;
    for (const auto index : work.order) {
        auto& q = work.queries[index];
        if constexpr (Churn) {
            if (q.focused) {
                const auto id = q.churn_id;
                const auto info = work.registry.images[id].info;
                work.registry.Unregister(id);
                q.churn_id = work.registry.Register(info);
                assert(q.churn_id == id);
            }
        }
        const auto result = Lookup(cache, work.registry, q.query);
        out.checksum += result.Digest();
        out.fallbacks += !result.exact;
        if constexpr (Audit) {
            out.hits += result.hit;
            out.misses += !result.hit;
            if (result.hit) {
                out.aliases += cache.For(q.query).aliased_exact;
                out.extended += !BaselineColorOnly && !EldenImageCache::IsExactColorLookup(q.query.desc);
            } else {
                ImageIds ids;
                const auto full = ImageLookup::Collect<Traits::PageBits, true>(q.query.desc.info,
                    q.query.desc.view_info.type, q.query.exact_fmt,
                    work.registry.pages, work.registry.images, ids);
                const auto reference = CollectedOutcome(full.exact, ids);
                assert(reference.exact == result.exact && reference.Digest() == result.Digest());
                out.scan_entries += full.page_entries;
                out.scan_overlaps += ids.size();
            }
        }
    }
    return out;
}

template <bool Audit>
BatchResult DispatchBatch(Cache& cache, Workload& work, bool churn) {
    return churn ? ExecuteBatch<true, Audit>(cache, work) : ExecuteBatch<false, Audit>(cache, work);
}

void PrintSamples(const char* name, const std::vector<double>& values) {
    std::printf(",\"%s\":[", name);
    for (size_t i = 0; i < values.size(); ++i) std::printf("%s%.9f", i ? "," : "", values[i]);
    std::printf("]");
}

void Benchmark(const Config& config) {
    auto work = MakeWorkload(config);
    const bool cold = config.condition == "cold", churn = config.condition == "churn";
    Cache audit_cache;
    Prime(audit_cache, *work, cold);
    const auto audit = DispatchBatch<true>(audit_cache, *work, churn);
    assert(audit.checksum == work->reference_checksum && audit.fallbacks == work->reference_fallbacks);
    assert(audit.hits + audit.misses == config.common + config.focus);
    if (cold || churn) assert(audit.misses == config.focus);
    if (config.condition == "warm" || config.condition == "fallback" || config.condition == "layout") {
        const bool scope = !BaselineColorOnly || config.category == "color" || config.category == "array";
        const bool reusable = scope && (!BaselineColorOnly || config.condition != "layout");
        assert(audit.misses == config.focus - (reusable ? work->exact : 0));
    }
    Cache cache;
    Prime(cache, *work, cold);
    std::vector<double> cpu, wall;
    cpu.reserve(config.batches);
    wall.reserve(config.batches);
    Counters counters{};
    u64 checksum = 0, fallbacks = 0;
    for (u32 batch = 0; batch < config.batches; ++batch) {
        if (cold) {
            // Unique focused queries per batch, reset/priming OUTSIDE timing.
            // This is a cold identity-cache control, not cold physical memory.
            *cache.entries = {};
            Prime(cache, *work, true);
        }
        const auto before = ReadCounters();
        const double wall_begin = ClockMs(CLOCK_MONOTONIC);
        const double cpu_begin = ClockMs(CLOCK_PROCESS_CPUTIME_ID);
        const auto result = DispatchBatch<false>(cache, *work, churn);
        cpu.push_back(ClockMs(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin);
        wall.push_back(ClockMs(CLOCK_MONOTONIC) - wall_begin);
        const auto after = ReadCounters();
        for (size_t i = 0; i < counters.size(); ++i) counters[i] += after[i] - before[i];
        assert(result.checksum == work->reference_checksum && result.fallbacks == work->reference_fallbacks);
        checksum += result.checksum;
        fallbacks += result.fallbacks;
    }
    assert(counters[Hits] == audit.hits * config.batches);
    assert(counters[Misses] == audit.misses * config.batches);
    assert(counters[Aliases] == (BbStats::Enabled() ? audit.aliases * config.batches : 0));
    assert(counters[Extended] == (BbStats::Enabled() ? audit.extended * config.batches : 0));
    assert(counters[Extended] == counters[ExtTexture] + counters[ExtStorage] +
        counters[ExtTarget] + counters[ExtDepth] + counters[ExtVideo]);
    const double cpu_total = std::accumulate(cpu.begin(), cpu.end(), 0.0);
    const double wall_total = std::accumulate(wall.begin(), wall.end(), 0.0);
    std::printf("{\"kind\":\"trial\",\"policy\":\"%s\",\"category\":\"%s\",\"condition\":\"%s\","
        "\"stats\":%s,\"common_queries_per_batch\":%llu,\"focus_queries_per_batch\":%llu,"
        "\"batches\":%u,\"keys_per_kind_assumption\":%u,\"working_keys\":%zu,\"registered_images\":%zu,"
        "\"image_stride\":%zu,\"image_info_bytes\":%zu,\"entry_bytes\":%zu,\"cache_entries\":%zu,"
        "\"focus_page_entries_per_batch\":%llu,\"focus_overlaps_per_batch\":%llu,"
        "\"focus_exact_per_batch\":%llu,\"focus_aliased_exact_per_batch\":%llu,"
        "\"audited_scan_entries_per_batch\":%llu,\"audited_scan_overlaps_per_batch\":%llu,"
        "\"cpu_total_ms\":%.9f,\"wall_total_ms\":%.9f,\"cpu_ms_per_batch\":%.9f,\"wall_ms_per_batch\":%.9f,"
        "\"hits\":%llu,\"misses\":%llu,\"alias_hits\":%llu,\"target_alias_hits\":%llu,"
        "\"region_samples\":%llu,\"sampled_entries\":%llu,\"sampled_overlaps\":%llu,"
        "\"extended_hits\":%llu,\"extended_texture_hits\":%llu,\"extended_storage_hits\":%llu,"
        "\"extended_target_hits\":%llu,\"extended_depth_hits\":%llu,\"extended_video_hits\":%llu,"
        "\"fallbacks\":%llu,\"checksum\":%llu,\"input_digest\":%llu",
        PolicyName, config.category.c_str(), config.condition.c_str(), BbStats::Enabled() ? "true" : "false",
        (unsigned long long)config.common, (unsigned long long)config.focus, config.batches,
        config.keys_per_kind, work->queries.size(), work->registry.images.size(),
        sizeof(LookupImage), sizeof(ImageInfo), sizeof(Entry), CacheSize,
        (unsigned long long)work->focus_entries, (unsigned long long)work->focus_overlaps,
        (unsigned long long)work->exact, (unsigned long long)work->aliased,
        (unsigned long long)audit.scan_entries, (unsigned long long)audit.scan_overlaps,
        cpu_total, wall_total, cpu_total / config.batches, wall_total / config.batches,
        (unsigned long long)counters[Hits], (unsigned long long)counters[Misses],
        (unsigned long long)counters[Aliases], (unsigned long long)counters[TargetAliases],
        (unsigned long long)counters[Samples], (unsigned long long)counters[SampleEntries],
        (unsigned long long)counters[SampleOverlaps], (unsigned long long)counters[Extended],
        (unsigned long long)counters[ExtTexture], (unsigned long long)counters[ExtStorage],
        (unsigned long long)counters[ExtTarget], (unsigned long long)counters[ExtDepth],
        (unsigned long long)counters[ExtVideo], (unsigned long long)fallbacks,
        (unsigned long long)checksum, (unsigned long long)work->input_digest);
    PrintSamples("cpu_batch_ms", cpu);
    PrintSamples("wall_batch_ms", wall);
    std::puts("}");
    std::fprintf(stderr, "MODEL: type-specific assumed reuse/order; common color hits plus focused queries. "
        "Cold uses unique focused keys and untimed per-batch reset/priming. Churn includes registry updates. "
        "Process CPU/wall covers the lookup fragment and common checksum sinks, not renderer/game frames. "
        "No Vulkan, resolve, create, refresh or metadata work is simulated. No frame/op p99 is estimated.\n");
}

double Number(const char* value) {
    errno = 0;
    char* end = nullptr;
    const double number = std::strtod(value, &end);
    if (errno || end == value || *end || !std::isfinite(number)) throw std::string("invalid numeric argument");
    return number;
}
u64 Integer(const char* value, u64 limit) {
    const double number = Number(value);
    if (number < 0 || number > double(limit) || std::floor(number) != number)
        throw std::string("integer argument out of range");
    return u64(number);
}

int main(int argc, char** argv) {
    try {
        Config config;
        bool benchmark = false;
        for (int arg = 1; arg < argc; ++arg) {
            const std::string_view option = argv[arg];
            if (option == "--help") {
                std::puts("No arguments: correctness only. --benchmark adds one JSONL CPU/wall trial.\n"
                    "--common N --focus N --entries N --overlaps N --exact-pct P --aliased-exact-pct P\n"
                    "--batches N --keys-per-kind N --category color|storage|depth-target|video-out|depth-texture|volume|array|row\n"
                    "--condition warm|cold|collision|churn|fallback|layout; BB_FRAME_STATS=1 includes diagnostics.\n"
                    "Exact and aliased percentages use focused queries as denominator. Interleaving, repetition,\n"
                    "category and cache geometry are explicit assumptions. Cold uses unique focused keys per\n"
                    "batch with untimed cache reset/priming; it does not flush physical memory.\n"
                    "Historical comparisons require the actual historical header overlay and\n"
                    "-DIMAGE_IDENTITY_BASELINE_39; the macro alone does NOT replace the helper.");
                return 0;
            }
            if (option == "--benchmark") { benchmark = true; continue; }
            if (arg + 1 == argc) throw std::string("missing option value");
            const char* value = argv[++arg];
            if (option == "--common") config.common = Integer(value, 1000000);
            else if (option == "--focus") config.focus = Integer(value, 1000000);
            else if (option == "--entries") config.entries = Number(value);
            else if (option == "--overlaps") config.overlaps = Number(value);
            else if (option == "--exact-pct") config.exact_pct = Number(value);
            else if (option == "--aliased-exact-pct") config.aliased_pct = Number(value);
            else if (option == "--batches") config.batches = u32(Integer(value, 4096));
            else if (option == "--keys-per-kind") config.keys_per_kind = u32(Integer(value, 32));
            else if (option == "--category") config.category = value;
            else if (option == "--condition") config.condition = value;
            else throw std::string("unknown option: ") + std::string(option);
        }
        if (!config.focus || config.common + config.focus > 1000000 || !config.batches ||
            !config.keys_per_kind || config.entries < 1 || config.entries > 64 ||
            config.overlaps < 1 || config.overlaps > config.entries ||
            config.exact_pct < 0 || config.exact_pct > 100 || config.aliased_pct < 0 ||
            config.aliased_pct > config.exact_pct ||
            (config.condition == "cold" && config.focus + config.keys_per_kind > CacheSize) ||
            (config.condition == "collision" && config.keys_per_kind % 2 != 0) ||
            (config.condition != "warm" && config.condition != "cold" && config.condition != "churn" &&
             config.condition != "collision" && config.condition != "fallback" && config.condition != "layout")) {
            throw std::string("inconsistent workload or options out of range");
        }
        const auto category = ParseCategory(config.category);
        if (config.condition == "layout" && category == Category::Volume)
            throw std::string("nonvolume layout control required");
        Correctness();
        if (benchmark) Benchmark(config);
        return 0;
    } catch (const std::string& message) {
        std::fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }
}
