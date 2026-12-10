// SPDX-License-Identifier: GPL-2.0-or-later
// Correctness gate for exact-image identity reuse across descriptor categories.
// The real key, guards, epochs, registry containers and collector are exercised.
// No Vulkan image/content, metadata update or barrier execution is simulated.
#include "video_core/renderer_vulkan/vk_scheduler.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#include "video_core/texture_cache/texture_cache.h"
#pragma GCC diagnostic pop
#include "video_core/texture_cache/image_lookup.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <utility>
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

// Preserve the production Image offsets/stride without constructing GPU-owning
// fields. The helpers only access flags, immutable bounds and real ImageInfo.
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
static_assert(offsetof(LookupImage, flags) == 0);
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
        Change(image.info);
        image.flags &= ~ImageFlagBits::Registered;
        for (u64 page = image.guest_begin >> Traits::PageBits;
             page <= (image.guest_end - 1) >> Traits::PageBits; ++page) {
            auto* ids = pages.find(page);
            assert(ids);
            const auto it = std::ranges::find(*ids, id);
            assert(it != ids->end());
            ids->erase(it);
        }
        if (erase) images.erase(id);
    }
};

Desc MakeDesc(VAddr address, Binding binding = Binding::Texture) {
    Desc desc{};
    auto& info = desc.info;
    info.guest_address = address;
    info.guest_size = 128 * 128 * 4;
    info.size = {128, 128, 1};
    info.type = AmdGpu::ImageType::Color2D;
    info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    info.num_bits = 32;
    info.pitch = info.size.width;
    info.mips_layout = {};
    info.mips_layout[0] = {info.guest_size, info.pitch, info.size.height, 0};
    desc.type = binding;
    return desc;
}

struct Query {
    Desc desc;
    bool exact_fmt = false;
};
struct Outcome {
    ImageId exact{};
    ImageIds candidates;
    bool hit = false;
};

// Original ordered region walk, followed by the real perfect-match predicate.
// Unlike the optimized collector, this always uses temporary Picked marks and
// a separate cleanup list. It preserves pre-existing marks and last exact ID.
Outcome Reference(Registry& registry, const Query& query) {
    const auto& info = query.desc.info;
    Outcome out;
    ImageIds picked;
    for (u64 page = info.guest_address >> Traits::PageBits;
         page <= (info.guest_address + info.guest_size - 1) >> Traits::PageBits; ++page) {
        const auto* ids = registry.pages.find(page);
        if (!ids) continue;
        for (const auto id : *ids) {
            auto& image = registry.images[id];
            if (image.flags & ImageFlagBits::Picked) continue;
            if (image.info.guest_address >= info.guest_address + info.guest_size ||
                info.guest_address >= image.info.guest_address + image.info.guest_size) continue;
            image.flags |= ImageFlagBits::Picked;
            picked.push_back(id);
            out.candidates.push_back(id);
        }
    }
    for (const auto id : picked) registry.images[id].flags &= ~ImageFlagBits::Picked;
    for (const auto id : out.candidates) {
        if (ImageLookup::IsPerfectMatch(registry.images[id].info, info,
                                       query.desc.view_info.type, query.exact_fmt)) {
            out.exact = id;
        }
    }
    return out;
}

bool Reusable(const Entry& entry, const Query& query, const Registry& registry) {
    return ImageIdentity::KeyMatches(entry, query.desc, query.exact_fmt) &&
           ImageIdentity::CanReuseExact(entry, query.desc, registry.images,
                                        registry.Epoch(query.desc));
}

Outcome Lookup(Entry& entry, Registry& registry, const Query& query) {
    if (Reusable(entry, query, registry)) {
        return {.exact = entry.image_id, .candidates = {}, .hit = true};
    }
    Outcome out;
    const auto scan = ImageLookup::Collect<Traits::PageBits>(
        query.desc.info, query.desc.view_info.type, query.exact_fmt,
        registry.pages, registry.images, out.candidates);
    out.exact = scan.exact;
    entry = ImageIdentity::Remember(query.desc, query.exact_fmt, out.exact,
        registry.Epoch(query.desc), -1, -1, bool(out.exact),
        bool(out.exact) && out.candidates.size() > 1);
    // No exact match stays a fallback. Do not model ResolveOverlap or creation.
    return out;
}

size_t checks = 0;
Outcome Check(Entry& entry, Registry& registry, const Query& query) {
    const auto reference = Reference(registry, query);
    const auto result = Lookup(entry, registry, query);
    assert(result.exact == reference.exact);
    if (!result.hit) assert(result.candidates == reference.candidates);
    if (!reference.exact) assert(!result.hit);
    for (const auto id : reference.candidates) {
        assert(False(registry.images[id].flags & ImageFlagBits::Picked));
    }
    ++checks;
    return result;
}

void Categories() {
    Registry registry;
    for (u32 category = 0; category < 13; ++category) {
        Query q{MakeDesc(0x100000000ULL + category * 4 * PageSize)};
        auto& info = q.desc.info;
        switch (category) {
        case 0: q.desc.type = Binding::RenderTarget; break;
        case 1: q.desc.type = Binding::Storage; q.desc.view_info.is_storage = true; break;
        case 2: // Sampled depth.
        case 3: // Depth target.
        case 4: // Depth-stencil target.
            info.props.is_depth = true;
            info.props.has_stencil = category == 4;
            info.pixel_format = category == 4 ? vk::Format::eD32SfloatS8Uint
                                             : vk::Format::eD32Sfloat;
            q.desc.view_info.format = info.pixel_format;
            if (category != 2) q.desc.type = Binding::DepthTarget;
            break;
        case 5: q.desc.type = Binding::VideoOut; break;
        case 6: // A one-row 2D image.
            info.size.height = 1;
            info.guest_size = info.pitch * 4;
            break;
        case 7: // 1D image and 1D view.
            info.size.height = 1;
            info.guest_size = info.pitch * 4;
            info.type = q.desc.view_info.type = AmdGpu::ImageType::Color1D;
            break;
        case 8:
            info.type = q.desc.view_info.type = AmdGpu::ImageType::Color3D;
            info.props.is_volume = true;
            info.size.depth = 4;
            info.guest_size *= 4;
            break;
        case 9: // Native 2D array view over a base 2D image.
            info.resources.layers = 3;
            q.desc.view_info.type = AmdGpu::ImageType::Color2DArray;
            info.guest_size *= info.resources.layers;
            break;
        case 10: { // Guest cubes are normalized to base 2D + array view.
            AmdGpu::Image cube{};
            cube.type = static_cast<u64>(AmdGpu::ImageType::Cube);
            cube.depth = 1; // Two cubes, twelve layers.
            info.type = cube.GetBaseType();
            info.resources.layers = cube.NumLayers();
            q.desc.view_info.type = cube.GetViewType(true);
            assert(info.type == AmdGpu::ImageType::Color2D && info.resources.layers == 12);
            assert(q.desc.view_info.type == AmdGpu::ImageType::Color2DArray);
            info.guest_size *= info.resources.layers;
            break;
        }
        case 11:
            info.num_samples = 4;
            q.desc.view_info.type = AmdGpu::ImageType::Color2DMsaa;
            info.guest_size *= 4;
            break;
        case 12:
            info.type = AmdGpu::ImageType::Color1D;
            info.size.height = 1;
            info.resources.layers = 4;
            info.guest_size = info.pitch * 4 * info.resources.layers;
            q.desc.view_info.type = AmdGpu::ImageType::Color1DArray;
            break;
        }
        info.mips_layout[0] = {info.guest_size, info.pitch, info.size.height, 0};
        const auto first = registry.Register(info);
        auto overlap = info;
        ++overlap.size.width;
        const auto partial = registry.Register(overlap);
        const auto last = registry.Register(info);
        Entry entry;
        const auto cold = Check(entry, registry, q);
        assert(!cold.hit && cold.exact == last);
        assert((cold.candidates == ImageIds{first, partial, last}));
        assert(Check(entry, registry, q).hit);
        assert(entry.exact_candidate && entry.aliased_exact);

        // Changes of binding need a fresh key even if selection stays the same.
        auto rebound = q;
        rebound.desc.type = q.desc.type == Binding::Storage ? Binding::Texture : Binding::Storage;
        assert(!ImageIdentity::KeyMatches(entry, rebound.desc, rebound.exact_fmt));
        assert(!Check(entry, registry, rebound).hit);
        assert(Check(entry, registry, rebound).hit);
    }
}

void VolumePredicateChange() {
    Registry registry;
    Query nonvolume{MakeDesc(0x200000000ULL)};
    const auto a = registry.Register(nonvolume.desc.info);
    auto differently_tiled = nonvolume.desc.info;
    ++differently_tiled.pitch;
    const auto b = registry.Register(differently_tiled);
    Query volume = nonvolume;
    // Deliberately cross the constructor convention: ImageInfo is public, and
    // the cache contract must cover the predicate input rather than infer it.
    volume.desc.info.props.is_volume = true;
    Entry entry;
    assert(Check(entry, registry, volume).exact == a);
    const auto saved = entry;
    assert(saved.is_volume);
    assert(ImageIdentity::Hash(volume.desc, false) == ImageIdentity::Hash(nonvolume.desc, false));
    assert(!ImageIdentity::KeyMatches(saved, nonvolume.desc, false));
    assert(ImageIdentity::StillExact(saved, nonvolume.desc, registry.images));
    assert(EldenPerf::SameLayout(registry.images[a].info, nonvolume.desc.info));
    assert(!Reusable(saved, nonvolume, registry));
    const auto changed = Check(entry, registry, nonvolume);
    assert(!changed.hit && changed.exact == b); // Without the new key bit, A could be reused.
    assert(!entry.is_volume);
    assert(!ImageIdentity::KeyMatches(entry, volume.desc, false));
    assert(Check(entry, registry, volume).exact == a);

    // A valid 3D request keeps the volume bit but changes a tiling field absent
    // from the short key. The volume predicate must reject the old selection.
    Registry volumes;
    Query q{MakeDesc(0x210000000ULL)};
    q.desc.info.type = q.desc.view_info.type = AmdGpu::ImageType::Color3D;
    q.desc.info.props.is_volume = true;
    q.desc.info.size.depth = 4;
    const auto va = volumes.Register(q.desc.info);
    auto other = q.desc.info;
    ++other.pitch;
    const auto vb = volumes.Register(other);
    Entry ve;
    assert(Check(ve, volumes, q).exact == va);
    assert(Check(ve, volumes, q).hit);
    ++q.desc.info.pitch;
    assert(ImageIdentity::KeyMatches(ve, q.desc, false));
    assert(!Reusable(ve, q, volumes));
    assert(Check(ve, volumes, q).exact == vb);
    assert(Check(ve, volumes, q).hit);
}

// Each field formerly checked by SameLayout but absent from KeyMatches.
// is_volume is deliberately excluded here: it is a key field and its ON/OFF
// counterexample is exercised above. Mutations test identity equivalence only;
// they do not imply that these synthetic descriptors are valid GPU resources.
enum class LayoutField {
    Pitch, Bits, Tile, Array, Swizzle, AltTile, MicroMips,
    Tiled, Pow2, Block, Depth, Stencil, MipOffset, MipSize, MipPitch, MipHeight, Count
};

void ChangeLayout(ImageInfo& info, LayoutField field) {
    switch (field) {
    case LayoutField::Pitch: ++info.pitch; break;
    case LayoutField::Bits: ++info.num_bits; break;
    case LayoutField::Tile: info.tile_mode = AmdGpu::TileMode::Thin1DThin; break;
    case LayoutField::Array: info.array_mode = AmdGpu::ArrayMode::Array1DTiledThin1; break;
    case LayoutField::Swizzle: ++info.bank_swizzle; break;
    case LayoutField::AltTile: info.alt_tile = !info.alt_tile; break;
    case LayoutField::MicroMips: ++info.micro_tiled_mips; break;
    case LayoutField::Tiled: info.props.is_tiled = !info.props.is_tiled; break;
    case LayoutField::Pow2: info.props.is_pow2 = !info.props.is_pow2; break;
    case LayoutField::Block: info.props.is_block = !info.props.is_block; break;
    case LayoutField::Depth: info.props.is_depth = !info.props.is_depth; break;
    case LayoutField::Stencil: info.props.has_stencil = !info.props.has_stencil; break;
    case LayoutField::MipOffset: ++info.mips_layout[0].offset; break;
    case LayoutField::MipSize: ++info.mips_layout[0].size; break;
    case LayoutField::MipPitch: ++info.mips_layout[0].pitch; break;
    case LayoutField::MipHeight: ++info.mips_layout[0].height; break;
    case LayoutField::Count: std::abort();
    }
}

bool ChangesVolumePredicate(LayoutField field) {
    switch (field) {
    case LayoutField::Pitch:
    case LayoutField::Tile:
    case LayoutField::Array:
    case LayoutField::Swizzle:
    case LayoutField::AltTile:
    case LayoutField::Tiled:
    case LayoutField::Pow2:
    case LayoutField::Block:
        return true;
    default:
        return false;
    }
}

void NonvolumeLayoutSelection() {
    Registry registry;
    Query q{MakeDesc(0x2fffff000ULL, Binding::Storage)};
    q.desc.info.guest_size = u32(2 * PageSize + 8192);
    q.desc.info.resources = {2, 2};
    q.desc.info.mips_layout[0].size = q.desc.info.guest_size / 2;
    q.desc.info.mips_layout[1] = {q.desc.info.guest_size / 2, 64, 64,
                                 q.desc.info.guest_size / 2};
    const auto first = registry.Register(q.desc.info);
    auto partial = q.desc.info;
    ++partial.size.width;
    const auto partial_id = registry.Register(partial);
    auto different_layout = q.desc.info;
    different_layout.pitch += 8;
    different_layout.tile_mode = AmdGpu::TileMode::Thin1DThin;
    different_layout.props.is_tiled = true;
    const auto last = registry.Register(different_layout);
    Entry entry;
    const auto cold = Check(entry, registry, q);
    assert(!cold.hit && cold.exact == last);
    assert((cold.candidates == ImageIds{first, partial_id, last}));
    assert(!EldenPerf::SameLayout(registry.images[last].info, q.desc.info));
    assert(Check(entry, registry, q).hit);

    for (u32 n = 0; n < static_cast<u32>(LayoutField::Count); ++n) {
        auto changed = q;
        ChangeLayout(changed.desc.info, static_cast<LayoutField>(n));
        assert(ImageIdentity::KeyMatches(entry, changed.desc, false));
        assert(Reusable(entry, changed, registry));
        const auto selected = Check(entry, registry, changed);
        assert(selected.hit && selected.exact == last);
    }
    // Higher mip data is also irrelevant to nonvolume perfect-match selection.
    auto changed = q;
    ++changed.desc.info.mips_layout[1].offset;
    ++changed.desc.info.mips_layout[1].size;
    ++changed.desc.info.mips_layout[1].pitch;
    ++changed.desc.info.mips_layout[1].height;
    assert(Check(entry, registry, changed).hit);
}

void VolumeLayoutSelection() {
    for (u32 n = 0; n < static_cast<u32>(LayoutField::Count); ++n) {
        Registry registry;
        Query q{MakeDesc(0x400000000ULL)};
        q.desc.info.type = q.desc.view_info.type = AmdGpu::ImageType::Color3D;
        q.desc.info.props.is_volume = true;
        q.desc.info.size.depth = 4;
        q.desc.info.guest_size *= 4;
        q.desc.info.mips_layout[0].size = q.desc.info.guest_size;
        const auto a = registry.Register(q.desc.info);
        auto changed = q;
        const auto field = static_cast<LayoutField>(n);
        ChangeLayout(changed.desc.info, field);
        const auto b = registry.Register(changed.desc.info);
        const bool changes_predicate = ChangesVolumePredicate(field);
        assert(SameVolumeTiling(q.desc.info, changed.desc.info) == !changes_predicate);
        Entry entry;
        assert(Check(entry, registry, q).exact == (changes_predicate ? a : b));
        assert(Check(entry, registry, q).hit);
        assert(ImageIdentity::KeyMatches(entry, changed.desc, false));
        assert(Reusable(entry, changed, registry) == !changes_predicate);
        const auto result = Check(entry, registry, changed);
        assert(result.exact == b && result.hit == !changes_predicate);
        assert(Check(entry, registry, changed).hit);
    }
}

void ContainedResources() {
    Registry registry;
    Query q{MakeDesc(0x600000000ULL, Binding::Storage)};
    auto larger = q.desc.info;
    larger.resources = {3, 4};
    const auto first = registry.Register(larger);
    larger.resources = {2, 3};
    const auto last = registry.Register(larger);
    Entry entry;
    assert(Check(entry, registry, q).exact == last);
    assert(Check(entry, registry, q).hit);
    assert(!EldenPerf::SameLayout(registry.images[last].info, q.desc.info));

    for (const auto requested : {SubresourceExtent{2, 3}, SubresourceExtent{3, 4}}) {
        q.desc.info.resources = requested;
        assert(!ImageIdentity::KeyMatches(entry, q.desc, false));
        const auto expected = requested.levels == 2 ? last : first;
        const auto selected = Check(entry, registry, q);
        assert(!selected.hit && selected.exact == expected);
        assert(Check(entry, registry, q).hit);
    }
    q.desc.info.resources.levels = 4;
    for (u32 repeat = 0; repeat < 2; ++repeat) {
        const auto result = Check(entry, registry, q);
        assert(!result.exact && !result.hit);
        assert((result.candidates == ImageIds{first, last}));
    }
}

void LifetimesAndFallbacks() {
    Registry registry;
    Query q{MakeDesc(0x3fffff000ULL, Binding::Storage)};
    q.desc.info.guest_size = u32(3 * PageSize + 8192); // Five pages, crossing table-level boundary.
    q.desc.info.mips_layout[0].size = q.desc.info.guest_size;
    const auto first = registry.Register(q.desc.info);
    const auto last = registry.Register(q.desc.info);
    Entry entry;
    assert(Check(entry, registry, q).exact == last);
    assert(Check(entry, registry, q).hit);
    const auto saved = entry;
    auto partial_info = q.desc.info;
    ++partial_info.size.width;
    const auto partial = registry.Register(partial_info);
    assert(!Reusable(saved, q, registry));
    assert(Check(entry, registry, q).exact == last);
    registry.Unregister(last, false);
    assert(registry.images.is_allocated(last));
    assert(!ImageIdentity::StillExact(saved, q.desc, registry.images));
    assert(Check(entry, registry, q).exact == first);
    registry.images.erase(last);
    assert(!ImageIdentity::StillExact(saved, q.desc, registry.images));
    const auto recycled = registry.Register(q.desc.info);
    assert(recycled == last);
    assert(ImageIdentity::StillExact(saved, q.desc, registry.images));
    assert(!Reusable(saved, q, registry));
    assert(Check(entry, registry, q).exact == recycled);

    auto remembered = entry;
    registry.Register(MakeDesc(q.desc.info.guest_address + 12 * PageSize).info);
    assert(Reusable(remembered, q, registry));
    registry.Register(MakeDesc(q.desc.info.guest_address + PageSize * EldenWorkload::ImageEpochs::Limit).info);
    assert(!Reusable(remembered, q, registry)); // Conservative epoch bucket collision.
    Check(entry, registry, q);
    registry.images[recycled].flags |= ImageFlagBits::Picked;
    assert(!Reusable(entry, q, registry));
    const auto skipped = Reference(registry, q);
    assert(skipped.exact == first);
    assert(True(registry.images[recycled].flags & ImageFlagBits::Picked));
    // Do not store a result during a nested Picked traversal: production's
    // nonrecursive registry mutex excludes that context from this cache contract.
    registry.images[recycled].flags &= ~ImageFlagBits::Picked;
    assert(Check(entry, registry, q).hit);

    for (const auto& [mip, slice] : {std::pair{0, -1}, {-1, 0}, {1, 2}}) {
        auto resolved = ImageIdentity::Remember(q.desc, false, recycled, registry.Epoch(q.desc),
                                                mip, slice, true, true);
        assert(!Reusable(resolved, q, registry));
    }
    auto created = ImageIdentity::Remember(q.desc, false, recycled, registry.Epoch(q.desc),
                                           -1, -1, false, true);
    assert(!created.exact_candidate && !created.aliased_exact && !Reusable(created, q, registry));

    Query fallback = q;
    fallback.desc.info.guest_address += 4096;
    fallback.desc.info.guest_size -= 8192;
    const ImageIds ordered{first, partial, recycled};
    for (u32 repeat = 0; repeat < 2; ++repeat) {
        const auto result = Check(entry, registry, fallback);
        assert(!result.hit && !result.exact && result.candidates == ordered);
    }
}

void KeyAndDynamicInputs() {
    Registry registry;
    Query q{MakeDesc(0x500000000ULL, Binding::DepthTarget)};
    q.desc.info.props.is_depth = q.desc.info.props.has_stencil = true;
    q.desc.info.pixel_format = q.desc.view_info.format = vk::Format::eD32SfloatS8Uint;
    const auto id = registry.Register(q.desc.info);
    Entry entry;
    Check(entry, registry, q);
    assert(Check(entry, registry, q).hit);
    const auto saved = entry;
    for (u32 field = 0; field < 3; ++field) {
        auto changed = q;
        switch (field) {
        case 0: ++changed.desc.info.resources.layers; break;
        case 1: changed.desc.info.pixel_format = vk::Format::eD32Sfloat; break;
        case 2: changed.desc.view_info.type = AmdGpu::ImageType::Color1D; break;
        }
        assert(!Reusable(saved, changed, registry));
        auto isolated = saved;
        Check(isolated, registry, changed);
    }
    auto exact = q;
    exact.exact_fmt = true;
    assert(!ImageIdentity::KeyMatches(saved, exact.desc, true));
    assert(!Check(entry, registry, exact).hit);
    assert(Check(entry, registry, exact).hit);

    // Metadata/stencil locations, view state and content-dirty flags are not
    // inputs to the identity selection predicate. They remain live caller data.
    // This checks only identity and does not claim to execute their GPU effects.
    registry.images[id].info.meta_info.htile_addr = 0x700000000ULL;
    registry.images[id].info.meta_info.htile_clear_mask = 0;
    registry.images[id].flags |= ImageFlagBits::CpuDirty | ImageFlagBits::GpuModified;
    exact.desc.info.meta_info.htile_addr = 0x710000000ULL;
    exact.desc.info.stencil_addr = 0x720000000ULL;
    exact.desc.info.stencil_size = 4096;
    exact.desc.view_info.is_storage = !exact.desc.view_info.is_storage;
    exact.desc.view_info.mapping.r = vk::ComponentSwizzle::eOne;
    const auto live_view = exact.desc.view_info;
    assert(Check(entry, registry, exact).hit);
    assert(exact.desc.info.stencil_addr == 0x720000000ULL && exact.desc.view_info == live_view);
    assert(registry.images[id].info.meta_info.htile_addr == 0x700000000ULL);
    assert(True(registry.images[id].flags & ImageFlagBits::CpuDirty));
    // Production FindTexture/FindDepthTarget, GetAssociatedDepth and rasterizer
    // barriers run after FindImage. Those callers are reviewed separately;
    // their refresh, metadata, view and read-only-depth decisions are not cached.
}

int main() {
    Categories();
    VolumePredicateChange();
    NonvolumeLayoutSelection();
    VolumeLayoutSelection();
    ContainedResources();
    LifetimesAndFallbacks();
    KeyAndDynamicInputs();
    std::printf("image identity scope: PASS %zu differential lookups; categories, volume key, "
                "ordered fallback and invalidation guards (no GPU execution)\n", checks);
}
