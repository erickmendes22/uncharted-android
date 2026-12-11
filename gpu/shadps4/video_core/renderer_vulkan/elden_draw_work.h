// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan::EldenWork {

// Only identical guest graphics pipelines in the same rendering scope may reuse a bind.
// Direct command-buffer access and scope/submission boundaries invalidate the memo.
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
