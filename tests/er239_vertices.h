// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <span>
namespace Er239 {
// The recording chunk owns every byte. Only combine adjacent commands that
// would both have been emitted, with the same null dynamic-stride pointer.
template<class Binding,class Attribute,class Buffer,class Size,class Scheduler>
void Vertex(Scheduler& scheduler, std::span<const Binding> bindings,
            std::span<const Attribute> attrs, unsigned count,
            const Buffer* buffers, const Size* offsets, const Size* sizes) {
    static_assert(sizeof(Buffer)==sizeof(Size) && sizeof(Size)==8);
    static_assert(alignof(Binding)<=8 && alignof(Attribute)<=8 &&
                  alignof(Size)<=8 && alignof(Buffer)<=8);
    static_assert(sizeof(Binding)%8==0 && sizeof(Attribute)%8==0);
    static_assert(std::is_trivially_copyable_v<Binding> && std::is_trivially_copyable_v<Attribute>);
    const auto bytes=count*sizeof(Size);
    auto* data=static_cast<std::byte*>(scheduler.AllocateRecordData(
        bindings.size_bytes()+attrs.size_bytes()+3*bytes,8));
    if (!bindings.empty()) std::memcpy(data,bindings.data(),bindings.size_bytes());
    auto* a=data+bindings.size_bytes();
    if (!attrs.empty()) std::memcpy(a,attrs.data(),attrs.size_bytes());
    auto* b=a+attrs.size_bytes();
    std::memcpy(b,buffers,bytes);
    std::memcpy(b+bytes,offsets,bytes);
    std::memcpy(b+2*bytes,sizes,bytes);
    scheduler.RecordGuest([data,count,nb=unsigned(bindings.size()),na=unsigned(attrs.size())](auto cmd) {
        const auto* attr=data+sizeof(Binding)*nb;
        const auto* buf=attr+sizeof(Attribute)*na;
        cmd.setVertexInputEXT(nb,reinterpret_cast<const Binding*>(data),
                              na,reinterpret_cast<const Attribute*>(attr));
        cmd.bindVertexBuffers2(0,count,reinterpret_cast<const Buffer*>(buf),
            reinterpret_cast<const Size*>(buf+sizeof(Size)*count),
            reinterpret_cast<const Size*>(buf+2*sizeof(Size)*count),nullptr);
    });
}

}
