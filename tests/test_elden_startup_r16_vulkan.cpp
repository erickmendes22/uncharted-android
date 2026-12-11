// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic, NOT a dump of the guest shader. Reproduce the descriptor shape,
// explicit R16 format, and capability policy from the Qualcomm failure.
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>
#include "shader_recompiler/elden_startup_spirv.h"
#include "shader_recompiler/elden_startup_optimizer.h"
#include "shader_recompiler/elden_startup_capture.h"

static void Check(VkResult r) {
    if (r != VK_SUCCESS) { std::fprintf(stderr,"Vulkan error %d\n",int(r)); std::abort(); }
}
int main(int argc,char** argv) {
    assert(argc==3 || argc==4);
    const std::string mode=argc==4?argv[3]:"";
    const bool integer=!mode.empty();
    std::ifstream file(argv[1],std::ios::binary|std::ios::ate);
    const auto bytes=file.tellg();
    assert(bytes>0 && std::streamoff(bytes)%4==0);
    std::vector<uint32_t> words(size_t(bytes)/4);
    file.seekg(0); file.read(reinterpret_cast<char*>(words.data()),std::streamsize(bytes));
    assert(file.good());
    if(!integer) {
    const auto original=words;
    // Inject the same unnecessary capabilities declared by the old emitter.
    words.insert(words.begin()+5,{(2u<<16)|17u,55,(2u<<16)|17u,56});
    assert(Shader::EldenStartup::TrimImageCapabilities(words));
    assert(words==original); // all executable instructions and required caps unchanged
    // Mimic the production emitter's unconditional integer/image capabilities and
    // dead arithmetic declarations. The R16 image and two buffers remain live.
    for (uint32_t cap : {11u,22u,39u,43u,44u,50u,4448u,4433u})
        words.insert(words.begin()+5,{(2u<<16)|17u,cap});
    size_t first_func=5;
    while(first_func<words.size() && (words[first_func]&0xffffu)!=54) first_func+=words[first_func]>>16;
    assert(first_func<words.size());
    for(uint32_t width : {8u,16u,64u}) {
        const uint32_t type=words[3]++, constant=words[3]++;
        std::vector<uint32_t> dead{(4u<<16)|21u,type,width,0,
            ((width==64?5u:4u)<<16)|43u,type,constant,1};
        if(width==64) dead.push_back(0);
        words.insert(words.begin()+first_func,dead.begin(),dead.end());
        first_func+=dead.size();
    }
    const auto polluted_words=words.size();
    const auto cleaned=Shader::EldenStartup::CleanModule(words,{false,false,true});
    if(!cleaned.output_valid)std::fprintf(stderr,"cleanup failed: %s\n",cleaned.error.c_str());
    assert(cleaned.input_valid && cleaned.output_valid && cleaned.words.size()<polluted_words);
    assert(cleaned.removed_caps==8);
    for(size_t i=5;i<cleaned.words.size();) {
        if((cleaned.words[i]&0xffffu)==17) {
            const auto cap=cleaned.words[i+1];
            assert(cap!=11&&cap!=22&&cap!=39&&cap!=43&&cap!=44&&cap!=50&&cap!=4448&&cap!=4433);
        }
        i+=cleaned.words[i]>>16;
    }
    // A live 64-bit storage write must keep Int64. Validate this separate
    // case, not just the removal case. All live interface data is preserved.
    const char* live_assembly=R"spv(
OpCapability Shader
OpCapability Int64
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main" %buf
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %block Block
OpMemberDecorate %block 0 Offset 0
OpDecorate %buf DescriptorSet 0
OpDecorate %buf Binding 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%u32 = OpTypeInt 32 0
%u64 = OpTypeInt 64 0
%zero = OpConstant %u32 0
%value = OpConstant %u64 1234567890123
%block = OpTypeStruct %u64
%ptr = OpTypePointer StorageBuffer %block
%element = OpTypePointer StorageBuffer %u64
%buf = OpVariable %ptr StorageBuffer
%main = OpFunction %void None %fn
%entry = OpLabel
%address = OpAccessChain %element %buf %zero
OpStore %address %value
OpReturn
OpFunctionEnd
)spv";
    spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
    std::vector<uint32_t> live;
    assert(tools.Assemble(live_assembly,&live));
    const auto live_clean=Shader::EldenStartup::CleanModule(live);
    assert(live_clean.input_valid && live_clean.output_valid);
    auto without_int64=live_clean.words;
    assert(Shader::EldenStartup::RemoveCapability(without_int64,11));
    assert(!tools.Validate(without_int64));
    auto invalid=words; invalid[0]=0;
    assert(!Shader::EldenStartup::CleanModule(invalid).input_valid);
    const auto encoded=Shader::EldenStartup::EncodeFailureModule(words);
    assert(encoded.size()==((words.size()*4+2)/3)*4);
    assert(Shader::EldenStartup::EncodeFailureModule(invalid).empty());
    std::ofstream capture(std::string(argv[2])+".capture");
    constexpr size_t chunk=384;
    const auto parts=(encoded.size()+chunk-1)/chunk;
    capture<<"Elden startup SPV capture: words="<<words.size()<<" base64_chars="<<encoded.size()<<" buffers=2 images=1\n";
    for(size_t i=0;i<parts;++i) capture<<"Elden startup SPV "<<i+1<<"/"<<parts<<" "<<encoded.substr(i*chunk,chunk)<<"\n";
    capture.close();
    std::ofstream raw(std::string(argv[2])+".original",std::ios::binary);
    raw.write(reinterpret_cast<const char*>(words.data()),std::streamsize(words.size()*4));raw.close();
    std::printf("PASS: Vulkan-valid startup cleanup %zu -> %zu words, %u optional capabilities removed, live Int64 retained\n",
        polluted_words,cleaned.words.size(),cleaned.removed_caps);
    words=cleaned.words;
    } else {
        using Mode=Shader::EldenStartup::CleanupMode;
        assert(mode=="canonical" || mode=="expanded" || mode=="legacy");
        const auto selected=mode=="canonical"?Mode::CanonicalInteger:
                            mode=="expanded"?Mode::ExpandedInteger:Mode::LegacySpirv;
        const auto clean=Shader::EldenStartup::CleanModule(words,{},selected);
        if(!clean.output_valid)std::fprintf(stderr,"integer cleanup failed: %s\n",clean.error.c_str());
        assert(clean.input_valid && clean.output_valid);
        assert(clean.wide_products==1 && clean.integer_selects==1);
        assert(clean.expanded_products==(mode=="canonical"?0u:1u));
        assert(clean.bindings_before==4 && clean.bindings_after==3);
        assert(clean.words[1]==(mode=="legacy"?0x00010300u:words[1]));
        unsigned extended_products=0;
        for(size_t i=5;i<clean.words.size();) {
            const auto op=clean.words[i]&65535;
            const auto n=clean.words[i]>>16;
            assert(n && n<=clean.words.size()-i);
            if(op==17)assert(clean.words[i+1]!=11); // no Int64 capability
            if(op==21)assert(clean.words[i+2]!=64); // no 64-bit integer types
            if(op==151)++extended_products;
            i+=n;
        }
        assert(extended_products==(mode=="canonical"?1u:0u));
        std::printf("PASS: %s rewrite wide=%u selects=%u expanded=%u bindings=%u->%u words=%zu->%zu; no Int64\n",
                    mode.c_str(),clean.wide_products,clean.integer_selects,clean.expanded_products,
                    clean.bindings_before,clean.bindings_after,words.size(),clean.words.size());
        words=clean.words;
    }
    std::ofstream out(argv[2],std::ios::binary);
    out.write(reinterpret_cast<const char*>(words.data()),std::streamsize(words.size()*4));
    out.close(); assert(out.good());

    constexpr uint32_t W=64,N=W*W;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion=VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo=&app;
    VkInstance inst{}; Check(vkCreateInstance(&ici,nullptr,&inst));
    uint32_t count=0; Check(vkEnumeratePhysicalDevices(inst,&count,nullptr)); assert(count);
    std::vector<VkPhysicalDevice> phys(count); Check(vkEnumeratePhysicalDevices(inst,&count,phys.data()));
    VkPhysicalDevice pd=phys.front();
    VkPhysicalDeviceFeatures available{}; vkGetPhysicalDeviceFeatures(pd,&available);
    assert(available.shaderStorageImageExtendedFormats);
    VkFormatProperties fp{}; vkGetPhysicalDeviceFormatProperties(pd,VK_FORMAT_R16_UNORM,&fp);
    assert(fp.optimalTilingFeatures&VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    vkGetPhysicalDeviceQueueFamilyProperties(pd,&count,nullptr);
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(pd,&count,queues.data());
    uint32_t family=0; while(family<count && !(queues[family].queueFlags&VK_QUEUE_COMPUTE_BIT))++family;
    assert(family<count);
    float priority=1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueFamilyIndex=family;
    qi.queueCount=1; qi.pQueuePriorities=&priority;
    VkPhysicalDeviceFeatures enabled{}; enabled.shaderStorageImageExtendedFormats=VK_TRUE;
    VkPhysicalDeviceVulkan11Features vk11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if(integer) {
        assert(available.shaderInt16);
        enabled.shaderInt16=VK_TRUE;
        vk11.storageBuffer16BitAccess=VK_TRUE;
    }
    // Int64 deliberately disabled: the transformed integer variant must not need it.
    // Formatless read/write deliberately NOT enabled.
    VkPhysicalDeviceVulkan13Features vk13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    vk13.maintenance4=VK_TRUE;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dc.queueCreateInfoCount=1;
    vk11.pNext=&vk13;
    dc.pNext=integer?static_cast<const void*>(&vk11):static_cast<const void*>(&vk13);
    dc.pQueueCreateInfos=&qi; dc.pEnabledFeatures=&enabled;
    VkDevice dev{}; Check(vkCreateDevice(pd,&dc,nullptr,&dev));
    VkQueue queue{}; vkGetDeviceQueue(dev,family,0,&queue);
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(pd,&mp);
    auto allocate=[&](VkMemoryRequirements req,VkMemoryPropertyFlags flags){
        uint32_t i=0; while(i<mp.memoryTypeCount &&
            (!(req.memoryTypeBits&(1u<<i)) || (mp.memoryTypes[i].propertyFlags&flags)!=flags))++i;
        assert(i<mp.memoryTypeCount);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize=req.size;
        ai.memoryTypeIndex=i; VkDeviceMemory m{}; Check(vkAllocateMemory(dev,&ai,nullptr,&m)); return m;
    };
    std::array<VkBuffer,3> buffers{}; std::array<VkDeviceMemory,3> mem{};
    for(unsigned i=0;i<3;++i){
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size=N*(i==2?2:4);
        bi.usage=i==2?VK_BUFFER_USAGE_TRANSFER_DST_BIT:VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        Check(vkCreateBuffer(dev,&bi,nullptr,&buffers[i]));
        VkMemoryRequirements req{}; vkGetBufferMemoryRequirements(dev,buffers[i],&req);
        mem[i]=allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        Check(vkBindBufferMemory(dev,buffers[i],mem[i],0));
    }
    const auto value=[](uint32_t i){return (i*7919u+17u)&65535u;};
    const auto expected=[&](uint32_t i) {
        const auto v=value(i);
        if(!integer)return v;
        const uint64_t product=uint64_t(v)*0xfffffff1u;
        return (v&1u)?uint32_t(product):uint32_t(product>>32);
    };
    void* ptr=nullptr; Check(vkMapMemory(dev,mem[0],0,VK_WHOLE_SIZE,0,&ptr));
    for(uint32_t i=0;i<N;++i) static_cast<uint32_t*>(ptr)[i]=value(i);
    vkUnmapMemory(dev,mem[0]);
    VkImageCreateInfo im{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; im.imageType=VK_IMAGE_TYPE_2D;
    im.format=VK_FORMAT_R16_UNORM; im.extent={W,W,1}; im.mipLevels=1; im.arrayLayers=1;
    im.samples=VK_SAMPLE_COUNT_1_BIT; im.tiling=VK_IMAGE_TILING_OPTIMAL;
    im.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage image{}; Check(vkCreateImage(dev,&im,nullptr,&image));
    VkMemoryRequirements req{}; vkGetImageMemoryRequirements(dev,image,&req);
    VkDeviceMemory image_mem=allocate(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkBindImageMemory(dev,image,image_mem,0));
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image=image;
    vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=im.format; vi.subresourceRange=range;
    VkImageView view{}; Check(vkCreateImageView(dev,&vi,nullptr,&view));
    std::array<VkDescriptorSetLayoutBinding,3> bindings{};
    for(uint32_t i=0;i<3;++i) bindings[i]={i,i==2?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount=3; li.pBindings=bindings.data(); VkDescriptorSetLayout layout{};
    Check(vkCreateDescriptorSetLayout(dev,&li,nullptr,&layout));
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount=1; pli.pSetLayouts=&layout; VkPipelineLayout pl{};
    Check(vkCreatePipelineLayout(dev,&pli,nullptr,&pl));
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize=words.size()*4; smi.pCode=words.data(); VkShaderModule sm{};
    Check(vkCreateShaderModule(dev,&smi,nullptr,&sm));
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; cpi.stage.module=sm; cpi.stage.pName="main"; cpi.layout=pl;
    VkPipeline pipeline{}; Check(vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&cpi,nullptr,&pipeline));
    const VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,2},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets=1; dpi.poolSizeCount=2; dpi.pPoolSizes=sizes; VkDescriptorPool dp{};
    Check(vkCreateDescriptorPool(dev,&dpi,nullptr,&dp));
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool=dp; dai.descriptorSetCount=1; dai.pSetLayouts=&layout; VkDescriptorSet set{};
    Check(vkAllocateDescriptorSets(dev,&dai,&set));
    VkDescriptorBufferInfo binfo[]={{buffers[0],0,VK_WHOLE_SIZE},{buffers[1],0,VK_WHOLE_SIZE}};
    VkDescriptorImageInfo iinfo{VK_NULL_HANDLE,view,VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet,3> writes{};
    for(uint32_t i=0;i<3;++i){
        auto& w=writes[i]; w.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet=set;
        w.dstBinding=i; w.descriptorCount=1; w.descriptorType=bindings[i].descriptorType;
        if(i==2)w.pImageInfo=&iinfo;else w.pBufferInfo=&binfo[i];
    }
    vkUpdateDescriptorSets(dev,3,writes.data(),0,nullptr);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.queueFamilyIndex=family;
    VkCommandPool pool{}; Check(vkCreateCommandPool(dev,&pci,nullptr,&pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool=pool;
    cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount=1; VkCommandBuffer cmd{};
    Check(vkAllocateCommandBuffers(dev,&cai,&cmd));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; Check(vkBeginCommandBuffer(cmd,&begin));
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; ib.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout=VK_IMAGE_LAYOUT_GENERAL; ib.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED; ib.image=image; ib.subresourceRange=range;
    ib.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0,0,nullptr,0,nullptr,1,&ib);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&set,0,nullptr);
    vkCmdDispatch(cmd,W/8,W/8,1);
    ib.oldLayout=VK_IMAGE_LAYOUT_GENERAL; ib.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT; ib.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,0,nullptr,0,nullptr,1,&ib);
    VkBufferImageCopy copy{}; copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    copy.imageExtent={W,W,1}; vkCmdCopyImageToBuffer(cmd,image,ib.newLayout,buffers[2],1,&copy);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|
        VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT,0,1,&mb,0,nullptr,0,nullptr);
    Check(vkEndCommandBuffer(cmd)); VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount=1; si.pCommandBuffers=&cmd; Check(vkQueueSubmit(queue,1,&si,VK_NULL_HANDLE));
    Check(vkQueueWaitIdle(queue));
    Check(vkMapMemory(dev,mem[1],0,VK_WHOLE_SIZE,0,&ptr));
    for(uint32_t i=0;i<N;++i) assert(static_cast<uint32_t*>(ptr)[i]==expected(i));
    vkUnmapMemory(dev,mem[1]);
    Check(vkMapMemory(dev,mem[2],0,VK_WHOLE_SIZE,0,&ptr));
    for(uint32_t i=0;i<N;++i) assert(static_cast<uint16_t*>(ptr)[i]==(expected(i)&65535u));
    vkUnmapMemory(dev,mem[2]);
    vkDestroyCommandPool(dev,pool,nullptr); vkDestroyDescriptorPool(dev,dp,nullptr);
    vkDestroyPipeline(dev,pipeline,nullptr); vkDestroyShaderModule(dev,sm,nullptr);
    vkDestroyPipelineLayout(dev,pl,nullptr); vkDestroyDescriptorSetLayout(dev,layout,nullptr);
    vkDestroyImageView(dev,view,nullptr); vkDestroyImage(dev,image,nullptr); vkFreeMemory(dev,image_mem,nullptr);
    for(unsigned i=0;i<3;++i){vkDestroyBuffer(dev,buffers[i],nullptr);vkFreeMemory(dev,mem[i],nullptr);}
    vkDestroyDevice(dev,nullptr); vkDestroyInstance(inst,nullptr);
    std::puts("PASS: synthetic R16_UNORM compute pipeline with formatless features disabled; 4096 exact 16-bit image writes and 4096 storage-buffer outputs");
}
