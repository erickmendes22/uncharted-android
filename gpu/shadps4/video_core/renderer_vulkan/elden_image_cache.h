// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace EldenImageCache {

// Only image identity is memoized. Render-target callers still run FindRenderTarget,
// UpdateImage and RebindMeta, so dirty contents, barriers and metadata are not cached.
// The caller must also verify that the backing was selected by the exact-match
// scan, its live registration, unchanged overlapping-image epoch and complete
// tiling/mip layout before reusing it. Overlap-resolution results are excluded.
template <class Desc>
constexpr bool IsExactColorLookup(const Desc& desc) {
    using Binding = decltype(desc.type);
    using Type = decltype(desc.info.type);
    const auto& info = desc.info;
    return (desc.type == Binding::Texture || desc.type == Binding::RenderTarget) &&
           info.type == Type::Color2D && !info.props.is_depth && !info.props.has_stencil &&
           !info.props.is_volume && info.size.height > 1;
}

} // namespace EldenImageCache
