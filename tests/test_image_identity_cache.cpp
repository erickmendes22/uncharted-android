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
    info.size = {256, 256, 1};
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

enum class Policy { UniqueOnly, AliasedExact };
struct Cache {
    std::unique_ptr<std::array<Entry, CacheSize>> entries =
        std::make_unique<std::array<Entry, CacheSize>>();
    u64 sample_sequence = 0;
    Entry& For(const Query& query) {
        return (*entries)[ImageIdentity::Hash(query.desc, query.exact_fmt) % CacheSize];
    }
};

// The only policy difference is the former uniqueness restriction. Both sides
// call real key/layout/liveness/epoch helpers and the same production collector.
// The legacy side gets no new alias-hit atomics; all existing diagnostics stay.
template <Policy policy>
Outcome Lookup(Cache& cache, Registry& registry, const Query& query) {
    auto& entry = cache.For(query);
    const bool key_matches = ImageIdentity::KeyMatches(entry, query.desc, query.exact_fmt);
    const u64 epoch = key_matches ? registry.Epoch(query.desc) : registry.generation;
    bool reuse = false;
    if (key_matches) {
        if constexpr (policy == Policy::UniqueOnly) {
            reuse = !entry.aliased_exact &&
                ImageIdentity::CanReuseExact(entry, query.desc, registry.images, epoch);
        } else {
            reuse = ImageIdentity::CanReuseExact(entry, query.desc, registry.images, epoch);
        }
    }
    if (reuse) {
        BbStats::find_image_hits.fetch_add(1, std::memory_order_relaxed);
        if (query.desc.type == Binding::RenderTarget && BbStats::Enabled()) {
            BbStats::find_image_target_hits.fetch_add(1, std::memory_order_relaxed);
        }
        if constexpr (policy == Policy::AliasedExact) {
            if (entry.aliased_exact && BbStats::Enabled()) {
                BbStats::find_image_alias_hits.fetch_add(1, std::memory_order_relaxed);
                if (query.desc.type == Binding::RenderTarget) {
                    BbStats::find_image_target_alias_hits.fetch_add(1, std::memory_order_relaxed);
                }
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
void CheckBoth(Registry& registry, Cache& old_cache, Cache& new_cache, const Query& query) {
    ImageIds reference_ids;
    const auto reference = FullCollect(registry, query, &reference_ids);
    const auto old = Lookup<Policy::UniqueOnly>(old_cache, registry, query);
    const auto now = Lookup<Policy::AliasedExact>(new_cache, registry, query);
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
    assert(Lookup<Policy::UniqueOnly>(old_cache, registry, query).hit);
    assert(Lookup<Policy::AliasedExact>(new_cache, registry, query).hit);

    // Persistent aliases and multiple exact matches: the LAST one must win.
    auto overlap = query.desc.info;
    overlap.size.width += 1;
    const auto partial = registry.Register(overlap);
    const auto last = registry.Register(query.desc.info);
    for (int i = 0; i < 8; ++i) CheckBoth(registry, old_cache, new_cache, query);
    assert(new_cache.For(query).image_id == last);
    assert(!Lookup<Policy::UniqueOnly>(old_cache, registry, query).hit);
    assert(Lookup<Policy::AliasedExact>(new_cache, registry, query).hit);
    const auto alias_before = BbStats::find_image_alias_hits.load();
    const auto rt_before = BbStats::find_image_target_alias_hits.load();
    Lookup<Policy::AliasedExact>(new_cache, registry, query);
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
    // Layout is not part of the direct-mapped key, but MUST reject identity reuse.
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
        assert(!ImageIdentity::CanReuseExact(remembered, changed.desc, registry.images, registry.Epoch(changed.desc)));
        CheckBoth(registry, old_cache, new_cache, changed);
        CheckBoth(registry, old_cache, new_cache, query);
    }

    // RT and sampled color are eligible. Storage/depth/videoout/volume/array,
    // stencil and one-row aliases must still scan on every query.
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
        const auto r = Lookup<Policy::AliasedExact>(new_cache, registry, q);
        assert(r.hit == (mode < 2));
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

struct Config {
    u64 total = 10000, old_hits = 5000, misses = 5000;
    double entries = 12, overlaps = 3, exact_pct = 90, aliased_pct = 60;
    double eligible_pct = 50, target_pct = 50;
    u32 frames = 24, repeats = 4, keys_per_kind = 16, pages = 1;
    std::string condition = "all";
};
enum class Kind { OldHit, EligibleAlias, IneligibleAlias, IneligibleExact, Fallback };
struct Specification {
    Kind kind;
    u32 entries, overlaps;
    Binding binding;
    auto operator<=>(const Specification&) const = default;
};
struct Workload {
    Registry registry;
    std::vector<Query> queries;
    std::vector<size_t> order;
    u64 miss_entries = 0, miss_overlaps = 0, exact = 0, aliased = 0, eligible_aliases = 0;
};

std::unique_ptr<Workload> MakeWorkload(const Config& config) {
    auto work = std::make_unique<Workload>();
    const u64 exact = std::llround(config.misses * config.exact_pct / 100.0);
    const u64 aliased = std::llround(config.misses * config.aliased_pct / 100.0);
    const u64 eligible = std::llround(aliased * config.eligible_pct / 100.0);
    const u64 target_overlaps = std::llround(config.misses * config.overlaps);
    const u64 extra = target_overlaps - config.misses;
    if ((aliased == 0 && extra != 0) || (aliased && extra < aliased)) {
        throw std::string("mean overlaps cannot be realized by this unique/aliased mixture");
    }
    std::map<Specification, std::vector<size_t>> pools;
    std::map<Specification, size_t> sequences;
    std::array<bool, CacheSize> used_buckets{};
    u64 next_page = 0x6000000000ULL / PageSize;
    u64 miss_index = 0, alias_index = 0;
    for (u64 n = 0; n < config.total; ++n) {
        Kind kind = Kind::OldHit;
        u32 overlaps = 1;
        u32 entries = u32(std::floor(config.entries));
        if (n >= config.old_hits) {
            const u64 m = n - config.old_hits;
            kind = m < eligible ? Kind::EligibleAlias : m < aliased ? Kind::IneligibleAlias :
                   m < exact ? Kind::IneligibleExact : Kind::Fallback;
            entries = u32(std::llround((miss_index + 1) * config.entries) -
                          std::llround(miss_index * config.entries));
            ++miss_index;
            if (m < aliased) {
                overlaps += u32(extra / aliased + (alias_index < extra % aliased));
                ++alias_index;
            }
        }
        // Entries count every page-table visit, including duplicate IDs across
        // pages. Never interpret an observed total as a per-page density.
        if (entries < overlaps * config.pages) {
            throw std::string("entries must cover all repeated multi-page overlaps");
        }
        const bool color = kind == Kind::OldHit || kind == Kind::EligibleAlias || kind == Kind::Fallback;
        const bool target = (n * 37 % 10000) < u64(std::llround(config.target_pct * 100));
        const Binding binding = color ? (target ? Binding::RenderTarget : Binding::Texture) :
            (n % 3 == 0 ? Binding::Storage : n % 3 == 1 ? Binding::DepthTarget : Binding::VideoOut);
        const Specification spec{kind, entries, overlaps, binding};
        auto& pool = pools[spec];
        size_t query_index = 0;
        if (pool.size() < config.keys_per_kind) {
            Query query;
            for (;;) {
                const u64 base = next_page * PageSize;
                next_page += config.pages + 1;
                query = {MakeDesc(base + PageSize / 2,
                    config.pages == 1 ? 65536 : u32(PageSize * (config.pages - 1)), binding)};
                if (binding == Binding::DepthTarget) query.desc.info.props.is_depth = 1;
                const size_t bucket = ImageIdentity::Hash(query.desc, false) % CacheSize;
                if (!used_buckets[bucket]) { used_buckets[bucket] = true; break; }
                if (next_page >= (u64{1} << 40) / PageSize) throw std::string("address space exhausted");
            }
            for (u32 i = 0; i < overlaps; ++i) {
                auto info = query.desc.info;
                // Include nonperfect aliases between exact candidates. Last
                // perfect match order is verified, not assumed interchangeable.
                if (kind == Kind::Fallback || (i != 0 && i + 1 != overlaps)) ++info.size.width;
                work->registry.Register(info);
            }
            for (u32 i = overlaps * config.pages; i < entries; ++i) {
                auto filler = MakeDesc((query.desc.info.guest_address / PageSize) * PageSize +
                                      4096 * (i + 1), 2048).info;
                work->registry.Register(filler);
            }
            query_index = work->queries.size();
            work->queries.push_back(query);
            pool.push_back(query_index);
            ImageIds ids;
            const auto actual = ImageLookup::Collect<Traits::PageBits, true>(query.desc.info,
                query.desc.view_info.type, false, work->registry.pages, work->registry.images, ids);
            assert(actual.page_entries == entries && ids.size() == overlaps);
            assert(bool(actual.exact) == (kind != Kind::Fallback));
        } else {
            query_index = pool[sequences[spec]++ % pool.size()];
        }
        work->order.push_back(query_index);
        if (kind != Kind::OldHit) {
            work->miss_entries += entries;
            work->miss_overlaps += overlaps;
            work->exact += kind != Kind::Fallback;
            work->aliased += kind == Kind::EligibleAlias || kind == Kind::IneligibleAlias;
            work->eligible_aliases += kind == Kind::EligibleAlias;
        }
    }
    // A fixed seed is repeatable, but real interleaving/reuse/type mix are not
    // present in aggregate logs. Collision-free working keys are an assumption;
    // cold and total epoch-churn controls demonstrate its optimistic limits.
    std::mt19937 random(0x19421);
    std::shuffle(work->order.begin(), work->order.end(), random);
    Cache old_cache, new_cache;
    for (const auto& query : work->queries) CheckBoth(work->registry, old_cache, new_cache, query);
    for (const auto& query : work->queries) CheckBoth(work->registry, old_cache, new_cache, query);
    return work;
}

double ClockMs(clockid_t clock) {
    timespec time{};
    if (clock_gettime(clock, &time) != 0) std::abort();
    return double(time.tv_sec) * 1000 + double(time.tv_nsec) / 1e6;
}
double Percentile(std::vector<double> samples, double p) {
    std::sort(samples.begin(), samples.end());
    const size_t index = size_t(std::ceil(p * samples.size())) - 1;
    return samples[std::min(index, samples.size() - 1)];
}
struct Counters { u64 hits, misses, aliases, target_aliases, samples; };
Counters ReadCounters() {
    return {BbStats::find_image_hits.load(), BbStats::find_image_misses.load(),
        BbStats::find_image_alias_hits.load(), BbStats::find_image_target_alias_hits.load(),
        BbStats::find_image_region_samples.load()};
}
struct Trial { u64 checksum; double cpu_ms; };

template <Policy policy>
Trial Run(Workload& work, const Config& config, std::string_view condition, u32 pair, u32 slot) {
    Cache cache;
    // Both policies receive the same untimed priming queries. Controls below
    // then invalidate each queried entry/region BEFORE every measured lookup.
    for (const auto index : work.order) Lookup<policy>(cache, work.registry, work.queries[index]);
    cache.sample_sequence = 0;
    const auto before = ReadCounters();
    std::vector<double> cpu, wall;
    cpu.reserve(config.frames);
    wall.reserve(config.frames);
    u64 checksum = 0, fallbacks = 0;
    for (u32 frame = 0; frame < config.frames; ++frame) {
        const double wall_begin = ClockMs(CLOCK_MONOTONIC);
        const double cpu_begin = ClockMs(CLOCK_PROCESS_CPUTIME_ID);
        for (const auto index : work.order) {
            const auto& query = work.queries[index];
            if (condition == "cold") cache.For(query) = Entry{};
            if (condition == "churn") work.registry.Change(query.desc.info);
            const auto result = Lookup<policy>(cache, work.registry, query);
            checksum += result.Digest();
            fallbacks += !result.exact;
        }
        cpu.push_back(ClockMs(CLOCK_PROCESS_CPUTIME_ID) - cpu_begin);
        wall.push_back(ClockMs(CLOCK_MONOTONIC) - wall_begin);
    }
    const auto after = ReadCounters();
    const double cpu_total = std::accumulate(cpu.begin(), cpu.end(), 0.0);
    assert(after.hits + after.misses - before.hits - before.misses == config.total * config.frames);
    const u64 expected_misses = condition == "warm"
        ? (policy == Policy::UniqueOnly ? config.misses : config.misses - work.eligible_aliases)
        : config.total;
    assert(after.misses - before.misses == expected_misses * config.frames);
    if constexpr (policy == Policy::AliasedExact) {
        assert(after.aliases - before.aliases ==
            (BbStats::Enabled() && condition == "warm" ? work.eligible_aliases * config.frames : 0));
    } else {
        assert(after.aliases == before.aliases && after.target_aliases == before.target_aliases);
    }
    std::printf("{\"kind\":\"trial\",\"condition\":\"%.*s\",\"policy\":\"%s\","
        "\"pair\":%u,\"slot\":%u,\"frames\":%u,\"cpu_ms_per_batch\":%.9f,"
        "\"cpu_p99_batch_ms\":%.9f,\"wall_p99_batch_ms\":%.9f,"
        "\"hits\":%llu,\"misses\":%llu,\"alias_hits\":%llu,\"target_alias_hits\":%llu,"
        "\"region_samples\":%llu,\"fallbacks\":%llu,\"checksum\":%llu}\n",
        int(condition.size()), condition.data(), policy == Policy::UniqueOnly ? "old_unique" : "new_exact",
        pair, slot, config.frames, cpu_total / config.frames, Percentile(cpu, 0.99), Percentile(wall, 0.99),
        (unsigned long long)(after.hits - before.hits), (unsigned long long)(after.misses - before.misses),
        (unsigned long long)(after.aliases - before.aliases),
        (unsigned long long)(after.target_aliases - before.target_aliases),
        (unsigned long long)(after.samples - before.samples), (unsigned long long)fallbacks,
        (unsigned long long)checksum);
    return {checksum, cpu_total / config.frames};
}

void Benchmark(const Config& config) {
    auto work = MakeWorkload(config);
    std::printf("{\"kind\":\"config\",\"total\":%llu,\"old_hits\":%llu,\"misses\":%llu,"
        "\"entries_per_old_miss\":%.9f,\"overlaps_per_old_miss\":%.9f,"
        "\"exact_old_misses\":%llu,\"aliased_exact_old_misses\":%llu,\"eligible_aliases\":%llu,"
        "\"eligible_alias_pct_assumption\":%.4f,\"target_pct_assumption\":%.4f,"
        "\"pages_assumption\":%u,\"working_keys\":%zu,\"image_stride\":%zu,\"stats\":%s,"
        "\"frames\":%u,\"abba_pairs\":%u}\n",
        (unsigned long long)config.total, (unsigned long long)config.old_hits,
        (unsigned long long)config.misses, double(work->miss_entries) / config.misses,
        double(work->miss_overlaps) / config.misses, (unsigned long long)work->exact,
        (unsigned long long)work->aliased, (unsigned long long)work->eligible_aliases,
        config.eligible_pct, config.target_pct, config.pages, work->queries.size(), sizeof(LookupImage),
        BbStats::Enabled() ? "true" : "false", config.frames, config.repeats);
    std::fprintf(stderr, "MODEL: collision-free working keys, seeded interleaving, assumed type mix; "
        "unexplained unique-exact old misses use ineligible bindings. Entries are total page visits. "
        "Cold=clear before each lookup; churn=epoch change before each lookup. Process CPU batch timing; "
        "p99 from %u batches is not game-frame p99. No Vulkan, resolve, create or refresh costs.\n", config.frames);
    for (const std::string_view condition : {"warm", "cold", "churn"}) {
        if (config.condition != "all" && config.condition != condition) continue;
        for (u32 pair = 0; pair < config.repeats; ++pair) {
            const auto a1 = Run<Policy::UniqueOnly>(*work, config, condition, pair, 0);
            const auto b1 = Run<Policy::AliasedExact>(*work, config, condition, pair, 1);
            const auto b2 = Run<Policy::AliasedExact>(*work, config, condition, pair, 2);
            const auto a2 = Run<Policy::UniqueOnly>(*work, config, condition, pair, 3);
            assert(a1.checksum == b1.checksum && a1.checksum == b2.checksum && a1.checksum == a2.checksum);
            std::printf("{\"kind\":\"pair\",\"condition\":\"%.*s\",\"pair\":%u,"
                "\"old_cpu_ms_per_batch\":%.9f,\"new_cpu_ms_per_batch\":%.9f,\"delta_pct\":%.6f}\n",
                int(condition.size()), condition.data(), pair, (a1.cpu_ms + a2.cpu_ms) / 2,
                (b1.cpu_ms + b2.cpu_ms) / 2,
                100 * ((b1.cpu_ms + b2.cpu_ms) / (a1.cpu_ms + a2.cpu_ms) - 1));
        }
    }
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
                std::puts("No arguments: correctness only. --benchmark adds JSONL CPU measurements.\n"
                    "--total N --old-hits N --misses N --entries N --overlaps N\n"
                    "--exact-pct P --aliased-exact-pct P --eligible-alias-pct P --target-pct P\n"
                    "--frames N --repeats N (ABBA pairs) --keys-per-kind N --pages N\n"
                    "--condition warm|cold|churn|all; set BB_FRAME_STATS=1 to include diagnostics.\n"
                    "Percentages exact/aliased are fractions of OLD misses; eligible is a fraction\n"
                    "of aliased exact misses. These are assumptions, not inferred trace eligibility.");
                return 0;
            }
            if (option == "--benchmark") { benchmark = true; continue; }
            if (arg + 1 == argc) throw std::string("missing option value");
            const char* value = argv[++arg];
            if (option == "--total") config.total = Integer(value, 1000000);
            else if (option == "--old-hits") config.old_hits = Integer(value, 1000000);
            else if (option == "--misses") config.misses = Integer(value, 1000000);
            else if (option == "--entries") config.entries = Number(value);
            else if (option == "--overlaps") config.overlaps = Number(value);
            else if (option == "--exact-pct") config.exact_pct = Number(value);
            else if (option == "--aliased-exact-pct") config.aliased_pct = Number(value);
            else if (option == "--eligible-alias-pct") config.eligible_pct = Number(value);
            else if (option == "--target-pct") config.target_pct = Number(value);
            else if (option == "--frames") config.frames = u32(Integer(value, 4096));
            else if (option == "--repeats") config.repeats = u32(Integer(value, 16));
            else if (option == "--keys-per-kind") config.keys_per_kind = u32(Integer(value, 32));
            else if (option == "--pages") config.pages = u32(Integer(value, 4));
            else if (option == "--condition") config.condition = value;
            else throw std::string("unknown option: ") + std::string(option);
        }
        if (!config.total || !config.misses || config.old_hits + config.misses != config.total ||
            !config.frames || !config.repeats || !config.keys_per_kind || !config.pages ||
            config.entries < 1 || config.entries > 64 || config.overlaps < 1 ||
            config.overlaps > config.entries || config.exact_pct < 0 || config.exact_pct > 100 ||
            config.aliased_pct < 0 || config.aliased_pct > config.exact_pct ||
            config.eligible_pct < 0 || config.eligible_pct > 100 ||
            config.target_pct < 0 || config.target_pct > 100 ||
            (config.condition != "all" && config.condition != "warm" &&
             config.condition != "cold" && config.condition != "churn")) {
            throw std::string("inconsistent workload or options out of range");
        }
        Correctness();
        if (benchmark) Benchmark(config);
        return 0;
    } catch (const std::string& message) {
        std::fprintf(stderr, "error: %s\n", message.c_str());
        return 2;
    }
}
