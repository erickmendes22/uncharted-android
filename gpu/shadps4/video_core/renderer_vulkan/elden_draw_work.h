// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <cstring>

namespace Vulkan::EldenWork {

template<class Layout>
struct PushMemo {
    Layout layout{};
    std::array<unsigned char, 256> bytes{};
    std::size_t size{};
    void Invalidate() { size = 0; }
    bool ShouldPush(Layout next, const void* data, std::size_t n) {
        if (!n || n > bytes.size()) { Invalidate(); return true; }
        if (size == n && layout == next && !std::memcmp(bytes.data(), data, n)) return false;
        layout = next;
        size = n;
        std::memcpy(bytes.data(), data, n);
        return true;
    }
};

constexpr std::uint32_t CopySlices(std::uint32_t source, std::uint32_t target,
                                   std::uint32_t first) {
    return first >= target ? 0u : std::min(source, target - first);
}


// A merged upload may stop at a mapping boundary. Keep each stream inside
// both its own guest descriptor and the bytes actually made resident.
constexpr std::uint64_t VertexBytes(std::uint64_t mapped, std::uint64_t delta,
                                    std::uint64_t requested) {
    return delta < mapped ? std::min(requested, mapped - delta) : 0;
}

// Cache descriptions only. Buffers, offsets and ranges are always rebound.
template<class Binding, class Attribute, unsigned Capacity>
class VertexLayoutMemo {
public:
    void Invalidate() { valid = false; }
    bool ShouldSet(std::span<const Binding> b, std::span<const Attribute> a, bool enabled) {
        if (!enabled || b.size() > Capacity || a.size() > Capacity) {
            Invalidate();
            return true;
        }
        for (const auto& v : b) if (v.pNext) { Invalidate(); return true; }
        for (const auto& v : a) if (v.pNext) { Invalidate(); return true; }
        if (valid && nb == b.size() && na == a.size() &&
            std::equal(b.begin(), b.end(), bindings.begin()) &&
            std::equal(a.begin(), a.end(), attributes.begin())) return false;
        nb = b.size();
        na = a.size();
        std::copy(b.begin(), b.end(), bindings.begin());
        std::copy(a.begin(), a.end(), attributes.begin());
        valid = true;
        return true;
    }
private:
    std::array<Binding, Capacity> bindings{};
    std::array<Attribute, Capacity> attributes{};
    std::size_t nb{}, na{};
    bool valid{};
};

// Only identical guest graphics pipelines in the same command buffer may reuse a bind.
// Direct command-buffer access and unaudited commands or submissions invalidate the memo.
template <class Handle>
class GraphicsBindMemo {
public:
    constexpr void Invalidate() noexcept { valid = false; }
    constexpr bool ShouldBind(Handle handle, bool enabled) noexcept {
        if (!enabled) {
            Invalidate();
            return true;
        }
        if (valid && last == handle) return false;
        last = handle;
        valid = true;
        return true;
    }
private:
    Handle last{};
    bool valid{};
};

// The caller establishes every proof from the live draw and active attachment state.
// A missing proof is a normal draw, not a skipped draw.
struct DepthTestDrawProof {
    bool fragment_elided{}, read_only_depth{}, no_attachment_effects{}, pure_vertex{},
        continuing_rendering{}, known_clean_metadata{}, debug_and_redirects_off{};

    constexpr bool CanElide() const noexcept {
        return fragment_elided && read_only_depth && no_attachment_effects && pure_vertex &&
               continuing_rendering && known_clean_metadata && debug_and_redirects_off;
    }
};

} // namespace Vulkan::EldenWork
