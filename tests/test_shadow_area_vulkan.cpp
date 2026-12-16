// SPDX-License-Identifier: GPL-2.0-or-later
// Verify the full depth image, including every pixel outside the narrowed area.
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "video_core/renderer_vulkan/elden_work_reduction.h"

static void Check(VkResult result) {
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "Vulkan error: %d\n", int(result));
        std::abort();
    }
}

#include "elden_pass_replay.h"
int main() {
    constexpr uint32_t W = 4096;
    constexpr VkDeviceSize Bytes = VkDeviceSize(W) * W * sizeof(uint16_t);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    VkInstance instance{};
    Check(vkCreateInstance(&ic, nullptr, &instance));
    uint32_t count = 0;
    Check(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    assert(count);
    std::vector<VkPhysicalDevice> physicals(count);
    Check(vkEnumeratePhysicalDevices(instance, &count, physicals.data()));
    auto phys = physicals.front();
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, families.data());
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    assert(family < count);
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family; qi.queueCount = 1; qi.pQueuePriorities = &priority;
    VkPhysicalDeviceDynamicRenderingFeatures feature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    feature.dynamicRendering = VK_TRUE;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dc.pNext = &feature; dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qi;
    VkDevice device{};
    Check(vkCreateDevice(phys, &dc, nullptr, &device));
    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(phys, &memory);
    auto allocate = [&](VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
        uint32_t i = 0;
        for (; i < memory.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (memory.memoryTypes[i].propertyFlags & flags) == flags) break;
        assert(i < memory.memoryTypeCount);
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        a.allocationSize = req.size; a.memoryTypeIndex = i;
        VkDeviceMemory m{};
        Check(vkAllocateMemory(device, &a, nullptr, &m));
        return m;
    };
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_D16_UNORM;
    ii.extent = {W, W, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage image{};
    Check(vkCreateImage(device, &ii, nullptr, &image));
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, image, &req);
    auto imem = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkBindImageMemory(device, image, imem, 0));
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange = range;
    VkImageView view{};
    Check(vkCreateImageView(device, &vi, nullptr, &view));
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = Bytes; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer{};
    Check(vkCreateBuffer(device, &bi, nullptr, &buffer));
    vkGetBufferMemoryRequirements(device, buffer, &req);
    auto bmem = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    Check(vkBindBufferMemory(device, buffer, bmem, 0));
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pi.queueFamilyIndex = family;
    VkCommandPool pool{};
    Check(vkCreateCommandPool(device, &pi, nullptr, &pool));
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    Check(vkAllocateCommandBuffers(device, &ai, &cmd));
    std::vector<uint16_t> baseline(size_t(W) * W);
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (bool narrow : {false, true}) {
        Check(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        Check(vkBeginCommandBuffer(cmd, &begin));
        auto transition = [&](VkImageLayout next, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.srcAccessMask = src; barrier.dstAccessMask = dst;
            barrier.oldLayout = layout; barrier.newLayout = next;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image; barrier.subresourceRange = range;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
            layout = next;
        };
        transition(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   narrow ? VK_ACCESS_TRANSFER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue one{1.0f, 0};
        vkCmdClearDepthStencilImage(cmd, image, layout, &one, 1, &range);
        transition(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        // Reopen all 16 cells repeatedly, preserving untouched depth and
        // revisiting the same pixels with a different value on the last lap.
        for (unsigned pass = 0; pass < 48; ++pass) {
            const int cell = (pass * 7) % 16;
            const int ox = (cell % 4) * 1024, oy = (cell / 4) * 1024;
            const VkRect2D rect = pass < 32 ? VkRect2D{{ox, oy}, {1024, 1024}} :
                                              VkRect2D{{ox + 128, oy + 128}, {512, 512}};
            const auto area = Vulkan::EldenWork::ChooseShadowArea(
                rect.offset.x, rect.offset.y, rect.extent.width, rect.extent.height, false, {});
            assert(area.Restricted());
            VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            att.imageView = view; att.imageLayout = layout;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.layerCount = 1; ri.pDepthAttachment = &att;
            ri.renderArea = narrow ? VkRect2D{{area.x, area.y}, {area.width, area.height}} :
                                     VkRect2D{{0, 0}, {W, W}};
            vkCmdBeginRendering(cmd, &ri);
            VkClearAttachment ca{};
            ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; ca.clearValue.depthStencil = {pass < 16 || pass >= 32 ? 0.0f : 1.0f, 0};
            const VkClearRect cr{rect, 0, 1};
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
            vkCmdEndRendering(cmd);
            transition(layout, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        }
        transition(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        copy.imageExtent = {W, W, 1};
        vkCmdCopyImageToBuffer(cmd, image, layout, buffer, 1, &copy);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, nullptr, 0, nullptr);
        Check(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        Check(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        Check(vkQueueWaitIdle(queue));
        void* mapped{};
        Check(vkMapMemory(device, bmem, 0, Bytes, 0, &mapped));
        const auto* data = static_cast<const uint16_t*>(mapped);
        for (uint32_t y = 0; y < W; ++y) for (uint32_t x = 0; x < W; ++x) {
            const bool inside = x % 1024 >= 128 && x % 1024 < 640 &&
                                y % 1024 >= 128 && y % 1024 < 640;
            assert(data[size_t(y) * W + x] == (inside ? 0 : 65535));
        }
        if (narrow) assert(std::equal(baseline.begin(), baseline.end(), data));
        else std::copy_n(data, baseline.size(), baseline.begin());
        vkUnmapMemory(device, bmem);
    }
    ReplayPasses(phys, device, queue, cmd, buffer, bmem, families[family].timestampValidBits, allocate);
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, bmem, nullptr);
    vkDestroyImageView(device, view, nullptr);
    vkDestroyImage(device, image, nullptr);
    vkFreeMemory(device, imem, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
    std::puts("PASS: 48 full vs 48 restricted D16 scopes: all 16777216 depth pixels identical");
}
