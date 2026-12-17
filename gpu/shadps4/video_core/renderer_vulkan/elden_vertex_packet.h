// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
namespace Vulkan::DrawPrep {
// Range union with stable source indices. Sort by address and merge in one
// scan. No reference to this scratch storage may outlive preparation.
template<typename Buffer, typename Range>
bool MergeVertexInputs(const Buffer* input, unsigned n, Range* ranges,
                       unsigned& num, std::uint8_t* index, unsigned& streams) {
    if(n>32) return false;
    std::array<std::uint8_t,32> order;
    streams=num=0;
    for(unsigned i=0;i<n;++i) {
        auto base=input[i].base_address;
        if(!base || !input[i].GetSize()) continue;
        unsigned j=streams++;
        while(j && input[order[j-1]].base_address>base) {
            order[j]=order[j-1]; --j;
        }
        order[j]=static_cast<std::uint8_t>(i);
    }
    std::array<std::uint8_t,32> by_slot;
    for(unsigned j=0;j<streams;++j) {
        const auto& b=input[order[j]];
        const auto start=b.base_address, end=start+b.GetSize();
        if(!num || ranges[num-1].end<start) ranges[num++]={start,end};
        else ranges[num-1].end=std::max(ranges[num-1].end,end);
        by_slot[order[j]]=static_cast<std::uint8_t>(num-1);
    }
    for(unsigned i=0,j=0;i<n;++i)
        if(input[i].base_address && input[i].GetSize()) index[j++]=by_slot[i];
    return true;
}
}
#include <cstring>
#include <tuple>
#include <type_traits>
namespace Vulkan::DrawPrep {
// Generate the final inputs once. The arena owns all payloads even when
// preparation is abandoned, exactly as for the ordinary AppendArray path.
template<class Arena,class Output,class Generate>
bool BuildVertexPacket(Arena& arena,Output& result,unsigned n,Generate generate) {
    using Attr = std::remove_cv_t<std::remove_pointer_t<decltype(result.attributes)>>;
    using Bind = std::remove_cv_t<std::remove_pointer_t<decltype(result.bindings)>>;
    using Buf = std::remove_cv_t<std::remove_pointer_t<decltype(result.buffers)>>;
    using Range = typename Output::Range;
    static_assert(std::is_trivially_copyable_v<Attr> && std::is_trivially_copyable_v<Bind> &&
                  std::is_trivially_copyable_v<Buf> && std::is_trivially_copyable_v<Range>);
    static_assert(sizeof(Attr)%8==0 && sizeof(Bind)%8==0 && sizeof(Buf)%8==0 &&
                  alignof(Attr)<=8 && alignof(Bind)<=8 && alignof(Buf)<=8 && alignof(Range)<=8);
    if (!n || n>32) return false;
    const std::size_t bytes = n*(sizeof(Attr)+sizeof(Bind)+sizeof(Buf)+sizeof(Range)+1);
    auto* a=arena.AllocateVertexBytes(bytes);
    auto* b=a+n*sizeof(Attr);
    auto* v=b+n*sizeof(Bind);
    auto* r=v+n*sizeof(Buf);
    for (unsigned i=0;i<n;++i) {
        auto [attr,bind,buf,valid]=generate(i);
        if (!valid) return false;
        std::memcpy(a+i*sizeof(Attr),&attr,sizeof(Attr));
        std::memcpy(b+i*sizeof(Bind),&bind,sizeof(Bind));
        std::memcpy(v+i*sizeof(Buf),&buf,sizeof(Buf));
    }
    const auto* buffers=reinterpret_cast<const Buf*>(v);
    Range ranges[32];
    std::uint8_t index[32];
    unsigned num=0,streams=0;
    if (!MergeVertexInputs(buffers,n,ranges,num,index,streams)) return false;
    auto* idx=r+num*sizeof(Range);
    std::memcpy(r,ranges,num*sizeof(Range));
    std::memcpy(idx,index,streams);
    result.attributes=reinterpret_cast<const Attr*>(a);
    result.bindings=reinterpret_cast<const Bind*>(b);
    result.buffers=buffers;
    result.ranges=reinterpret_cast<const Range*>(r);
    result.range_index=reinterpret_cast<const std::uint8_t*>(idx);
    result.num_ranges=num;
    result.count=n;
    return true;
}
}
