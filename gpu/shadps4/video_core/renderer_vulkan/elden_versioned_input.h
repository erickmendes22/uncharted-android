// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "elden_instance_range.h"
#include <algorithm>
namespace Vulkan::EldenInstance {
// Physical buffer offsets after clamp, not guest pointers. A merged interval
// may extend beyond the write because instance attributes share the stride.
struct Fetch {
    U offset, bytes;
    unsigned stride, width, first, count, divisor;
    bool direct_instance;
};
constexpr U Slice(U dst,U src,Fetch f) {
    if (!f.bytes || f.offset<dst || f.offset-dst>=Bytes || (src|dst|f.offset)&3 ||
        src>~U{}-Bytes || dst>~U{}-Bytes) return 0;
    const U available=Bytes-(f.offset-dst);
    if (f.bytes<=available) return f.bytes;
    if (!f.direct_instance || f.divisor!=1 || !f.count || !f.width ||
        f.width>f.stride || f.stride>Bytes) return 0;
    const U end=(U(f.first)+f.count-1)*f.stride+f.width;
    return end<=available ? available : 0;
}
constexpr bool Accept(const Shape& shape, bool kernel, bool in_scope, bool scoped_war,
                      bool isolated, bool same_submission) {
    return kernel && in_scope && scoped_war && isolated && same_submission && shape.Valid();
}
}
