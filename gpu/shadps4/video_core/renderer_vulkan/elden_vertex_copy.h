// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <algorithm>
#include <cstdint>

namespace EldenVertex {
using U = std::uint64_t;
constexpr U Bytes = 45 * 64 * 4;
// Only the X component participates. Format 4, numeric type UINT or SINT,
// identity X, no ADD_TID, no swizzling. Reject normalized and float conversions.
constexpr bool Linear(std::uint32_t word) {
    const auto fmt = word & 0xc087f007u;
    return fmt == 0x24004u || fmt == 0x25004u;
}
constexpr bool Kernel(U fingerprint, unsigned words, unsigned users, unsigned groups,
                      unsigned x, unsigned y, unsigned z, bool origin) {
    // The verified program computes abs((group.x << 6) - 0) + lane.x,
    // loads X from s[0:3], and stores X to s[4:7] iff index < s6.
    return words == 13 && fingerprint == 0x1e6ae314b47784b1ULL && users == 8 &&
           (groups & 1) && x == 64 && y == 1 && z == 1 && origin;
}
// A binding survives draws and render boundaries on the same command buffer.
// Compare the complete active range. Rebind on a change in count or layout.
template<class Handle, class Size> struct Bindings {
    std::array<Handle,32> buffers{};
    std::array<Size,32> offsets{},sizes{};
    unsigned count{};
    void Invalidate() { count=0; }
    bool Repeat(const Handle* b,const Size* o,const Size* s,unsigned n) {
        if (!n || n>buffers.size()) {
            Invalidate();
            return false;
        }
        if (count==n && std::equal(b,b+n,buffers.begin()) &&
            std::equal(o,o+n,offsets.begin()) && std::equal(s,s+n,sizes.begin())) return true;
        std::copy_n(b,n,buffers.begin());
        std::copy_n(o,n,offsets.begin());
        std::copy_n(s,n,sizes.begin());
        count=n;
        return false;
    }
};
template<class Handle> struct Pending {
    struct Copy { Handle src{}, dst{}; U from{}, to{}; };
    std::array<Copy,16> entries{};
    unsigned count{};
    static bool Overlap(U x, U n, U y) {
        return n && (x <= y ? y-x < n : x-y < Bytes);
    }
    bool Hits(Handle buffer, U offset, U size) const {
        for (unsigned i=0;i<count;++i)
            if (entries[i].dst == buffer && Overlap(offset,size,entries[i].to)) return true;
        return false;
    }
    // Sources are immutable snapshots. The latest complete replacement of
    // one output supersedes it only while every reader has been redirected.
    bool Add(Copy copy) {
        if (!copy.src || !copy.dst || copy.src == copy.dst || (copy.from | copy.to) & 3 ||
            copy.from > ~U{}-Bytes || copy.to > ~U{}-Bytes) return false;
        for (unsigned i=0;i<count;++i) {
            auto& old=entries[i];
            if (old.src == copy.dst || old.dst == copy.src) return false;
            if (old.dst != copy.dst || !Overlap(copy.to,Bytes,old.to)) continue;
            if (old.to != copy.to) return false;
            old = copy;
            return true;
        }
        if (count == entries.size()) return false;
        entries[count++]=copy;
        return true;
    }
    bool Redirect(Handle& buffer, U& offset, U size) const {
        if (!size || size>Bytes) return false;
        for (unsigned i=0;i<count;++i) {
            const auto& c=entries[i];
            if (buffer!=c.dst || offset<c.to || offset-c.to>Bytes-size) continue;
            buffer=c.src;
            offset=c.from+(offset-c.to);
            return true;
        }
        return false;
    }
};
}
