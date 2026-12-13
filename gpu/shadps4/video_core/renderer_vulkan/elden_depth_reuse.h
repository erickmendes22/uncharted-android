// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <vulkan/vulkan.hpp>
#include <array>
#include <cstddef>

namespace Vulkan::EldenDepth {
// A transfer may end rendering after the attachment state was resolved.
// Track actual scope starts independently of the image layout cache.
template <typename Image>
class Stores {
public:
    bool Begin(Image image, bool store) {
        if (!image) return false;
        bool order = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (pending[i] == image) {
                order = true;
                break;
            }
        }
        // On capacity pressure order all previous depth stores, never evict
        // one silently. The dependency is global for the depth stages.
        if (store && count == pending.size()) order = true;
        if (order) count = 0;
        if (store) pending[count++] = image;
        return order;
    }
private:
    std::array<Image, 16> pending{};
    std::size_t count{};
};

inline auto StoreDependency() {
    constexpr auto tests = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                           vk::PipelineStageFlagBits2::eLateFragmentTests;
    return vk::MemoryBarrier2{
        .srcStageMask = tests,
        .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
        .dstStageMask = tests,
        .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
    };
}
} // namespace Vulkan::EldenDepth
