// SPDX-License-Identifier: GPL-2.0-or-later
// Real Vulkan regression gate for selection lifetime across a partial preload.
// Uses the production PipelineSelection and ScopedPreloadSelection. The legacy
// arm retains the former success-only cleanup. Full cache-file/Archive migration
// is exercised by the separate database gate; no game shaders are embedded here.
#define VK_ENABLE_BETA_EXTENSIONS
#include <vulkan/vulkan.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <vector>

#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_preload.h"
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/elden_center_sample.h"
#include "shader_recompiler/elden_graphics_recovery.h"
#include "shader_recompiler/elden_spirv_diagnostics.h"
#include "shader_recompiler/elden_startup_optimizer.h"

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }

namespace {
constexpr size_t FragmentIndex = static_cast<size_t>(Shader::SwStage::Fragment);
constexpr size_t VertexIndex = static_cast<size_t>(Shader::SwStage::Vertex);
constexpr size_t TessControlIndex = static_cast<size_t>(Shader::SwStage::TessellationControl);
constexpr size_t TessEvalIndex = static_cast<size_t>(Shader::SwStage::TessellationEval);
// LoadComputePipeline explicitly stores its sole stage in slot zero.
constexpr size_t ComputeIndex = 0;
static_assert(Vulkan::FitsPushDescriptorSet(32, 32));
static_assert(!Vulkan::FitsPushDescriptorSet(33, 32));
static_assert(!Vulkan::FitsPushDescriptorSet(0, 0));
void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::abort();
    }
}
void VkCheck(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "FAIL: %s returned %d\n", operation, int(result));
        std::abort();
    }
}
std::vector<uint32_t> ReadSpv(const char* path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    Check(bool(stream), "open SPIR-V");
    const auto bytes = stream.tellg();
    Check(bytes >= 20 && bytes % 4 == 0, "SPIR-V size");
    std::vector<uint32_t> words(static_cast<size_t>(bytes) / 4);
    stream.seekg(0);
    stream.read(reinterpret_cast<char*>(words.data()), bytes);
    Check(bool(stream) && words[0] == 0x07230203, "SPIR-V contents");
    return words;
}

class Driver {
public:
    const bool gbuffer;
    VkDeviceSize vertex_bytes = 12;
    const uint32_t Width, Height;
    std::array<VkImage, 3> colors{};
    std::array<VkDeviceMemory, 3> color_memory{};
    std::array<VkImageView, 3> color_views{};
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkPhysicalDeviceMemoryProperties memory{};
    uint32_t family{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkBuffer data{}, readback{};
    VkDeviceMemory data_memory{}, readback_memory{}, image_memory{};
    void* data_map{};
    void* readback_map{};
    VkImage image{};
    VkImageView view{};
    VkRenderPass render_pass{};
    VkFramebuffer framebuffer{};
    std::array<VkDescriptorSetLayout, 2> set_layouts{};
    std::array<VkDescriptorSet, 2> sets{};
    VkDescriptorPool descriptor_pool{};
    VkPipelineLayout layout{};
    std::array<VkDescriptorSetLayout, 2> push_sets{};
    std::array<VkPipelineLayout, 2> push_layouts{};
    std::array<VkDescriptorUpdateTemplate, 2> push_templates{};
    PFN_vkCmdPushDescriptorSetWithTemplateKHR push_command{};
    std::array<VkShaderModule, 3> shaders{};

    Driver(const char* vertex, const char* fragment, const char* compute,
           std::optional<Shader::EldenStartup::CleanupMode> recovery={}, bool geometry=false)
        : gbuffer(geometry), Width(geometry ? 1280 : 8), Height(geometry ? 720 : 8) {
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr,
            "preload-lifetime-gate", 1, "test", 1, VK_API_VERSION_1_3};
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        VkCheck(vkCreateInstance(&ici, nullptr, &instance), "vkCreateInstance");
        uint32_t count = 0;
        VkCheck(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumerate devices");
        Check(count != 0, "Vulkan physical device available");
        std::vector<VkPhysicalDevice> devices(count);
        VkCheck(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate devices");
        physical = devices.front();
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        std::printf("Vulkan device: %s\n", properties.deviceName);
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        family = count;
        for (uint32_t i = 0; i < count; ++i) {
            const auto required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((families[i].queueFlags & required) == required) { family = i; break; }
        }
        Check(family != count, "graphics/compute queue");
        const float priority = 1.f;
        const VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            nullptr, 0, family, 1, &priority};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        VkPhysicalDeviceFeatures features{};
        vkGetPhysicalDeviceFeatures(physical, &features);
        Check(features.tessellationShader, "tessellation support");
        Check(features.sampleRateShading, "sample shading support");
        const VkPhysicalDeviceFeatures enabled{
            .robustBufferAccess = gbuffer ? VK_TRUE : VK_FALSE,
            .tessellationShader = VK_TRUE, .sampleRateShading = VK_TRUE};
        dci.pEnabledFeatures = &enabled;
        VkPhysicalDeviceRobustness2FeaturesEXT robust{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
        robust.robustBufferAccess2 = VK_TRUE;
        const VkPhysicalDeviceVulkan13Features enabled13{
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
            .pNext = gbuffer ? &robust : nullptr,
            .shaderDemoteToHelperInvocation = VK_TRUE};
        dci.pNext = &enabled13;
        const char* extensions[]{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME};
        dci.enabledExtensionCount = gbuffer ? 2 : 1;
        dci.ppEnabledExtensionNames = extensions;
        VkCheck(vkCreateDevice(physical, &dci, nullptr, &device), "vkCreateDevice");
        push_command = reinterpret_cast<PFN_vkCmdPushDescriptorSetWithTemplateKHR>(
            vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetWithTemplateKHR"));
        Check(push_command != nullptr, "push descriptor template supported");
        vkGetDeviceQueue(device, family, 0, &queue);
        const VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
        VkCheck(vkCreateCommandPool(device, &pci, nullptr, &pool), "command pool");
        const VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCheck(vkAllocateCommandBuffers(device, &cai, &command), "command buffer");
        MakeBuffer(64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                   data, data_memory, data_map);
        MakeBuffer(Width * Height * sizeof(float) * (gbuffer ? 4 : 1), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                   readback, readback_memory, readback_map);
        std::memset(data_map, 0, 64);
        const float stale_depth = .25f;
        std::memcpy(data_map, &stale_depth, sizeof(stale_depth));
        const VkDescriptorSetLayoutBinding uniform{1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        const VkDescriptorSetLayoutBinding storage{3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        for (uint32_t i = 0; i < 2; ++i) {
            const VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                nullptr, 0, 1, i ? &storage : &uniform};
            VkCheck(vkCreateDescriptorSetLayout(device, &sci, nullptr, &set_layouts[i]), "set layout");
        }
        const VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            nullptr, 0, 2, set_layouts.data(), 0, nullptr};
        VkCheck(vkCreatePipelineLayout(device, &lci, nullptr, &layout), "pipeline layout");
        for (uint32_t i = 0; i < 2; ++i) {
            const auto& binding = i == 0 ? uniform : storage;
            const VkDescriptorSetLayoutCreateInfo sci{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 1, &binding};
            VkCheck(vkCreateDescriptorSetLayout(device, &sci, nullptr, &push_sets[i]),
                    "push set layout");
            auto layouts = set_layouts;
            layouts[i] = push_sets[i];
            auto push_lci = lci;
            push_lci.pSetLayouts = layouts.data();
            VkCheck(vkCreatePipelineLayout(device, &push_lci, nullptr, &push_layouts[i]),
                    "push pipeline layout");
            const VkDescriptorUpdateTemplateEntry entry{
                binding.binding, 0, 1, binding.descriptorType, 0, sizeof(VkDescriptorBufferInfo)};
            const VkDescriptorUpdateTemplateCreateInfo update{
                VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, nullptr, 0, 1, &entry,
                VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR, VK_NULL_HANDLE,
                i == 0 ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE,
                push_layouts[i], i};
            VkCheck(vkCreateDescriptorUpdateTemplate(device, &update, nullptr, &push_templates[i]),
                    "push descriptor template");
        }
        const VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
        const VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            nullptr, 0, 2, 2, sizes};
        VkCheck(vkCreateDescriptorPool(device, &dpci, nullptr, &descriptor_pool), "descriptor pool");
        const VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            nullptr, descriptor_pool, 2, set_layouts.data()};
        VkCheck(vkAllocateDescriptorSets(device, &dai, sets.data()), "allocate sets");
        const VkDescriptorBufferInfo buffers[]{{data, 0, 16}, {data, 16, 16}};
        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = sets[i]; writes[i].dstBinding = i ? 3 : 1;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &buffers[i];
        }
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imci.imageType = VK_IMAGE_TYPE_2D; imci.format = VK_FORMAT_D32_SFLOAT;
        imci.extent = {Width, Height, 1}; imci.mipLevels = imci.arrayLayers = 1;
        imci.samples = VK_SAMPLE_COUNT_1_BIT; imci.tiling = VK_IMAGE_TILING_OPTIMAL;
        imci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkCheck(vkCreateImage(device, &imci, nullptr, &image), "depth image");
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, image, &requirements);
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            nullptr, requirements.size, MemoryType(requirements.memoryTypeBits, 0)};
        VkCheck(vkAllocateMemory(device, &mai, nullptr, &image_memory), "depth memory");
        VkCheck(vkBindImageMemory(device, image, image_memory, 0), "bind depth memory");
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = image; ivci.viewType = VK_IMAGE_VIEW_TYPE_2D; ivci.format = VK_FORMAT_D32_SFLOAT;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        VkCheck(vkCreateImageView(device, &ivci, nullptr, &view), "depth view");
        const VkAttachmentDescription attachment{0, VK_FORMAT_D32_SFLOAT, VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
        std::array<VkAttachmentDescription, 4> attachments{attachment};
        std::array<VkImageView, 4> views{view};
        std::array<VkAttachmentReference, 3> refs{};
        constexpr VkFormat formats[]{VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
        for (uint32_t i = 0; gbuffer && i < 3; ++i) {
            imci.format = formats[i];
            imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            VkCheck(vkCreateImage(device, &imci, nullptr, &colors[i]), "color image");
            vkGetImageMemoryRequirements(device, colors[i], &requirements);
            const VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
                requirements.size, MemoryType(requirements.memoryTypeBits, 0)};
            VkCheck(vkAllocateMemory(device, &alloc, nullptr, &color_memory[i]), "color memory");
            VkCheck(vkBindImageMemory(device, colors[i], color_memory[i], 0), "bind color");
            ivci.image = colors[i];
            ivci.format = formats[i];
            ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            VkCheck(vkCreateImageView(device, &ivci, nullptr, &color_views[i]), "color view");
            views[i+1] = color_views[i];
            attachments[i+1] = attachment;
            attachments[i+1].format = formats[i];
            refs[i] = {i+1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        }
        const VkAttachmentReference depth{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{}; subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.pDepthStencilAttachment = &depth;
        subpass.colorAttachmentCount = gbuffer ? 3 : 0;
        subpass.pColorAttachments = refs.data();
        VkSubpassDependency dependencies[]{
            {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
             0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0},
            {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
             VK_ACCESS_TRANSFER_READ_BIT, 0}};
        if (gbuffer) {
            dependencies[0].dstStageMask |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dependencies[0].dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            dependencies[1].srcStageMask |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dependencies[1].srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }
        const uint32_t target_count = gbuffer ? 4 : 1;
        const VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            nullptr, 0, target_count, attachments.data(), 1, &subpass, 2, dependencies};
        VkCheck(vkCreateRenderPass(device, &rpci, nullptr, &render_pass), "render pass");
        const VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            nullptr, 0, render_pass, target_count, views.data(), Width, Height, 1};
        VkCheck(vkCreateFramebuffer(device, &fci, nullptr, &framebuffer), "framebuffer");
        const char* files[]{vertex, fragment, compute};
        for (size_t i = 0; i < shaders.size(); ++i) {
            auto code = ReadSpv(files[i]);
            if (recovery && i<2) {
                const auto clean=Shader::EldenStartup::CleanModule(code,{},*recovery,true);
                if(!clean.output_valid)std::fprintf(stderr,"cleanup error: %s\n",clean.error.c_str());
                Check(clean.input_valid && clean.output_valid,"graphics SPIR-V cleanup validates");
                Check(clean.bindings_before==clean.bindings_after,"graphics bindings preserved");
                if(i==1) {
                    Check(clean.wide_products==1 && clean.integer_selects==1,"fragment exact integer rewrite");
                    for(size_t j=5;j<clean.words.size();j+=clean.words[j]>>16) {
                        if((clean.words[j]&65535)==17)Check(clean.words[j+1]!=11,"Int64 capability removed");
                        if((clean.words[j]&65535)==21)Check(clean.words[j+2]==32,"unused narrow and wide integer types removed");
                    }
                }
                code=clean.words;
            }
            const VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                nullptr, 0, code.size() * 4, code.data()};
            VkCheck(vkCreateShaderModule(device, &smci, nullptr, &shaders[i]), "shader module");
        }
    }

    ~Driver() {
        vkDeviceWaitIdle(device);
        for (auto shader : shaders) vkDestroyShaderModule(device, shader, nullptr);
        vkDestroyFramebuffer(device, framebuffer, nullptr);
        vkDestroyRenderPass(device, render_pass, nullptr);
        for (unsigned i = 0; gbuffer && i < 3; ++i) {
            vkDestroyImageView(device, color_views[i], nullptr);
            vkDestroyImage(device, colors[i], nullptr);
            vkFreeMemory(device, color_memory[i], nullptr);
        }
        vkDestroyImageView(device, view, nullptr);
        vkDestroyImage(device, image, nullptr); vkFreeMemory(device, image_memory, nullptr);
        vkDestroyDescriptorPool(device, descriptor_pool, nullptr);
        for (size_t i = 0; i < push_templates.size(); ++i) {
            vkDestroyDescriptorUpdateTemplate(device, push_templates[i], nullptr);
            vkDestroyPipelineLayout(device, push_layouts[i], nullptr);
            vkDestroyDescriptorSetLayout(device, push_sets[i], nullptr);
        }
        vkDestroyPipelineLayout(device, layout, nullptr);
        for (auto set : set_layouts) vkDestroyDescriptorSetLayout(device, set, nullptr);
        vkUnmapMemory(device, data_memory); vkUnmapMemory(device, readback_memory);
        vkDestroyBuffer(device, data, nullptr); vkDestroyBuffer(device, readback, nullptr);
        vkFreeMemory(device, data_memory, nullptr); vkFreeMemory(device, readback_memory, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr); vkDestroyInstance(instance, nullptr);
    }

    float Draw(const Vulkan::PipelineSelection& selection, bool disable_optimization=false,
               bool sample_shading=false, bool push=false) {
        std::array<VkPipelineShaderStageCreateInfo, 4> stages{};
        uint32_t count = 0;
        const auto add = [&](VkShaderStageFlagBits stage, VkShaderModule module) {
            if (module) stages[count++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                nullptr, 0, stage, module, "main", nullptr};
        };
        add(VK_SHADER_STAGE_VERTEX_BIT, selection.modules[VertexIndex]);
        add(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, selection.modules[TessControlIndex]);
        add(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, selection.modules[TessEvalIndex]);
        add(VK_SHADER_STAGE_FRAGMENT_BIT, selection.modules[FragmentIndex]);
        const bool rect = static_cast<bool>(selection.modules[TessControlIndex]);
        const VkVertexInputBindingDescription binding{0, 4, VK_VERTEX_INPUT_RATE_VERTEX};
        const VkVertexInputAttributeDescription attr{0, 0, VK_FORMAT_R32_SFLOAT, 0};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        if (gbuffer) {
            vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = 1;
            vi.pVertexBindingDescriptions = &binding;
            vi.pVertexAttributeDescriptions = &attr;
        }
        const VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            nullptr, 0, rect ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        const VkPipelineTessellationStateCreateInfo tess{
            VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, nullptr, 0, 3};
        const VkViewport viewport{0, 0, float(Width), float(Height), 0, 1};
        const VkRect2D scissor{{0, 0}, {Width, Height}};
        const VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            nullptr, 0, 1, &viewport, 1, &scissor};
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.polygonMode = VK_POLYGON_MODE_FILL; raster.cullMode = VK_CULL_MODE_NONE;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; raster.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ms.sampleShadingEnable = sample_shading;
        ms.minSampleShading = sample_shading ? 1.f : 0.f;
        VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        depth.depthTestEnable = depth.depthWriteEnable = VK_TRUE; depth.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        std::array<VkPipelineColorBlendAttachmentState, 3> writes{};
        for (auto& target : writes) target.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blend.attachmentCount = gbuffer ? 3 : 0;
        blend.pAttachments = writes.data();
        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pci.flags=disable_optimization?VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT:0;
        pci.stageCount = count; pci.pStages = stages.data(); pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia; pci.pViewportState = &vs; pci.pRasterizationState = &raster;
        pci.pTessellationState = rect ? &tess : nullptr;
        pci.pMultisampleState = &ms; pci.pDepthStencilState = &depth; pci.pColorBlendState = &blend;
        pci.layout = push ? push_layouts[0] : layout; pci.renderPass = render_pass;
        VkPipeline pipeline{};
        VkCheck(vkCreateGraphicsPipelines(device, {}, 1, &pci, nullptr, &pipeline), "graphics pipeline");
        Begin();
        VkClearValue clear[4]{}; clear[0].depthStencil.depth = 1.f;
        const VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            nullptr, render_pass, framebuffer, {{0, 0}, {Width, Height}}, gbuffer ? 4u : 1u, clear};
        vkCmdBeginRenderPass(command, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        if (push) {
            const VkDescriptorBufferInfo uniform{data, 0, 16};
            push_command(command, push_templates[0], push_layouts[0], 0, &uniform);
        } else {
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, sets.data(), 0, nullptr);
        }
        if (gbuffer) {
            const VkDeviceSize offset = 32;
            if (vertex_bytes)
                vkCmdBindVertexBuffers2(command, 0, 1, &data, &offset, &vertex_bytes, nullptr);
            else
                vkCmdBindVertexBuffers(command, 0, 1, &data, &offset);
        }
        vkCmdDraw(command, 3, 1, 0, 0);
        vkCmdEndRenderPass(command);
        const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
            {0, 0, 0}, {Width, Height, 1}};
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
        for (unsigned i = 0; gbuffer && i < 3; ++i) {
            auto color = region;
            color.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            color.bufferOffset = (i+1) * Width * Height * 4;
            vkCmdCopyImageToBuffer(command, colors[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback, 1, &color);
        }
        HostBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        Submit();
        float result{};
        std::memcpy(&result, static_cast<const char*>(readback_map) + (Width * 4 + 4) * 4, 4);
        if (rect) {
            const auto* pixels = static_cast<const float*>(readback_map);
            for (size_t i = 0; i < Width * Height; ++i) {
                Check(std::fabs(pixels[i] - .75f) < .00001f, "rectangle depth coverage");
            }
        }
        vkDestroyPipeline(device, pipeline, nullptr);
        return result;
    }

    uint32_t Dispatch(const Vulkan::PipelineSelection& selection, bool push=false) {
        std::memset(static_cast<char*>(data_map) + 16, 0, 16);
        VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_COMPUTE_BIT, selection.modules[ComputeIndex], "main", nullptr};
        pci.layout = push ? push_layouts[1] : layout;
        VkPipeline pipeline{};
        VkCheck(vkCreateComputePipelines(device, {}, 1, &pci, nullptr, &pipeline), "compute pipeline");
        Begin();
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        if (push) {
            const VkDescriptorBufferInfo storage{data, 16, 16};
            push_command(command, push_templates[1], push_layouts[1], 1, &storage);
        } else {
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, sets.data(), 0, nullptr);
        }
        vkCmdDispatch(command, 1, 1, 1);
        HostBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        Submit();
        uint32_t result{}; std::memcpy(&result, static_cast<const char*>(data_map) + 16, 4);
        vkDestroyPipeline(device, pipeline, nullptr);
        return result;
    }

private:
    uint32_t MemoryType(uint32_t mask, VkMemoryPropertyFlags required) {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((mask & (1u << i)) && (memory.memoryTypes[i].propertyFlags & required) == required) return i;
        Check(false, "required memory type"); return 0;
    }
    void MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& buffer,
                    VkDeviceMemory& allocation, void*& mapped) {
        const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            nullptr, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VkCheck(vkCreateBuffer(device, &bci, nullptr, &buffer), "buffer");
        VkMemoryRequirements r{}; vkGetBufferMemoryRequirements(device, buffer, &r);
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, r.size,
            MemoryType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        VkCheck(vkAllocateMemory(device, &mai, nullptr, &allocation), "buffer memory");
        VkCheck(vkBindBufferMemory(device, buffer, allocation, 0), "bind buffer");
        VkCheck(vkMapMemory(device, allocation, 0, VK_WHOLE_SIZE, 0, &mapped), "map buffer");
    }
    void Begin() {
        VkCheck(vkResetCommandBuffer(command, 0), "reset command");
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VkCheck(vkBeginCommandBuffer(command, &begin), "begin command");
    }
    void HostBarrier(VkPipelineStageFlags stage, VkAccessFlags access) {
        const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, access, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(command, stage, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    }
    void Submit() {
        VkCheck(vkEndCommandBuffer(command), "end command");
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
            0, nullptr, nullptr, 1, &command, 0, nullptr};
        VkCheck(vkQueueSubmit(queue, 1, &submit, {}), "queue submit");
        VkCheck(vkQueueWaitIdle(queue), "queue wait");
    }
};

void TestDepthRectangle(Driver& driver) {
    using Shader::Backend::SPIRV::AuxShaderType;
    using Shader::Backend::SPIRV::EmitAuxilaryTessShader;
    Shader::HwFragmentRuntimeInfo stale{};
    stale.num_inputs = 1;
    stale.inputs[0].param_index = 1;
    const auto compile = [&](AuxShaderType type) {
        const auto words = EmitAuxilaryTessShader(type, stale, true);
        Check(words[1] == 0x00010300u, "position-only module uses SPIR-V 1.3");
        const spvtools::SpirvTools validator(SPV_ENV_VULKAN_1_1);
        Check(validator.Validate(words), "position-only tessellation validates at Vulkan 1.1");
        for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
            Check((words[i] & 65535) != 71 || (words[i] >> 16) < 4 || words[i + 2] != 30,
                  "depth tessellation ignores stale fragment locations");
        }
        const VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            nullptr, 0, words.size() * sizeof(uint32_t), words.data()};
        VkShaderModule module{};
        VkCheck(vkCreateShaderModule(driver.device, &ci, nullptr, &module), "rectangle module");
        return module;
    };
    const auto tcs = compile(AuxShaderType::RectListTCS);
    const auto tes = compile(AuxShaderType::PassthroughTES);
    Vulkan::PipelineSelection selection{};
    selection.modules[VertexIndex] = driver.shaders[0];
    selection.modules[TessControlIndex] = tcs;
    selection.modules[TessEvalIndex] = tes;
    Check(std::fabs(driver.Draw(selection) - .75f) < .00001f, "depth-only tessellation result");
    vkDestroyShaderModule(driver.device, tes, nullptr);
    vkDestroyShaderModule(driver.device, tcs, nullptr);
    std::puts("PASS: production position-only rectangle stages ignore stale varyings and preserve all 64 depth pixels");
}

void TestCenteredSample(Driver& driver, const char* vertex, const char* fragment) {
    const auto source = ReadSpv(fragment);
    const auto centered = Shader::EldenGraphics::CenterSampleInterpolation(source);
    const spvtools::SpirvTools validator(SPV_ENV_VULKAN_1_3);
    Check(!centered.empty() && validator.Validate(centered), "centered module validates");
    const auto before = Shader::EldenDiagnostics::InspectFragment(source);
    const auto after = Shader::EldenDiagnostics::InspectFragment(centered);
    Check(before.sample_decorations == 2 && before.sample_rate && before.demotes == 2,
          "baseline uses two sample inputs and keeps two coverage tests");
    Check(after.sample_decorations == 0 && !after.sample_rate && after.demotes == before.demotes,
          "drop per-sample linkage while preserving both coverage tests");
    Check(Shader::EldenGraphics::CenterSampleInterpolation(ReadSpv(vertex)).empty(),
          "never rewrite a non-fragment module");
    auto sample_id = source;
    sample_id.insert(sample_id.end(), {4u << 16 | 71u, 1u, 11u, 18u});
    Check(Shader::EldenGraphics::CenterSampleInterpolation(sample_id).empty(),
          "refuse any explicit SampleId use");
    auto subgroup = source;
    subgroup.insert(subgroup.begin() + 5, {2u << 16 | 17u, 68u});
    Check(Shader::EldenGraphics::CenterSampleInterpolation(subgroup).empty(),
          "refuse subgroup-sensitive sample shaders");
    Check(Shader::EldenGraphics::MayDropWave64(centered, 32),
          "native subgroup width allowed for a lane-independent module");
    Check(!Shader::EldenGraphics::MayDropWave64(subgroup, 32),
          "native subgroup width cannot replace a lane-sensitive module's wave");

    const auto make = [&](const std::vector<uint32_t>& words) {
        const VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            nullptr, 0, words.size() * sizeof(uint32_t), words.data()};
        VkShaderModule module{};
        VkCheck(vkCreateShaderModule(driver.device, &ci, nullptr, &module), "coverage test module");
        return module;
    };
    const auto vs = make(ReadSpv(vertex));
    const auto fs = make(source);
    const auto centered_fs = make(centered);
    Vulkan::PipelineSelection selection{};
    selection.modules[VertexIndex] = vs;
    selection.modules[FragmentIndex] = fs;
    driver.Draw(selection, false, true);
    std::vector<float> expected(driver.Width * driver.Height);
    std::memcpy(expected.data(), driver.readback_map, expected.size() * sizeof(float));
    Check(std::ranges::count(expected, 1.f) > 0 && std::ranges::count(expected, .75f) > 0,
          "coverage test includes both drawn pixels and cleared pixels");
    selection.modules[FragmentIndex] = centered_fs;
    Check(driver.gbuffer && !before.PixelRateSafe() && after.PixelRateSafe(), "module proof");
    // Isolate the pipeline state change using identical SPIR-V in both draws.
    driver.Draw(selection, false, true);
    const auto pixels = expected.size();
    Check(std::memcmp(expected.data(), driver.readback_map, pixels * 4) == 0,
          "coverage and depth match for all pixels");
    std::vector<uint32_t> reference(4 * pixels);
    std::memcpy(reference.data(), driver.readback_map, reference.size() * 4);
    for (unsigned i = 1; i <= 3; ++i) {
        const auto first = reference.begin() + pixels * i;
        Check(std::count(first, first + pixels, 0u) == std::count(expected.begin(), expected.end(), 1.f),
              "every color target has the same coverage as depth");
    }
    driver.Draw(selection, false, !after.PixelRateSafe());
    Check(std::memcmp(reference.data(), driver.readback_map, reference.size() * 4) == 0,
          "single sample G-buffer must be bit identical");
    std::puts("PASS: 1280x720, three packed G-buffer colors and depth match with sample shading on/off");
    // The first two offsets are zero. The next allocation begins exactly
    // at byte 40 and must never be fetched as the third depth offset.
    const float neighbor = .125f;
    std::memcpy(static_cast<char*>(driver.data_map) + 40, &neighbor, sizeof(neighbor));
    driver.vertex_bytes = 0;
    driver.Draw(selection);
    Check(std::memcmp(reference.data(), driver.readback_map, pixels * 4) != 0,
          "unbounded vertex input must reproduce adjacent data exposure");
    driver.vertex_bytes = Vulkan::EldenWork::VertexBytes(32, 0, 8);
    driver.Draw(selection);
    Check(std::memcmp(reference.data(), driver.readback_map, reference.size() * 4) == 0,
          "bounded vertex input must preserve depth and all three targets");
    std::puts("PASS: adjacent allocation changed unbounded depth only, bounded 720p readback exact");
    vkDestroyShaderModule(driver.device, centered_fs, nullptr);
    vkDestroyShaderModule(driver.device, fs, nullptr);
    vkDestroyShaderModule(driver.device, vs, nullptr);
    std::puts("PASS: single-sample center interpolation preserves both demotes and exact depth coverage");
}

[[gnu::noinline]] void PopulateFetchShader(Vulkan::PipelineSelection& selection) {
    selection.fetch_shader.emplace().attributes.emplace_back();
}

// The production cache holds the selection outside the preload attempt.
// Keeping this boundary also avoids GCC's false positive on the inactive
// fetch-shader payload when several scoped resets are inlined into the fixture.
template <bool Fixed, typename Attempt>
[[gnu::noinline]] void RunPreloadAttempt(Vulkan::PipelineSelection& selection, Attempt attempt) {
    if constexpr (Fixed) {
        Vulkan::ScopedPreloadSelection scope{selection};
        attempt(selection);
    } else {
        attempt(selection);
    }
}

template <bool Fixed>
float Sequence(Driver& driver) {
    Vulkan::PipelineSelection selection{};
    Shader::Info vertex{}, fragment{}, compute{};
    vertex.hw_stage = Shader::HwStage::Vertex;
    vertex.sw_stage = Shader::SwStage::Vertex;
    fragment.hw_stage = Shader::HwStage::Fragment;
    fragment.sw_stage = Shader::SwStage::Fragment;
    compute.hw_stage = Shader::HwStage::Compute;
    compute.sw_stage = Shader::SwStage::Compute;
    const auto clean_after_success = [](Vulkan::PipelineSelection& current) {
        if constexpr (!Fixed) {
            current.infos.fill(nullptr); current.modules.fill(nullptr);
            current.fetch_shader.reset();
        }
    };
    // Valid warm entries, then an entry that resolves FS but fails on a later stage.
    for (int warm = 0; warm < 2; ++warm) {
        RunPreloadAttempt<Fixed>(selection, [&](auto& current) {
            current.infos[FragmentIndex] = &fragment;
            current.modules[FragmentIndex] = driver.shaders[1];
            current.infos[VertexIndex] = &vertex;
            current.modules[VertexIndex] = driver.shaders[0];
            Check(std::fabs(driver.Draw(current) - .25f) < .00001f, "valid warm graphics output");
            clean_after_success(current);
        });
    }
    RunPreloadAttempt<Fixed>(selection, [&](auto& current) {
        current.infos[FragmentIndex] = &fragment;
        current.modules[FragmentIndex] = driver.shaders[1];
        PopulateFetchShader(current);
        // A later metadata/binary lookup fails and skips the legacy cleanup.
    });
    float depth = 0;
    RunPreloadAttempt<Fixed>(selection, [&](auto& current) {
        // This key has no FS hash, exactly the skipped-slot condition in preload.
        current.infos[VertexIndex] = &vertex;
        current.modules[VertexIndex] = driver.shaders[0];
        if constexpr (Fixed) {
            Check(!current.modules[FragmentIndex] && !current.infos[FragmentIndex] &&
                      !current.fetch_shader,
                  "partial preload cannot leak into depth-only selection");
        }
        depth = driver.Draw(current);
        clean_after_success(current);
    });
    RunPreloadAttempt<Fixed>(selection, [&](auto& current) {
        current.infos[ComputeIndex] = &compute;
        current.modules[ComputeIndex] = driver.shaders[2];
        Check(driver.Dispatch(current) == 0x4291a55au, "compute SSBO output after graphics/failure/depth");
        clean_after_success(current);
    });
    for (size_t i = 0; i < selection.modules.size(); ++i)
        Check(!selection.modules[i] && !selection.infos[i], "no stages outlive their preload attempt");
    Check(!selection.fetch_shader, "fetch shader reset");
    return depth;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 7) {
        std::fprintf(stderr, "usage: %s depth.vert.spv stale.frag.spv compute.comp.spv integer.frag.spv center.vert.spv center.frag.spv\n", argv[0]);
        return 2;
    }
    Driver driver(argv[1], argv[2], argv[3]);
    TestDepthRectangle(driver);
    {
        Driver geometry(argv[1], argv[2], argv[3], {}, true);
        TestCenteredSample(geometry, argv[5], argv[6]);
    }
    const float legacy = Sequence<false>(driver);
    const float fixed = Sequence<true>(driver);
    Check(std::fabs(legacy - .25f) < .00001f, "legacy stale FS must reproduce the incorrect depth");
    Check(std::fabs(fixed - .75f) < .00001f, "transactional selection must preserve depth-only output");
    Check(legacy != fixed, "regression oracle must distinguish policies");
    std::puts("PASS: real Vulkan warm/partial-preload/depth/compute sequence; legacy stale-stage error reproduced");
    using Mode=Shader::EldenStartup::CleanupMode;
    for (const auto mode:{Mode::CanonicalInteger,Mode::ExpandedInteger,Mode::LegacySpirv}) {
        // Int64 is deliberately NOT enabled on the VkDevice. A successful
        // pipeline and exact depth verify the actual rewritten integer path.
        Driver recovered(argv[1],argv[4],argv[3],mode);
        Check(std::fabs(Sequence<true>(recovered)-.75f)<.00001f,"recovered depth-only output");
        Vulkan::PipelineSelection selection{};
        selection.modules[VertexIndex]=recovered.shaders[0];
        selection.modules[FragmentIndex]=recovered.shaders[1];
        Check(std::fabs(recovered.Draw(selection,true)-.25f)<.00001f,
              "graphics no-opt fallback retains linked varying, UBO and depth result");
        Check(std::fabs(recovered.Draw(selection, false, false, true)-.25f)<.00001f,
              "canonical graphics module also reads the same UBO through a push template");
        Vulkan::PipelineSelection compute{};
        compute.modules[ComputeIndex] = recovered.shaders[2];
        Check(recovered.Dispatch(compute, true) == 0x4291a55au,
              "compute push template preserves the SSBO result");
        std::printf("PASS: graphics recovery mode %u linked VS/FS, original depth and uniform readback, no Int64 feature\n",unsigned(mode));
    }
}
