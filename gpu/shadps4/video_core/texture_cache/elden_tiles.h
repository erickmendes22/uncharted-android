// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstring>
namespace EldenTiles {
// Equal guest allocation sizes need not imply equal texel addressing.
template<class I>
bool SameLayout(const I& a, const I& b) {
    if (a.pitch != b.pitch || a.tile_mode != b.tile_mode || a.array_mode != b.array_mode ||
        a.num_bits != b.num_bits || a.bank_swizzle != b.bank_swizzle || a.alt_tile != b.alt_tile ||
        a.props.is_block != b.props.is_block || a.props.is_tiled != b.props.is_tiled ||
        a.props.is_pow2 != b.props.is_pow2 || a.size != b.size ||
        a.resources.layers != b.resources.layers || a.resources.levels < b.resources.levels)
        return false;
    for (unsigned i=0; i<b.resources.levels; ++i) {
        const auto& x=a.mips_layout[i];
        const auto& y=b.mips_layout[i];
        if (x.pitch!=y.pitch || x.height!=y.height || x.size!=y.size || x.offset!=y.offset)
            return false;
    }
    return true;
}

inline bool Packed(unsigned w, unsigned h, unsigned layers, unsigned bytes,
                   std::uint64_t total) {
    if (!w || !h || !layers || w%8 || h%8 || (bytes!=4 && bytes!=8 && bytes!=16))
        return false;
    const auto plane = std::uint64_t(w)*h;
    return total%bytes==0 && total/bytes%layers==0 && plane==total/bytes/layers;
}

// Thin1DThin, one sample. Elements are entire BC blocks for compressed images.
// Each Morton-ordered 2x2 group is two contiguous pairs.
template<unsigned B>
inline void Linearize(const unsigned char* src, unsigned char* dst, unsigned w, unsigned h) {
    for (unsigned y=0; y<h; y+=8) {
        for (unsigned x=0; x<w; x+=8) {
            for (unsigned row=0;row<8;++row) {
                const unsigned r=((row&1)<<1)|((row&2)<<2)|((row&4)<<3);
                auto* d=dst+((y+row)*w+x)*B;
                const auto* s=src+r*B;
                std::memcpy(d,     s,      2*B);
                std::memcpy(d+2*B, s+4*B,  2*B);
                std::memcpy(d+4*B, s+16*B, 2*B);
                std::memcpy(d+6*B, s+20*B, 2*B);
            }
            src+=64*B;
        }
    }
}
}
