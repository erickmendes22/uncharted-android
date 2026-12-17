// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace Vulkan::EldenInstance {
using U = std::uint64_t;
constexpr U Bytes = 11520;
constexpr bool Overlap(U a, U n, U b, U m) {
    return n && m && (a < b ? b - a < n : a - b < m);
}
// Half-open, byte-exact bound for a direct draw. No indexed vertex,
// indirect, zero-divisor or non-unit-divisor inference is permitted here.
constexpr bool Fits(U output, U base, U mapped, unsigned stride, unsigned width,
                    unsigned first, unsigned count, unsigned divisor, bool instance) {
    if (!instance || divisor != 1 || !count || !output || base < output ||
        output > ~U{} - Bytes || base-output >= Bytes || (output|base)&3 ||
        !width || width > stride || !stride || stride > Bytes) return false;
    const U end = (U(first) + count - 1) * stride + width;
    return end <= mapped && end <= Bytes - (base-output);
}
struct Shape {
    U src, dst, src_bytes, dst_bytes;
    unsigned groups, y, z, lanes, limit;
    bool linear, immutable, detached;
    constexpr bool Valid() const {
        return src && dst && ((src|dst)&3)==0 && src<=~U{}-Bytes && dst<=~U{}-Bytes &&
            src_bytes==Bytes && dst_bytes==Bytes && groups==45 && y==1 && z==1 &&
            lanes==64 && limit==2880 && linear && immutable && detached &&
            !Overlap(src,Bytes,dst,Bytes);
    }
};
}
