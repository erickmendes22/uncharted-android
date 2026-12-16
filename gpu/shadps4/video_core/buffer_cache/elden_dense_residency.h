// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <vector>
#include <cstdint>
namespace Er210 {
// The renderer publishes dense blocks monotonically. GetDenseArena moves
// backing storage and republishes device addresses before this lookup.
class Residency {
    using U=std::uint64_t;
    std::vector<U> bits;
    static constexpr U Low(U p) { return ~U{0} << (p & 63); }
    static constexpr U High(U p) { return ~U{0} >> (63-(p & 63)); }
public:
    void Reset(U blocks) { bits.assign((blocks+63)/64,0); }
    bool Covers(U a,U b) const {
        const U i=a>>6,j=b>>6;
        if (b<a || j>=bits.size() || j-i>15) return false;
        if (i==j) {
            const U mask=Low(a)&High(b);
            return (bits[i]&mask)==mask;
        }
        if ((bits[i]&Low(a))!=Low(a) || (bits[j]&High(b))!=High(b)) return false;
        for (U k=i+1;k<j;++k) if (~bits[k]) return false;
        return true;
    }
    void Publish(U a,U b) {
        const U i=a>>6,j=b>>6;
        if(b<a || j>=bits.size()) return;
        if(i==j){bits[i]|=Low(a)&High(b);return;}
        bits[i]|=Low(a);
        for(U k=i+1;k<j;++k) bits[k]=~U{0};
        bits[j]|=High(b);
    }
};
}
