// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
namespace EldenCoherence {
// Only a contained write is evidence for refreshing the enclosing sampled
// allocation. Never replace live render targets with a partial buffer.
constexpr bool InteriorWrite(std::uint64_t base, std::uint64_t bytes,
                             std::uint64_t start, std::uint64_t size,
                             bool sampled, bool gpu_owned) {
    return sampled && !gpu_owned && size && start > base && start-base < bytes &&
           size <= bytes-(start-base);
}
constexpr bool Snapshot(bool dense, bool read_only, bool geometry, bool scene) {
    return dense && read_only && (geometry || scene);
}
constexpr bool StreamMesh(std::uint64_t size, std::uint64_t used, bool open) {
    const auto limit = (open ? 12u : 8u) << 20;
    return size > 16384 && size <= (open ? 1048576u : 524288u) &&
           used <= limit && size <= limit-used;
}
// Track stores across separate dynamic rendering instances. One global
// color-output dependency drains all earlier stores, including on overflow.
template<typename View> struct ColorStores {
    View pending[32]{};
    unsigned count{};
    template<typename State> bool Begin(const State& s) {
        bool order = count + s.num_color_attachments > 32;
        for (unsigned i=0; i<s.num_color_attachments && !order; ++i) {
            const auto view=s.color_attachments[i].image_view;
            if (!view) continue;
            for (unsigned j=0; j<count; ++j)
                if (pending[j]==view) { order=true; break; }
        }
        if (order) count=0;
        for (unsigned i=0; i<s.num_color_attachments; ++i)
            if (const auto v=s.color_attachments[i].image_view) pending[count++]=v;
        return order;
    }
};
} // namespace EldenCoherence
