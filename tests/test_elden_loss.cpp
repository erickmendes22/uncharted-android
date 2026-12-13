// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone Vulkan test. Uses a real instance and synthetic driver messages and fence results.
#include "video_core/renderer_vulkan/elden_loss.h"
#include <cassert>
#include <cstring>
#include <string>
#include <thread>

using namespace Vulkan::Loss;

int main() {
    Note("disabled", VK_NULL_HANDLE, 0);
    assert(count == 0);
    active = true;
    Report();
    const char* ext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.enabledExtensionCount = 1;
    ci.ppEnabledExtensionNames = &ext;
    VkInstance instance{};
    const auto result = vkCreateInstance(&ci, nullptr, &instance);
    if (result != VK_SUCCESS) return 1;
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    auto send = reinterpret_cast<PFN_vkSubmitDebugUtilsMessageEXT>(
        vkGetInstanceProcAddr(instance, "vkSubmitDebugUtilsMessageEXT"));
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (!create || !send || !destroy) return 2;
    VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
    info.pfnUserCallback = [](VkDebugUtilsMessageSeverityFlagBitsEXT s,
                              VkDebugUtilsMessageTypeFlagsEXT t,
                              const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
        return Capture(s, t, d->messageIdNumber, d->pMessage);
    };
    VkDebugUtilsMessengerEXT listener{};
    messenger = create(instance, &info, nullptr, &listener);
    if (messenger != VK_SUCCESS) return 3;
    const auto fence = reinterpret_cast<VkFence>(uintptr_t{17});
    const auto other = reinterpret_cast<VkFence>(uintptr_t{19});
    for (int i = 0; i < 1000; ++i) Note("reuse-wait-end", other, VK_SUCCESS);
    Note("reset", fence, VK_SUCCESS, 12);
    Note("submit-end", fence, VK_SUCCESS, 12, 9);
    Note("reuse-wait-end", other, VK_SUCCESS);
    Note("reuse-wait-begin", fence, 0);
    VkDebugUtilsMessengerCallbackDataEXT data{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT};
    data.pMessage = "synthetic\nerror";
    send(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT, info.messageType, &data);
    Note("reuse-wait-end", fence, VK_ERROR_DEVICE_LOST);
    assert(error_count == 1 && errors[0].at == 1004);
    assert(std::strcmp(errors[0].text, "synthetic error") == 0);
    assert(count == 1005 && events[1004 % events.size()].result == VK_ERROR_DEVICE_LOST);
    const std::string large(2000, 'x');
    data.pMessage = large.c_str();
    for (int i = 1; i <= 20; ++i) {
        data.messageIdNumber = i;
        send(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, info.messageType, &data);
    }
    assert(warning_count == 20 && warnings[0].id == 1 && errors[0].id == 0);
    assert(std::strlen(warnings[0].text) == sizeof(Message::text) - 1);
    {
        std::lock_guard lock{gate};
        std::thread busy([] { Capture(0, 0, 0, nullptr); });
        busy.join();
    }
    assert(dropped == 1);
    Report();
    destroy(instance, listener, nullptr);
    vkDestroyInstance(instance, nullptr);
}
