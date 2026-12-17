// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace EldenCpu {
// Coalesce adjacent attributes only after the normal residency, hazard and
// range checks. The span is a whole number of records. Each attribute stays
// inside one record, so its address AND number of valid indices are unchanged.
template<class Inputs, class Width>
unsigned CompactStreams(Inputs& v, Width width) {
    const unsigned n = v.num_buffers;
    if (n < 2 || v.bindings.size() != n || v.attributes.size() != n ||
        v.host_buffers.size() != n || v.host_sizes.size() != n ||
        v.host_offsets.size() != n || v.host_strides.size() != n) return 0;
    for (unsigned i=0; i<n; ++i) {
        const auto& b = v.bindings[i];
        const auto& a = v.attributes[i];
        if (b.pNext || a.pNext || b.binding != i || a.binding != i || a.offset ||
            v.host_strides[i] != b.stride) return 0;
    }
    unsigned out=0;
    for (unsigned i=0; i<n; ++i) {
        const auto& b = v.bindings[i];
        auto& a = v.attributes[i];
        if (out && b.stride && b.stride <= 256 && v.host_buffers[i]) {
            const unsigned j = out-1;
            const auto& base = v.bindings[j];
            const auto delta = v.host_offsets[i] - v.host_offsets[j];
            if (delta < b.stride && b.stride == base.stride &&
                b.inputRate == base.inputRate && b.divisor == base.divisor &&
                v.host_buffers[i] == v.host_buffers[j] && v.host_sizes[i] &&
                v.host_sizes[i] == v.host_sizes[j] && v.host_sizes[i] % b.stride == 0) {
                const auto bytes = width(a.format);
                if (bytes && bytes <= b.stride - delta) {
                    a.binding = j;
                    a.offset = static_cast<std::uint32_t>(delta);
                    continue;
                }
            }
        }
        if (out != i) {
            v.bindings[out] = b;
            v.host_buffers[out] = v.host_buffers[i];
            v.host_offsets[out] = v.host_offsets[i];
            v.host_sizes[out] = v.host_sizes[i];
            v.host_strides[out] = v.host_strides[i];
        }
        v.bindings[out].binding = out;
        a.binding = out++;
    }
    v.bindings.resize(out);
    v.num_buffers = out;
    return n-out;
}
}
