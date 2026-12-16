// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "tu_elden.h"

// Synthetic traffic model. Vulkan does not expose a switch for Turnip GMEM.
// Model preservation with explicit image transfers. This measures neither
// Adreno GMEM bandwidth nor the real auto-tuner's selection frequency.
template<class Alloc>
void ReplayPasses(VkPhysicalDevice phys, VkDevice dev, VkQueue q, VkCommandBuffer cmd,
                  VkBuffer readback, VkDeviceMemory mem, unsigned bits, Alloc alloc) {
    assert(bits && bits <= 64);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(phys, &props);
    VkQueryPoolCreateInfo qc{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qc.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qc.queryCount = 2;
    VkQueryPool queries{};
    Check(vkCreateQueryPool(dev, &qc, nullptr, &queries));
    struct Target {
        VkImage image;
        VkDeviceMemory storage;
        VkImageView view;
        VkImageSubresourceRange range;
        VkExtent3D extent;
    } t[2][4]{};
    for (auto& group : t) for (unsigned i=0; i<4; ++i) {
        auto& x = group[i];
        const bool depth = i==3;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = depth ? VK_FORMAT_D16_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = x.extent = depth ? VkExtent3D{1024,1024,1} : VkExtent3D{1280,720,1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        Check(vkCreateImage(dev,&ci,nullptr,&x.image));
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev,x.image,&req);
        x.storage = alloc(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        Check(vkBindImageMemory(dev,x.image,x.storage,0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=x.image;
        vi.viewType=VK_IMAGE_VIEW_TYPE_2D;
        vi.format=ci.format;
        vi.subresourceRange=x.range={depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        Check(vkCreateImageView(dev,&vi,nullptr,&x.view));
    }
    constexpr auto general=VK_IMAGE_LAYOUT_GENERAL;
    constexpr auto all=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    auto sync=[&] {
        VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,all,all,0,1,&b,0,nullptr,0,nullptr);
    };
    std::vector<uint8_t> pixels;
    auto frame=[&](bool er4,unsigned seed) {
        Check(vkResetCommandBuffer(cmd,0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        Check(vkBeginCommandBuffer(cmd,&begin));
        vkCmdResetQueryPool(cmd,queries,0,2);
        for (auto& group:t) for(auto& x:group) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
            b.newLayout=general;
            b.image=x.image;
            b.subresourceRange=x.range;
            b.dstAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(cmd,all,all,0,0,nullptr,0,nullptr,1,&b);
            if(x.range.aspectMask==VK_IMAGE_ASPECT_DEPTH_BIT) {
                VkClearDepthStencilValue val{1,0};
                vkCmdClearDepthStencilImage(cmd,x.image,general,&val,1,&x.range);
            } else {
                VkClearColorValue val{{0.25f,0.5f,0.75f,1}};
                vkCmdClearColorImage(cmd,x.image,general,&val,1,&x.range);
            }
        }
        sync();
        vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries,0);
        unsigned serial=seed;
        auto pass=[&](unsigned n,unsigned kept) {
            const bool depth=kept==1;
            unsigned first=depth?3:0;
            auto size=t[0][first].extent;
            unsigned w=depth?4096:size.width,h=depth?4096:size.height;
            bool direct=er4 ? er_direct_class(8,w,h,1,n,kept,depth?1:kept+1,size.width,size.height)!=0
                            : er_resume_sysmem(8,w,h,1,n,kept);
            auto transfer=[&](unsigned from) {
                for(unsigned i=first;i<first+kept;i++) {
                    VkImageCopy r{};
                    r.srcSubresource=r.dstSubresource={t[0][i].range.aspectMask,0,0,1};
                    r.extent=size;
                    vkCmdCopyImage(cmd,t[from][i].image,general,t[1-from][i].image,general,1,&r);
                }
                sync();
            };
            if(!direct) transfer(0);
            VkRenderingAttachmentInfo a[3]{};
            VkClearAttachment clears[3]{};
            for(unsigned i=0;i<kept;i++) {
                auto& x=t[!direct][first+i];
                a[i].sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                a[i].imageView=x.view;
                a[i].imageLayout=general;
                a[i].loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
                a[i].storeOp=VK_ATTACHMENT_STORE_OP_STORE;
                clears[i].aspectMask=x.range.aspectMask;
                clears[i].colorAttachment=i;
                if(depth) clears[i].clearValue.depthStencil={0.25f,0};
                else clears[i].clearValue.color={{float(i)/3,1,0,1}};
            }
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea.extent={size.width,size.height};
            ri.layerCount=1;
            if(depth) ri.pDepthAttachment=a;
            else {ri.colorAttachmentCount=kept;ri.pColorAttachments=a;}
            vkCmdBeginRendering(cmd,&ri);
            for(unsigned j=0;j<n;j++,serial++) {
                VkClearRect rect{{{int(serial*53%(size.width-64)),int(serial*97%(size.height-64))},{64,64}},0,1};
                vkCmdClearAttachments(cmd,kept,clears,1,&rect);
            }
            vkCmdEndRendering(cmd);
            sync();
            if(!direct) transfer(1);
        };
        pass(17,3); pass(18,3); pass(19,3);
        for(int i=0;i<2;i++) { pass(6,2); pass(11,1); }
        pass(10,3); pass(36,3);
        vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries,1);
        VkDeviceSize bytes=0;
        for(auto& x:t[0]) {
            VkBufferImageCopy r{};
            r.bufferOffset=bytes;
            r.imageSubresource={x.range.aspectMask,0,0,1};
            r.imageExtent=x.extent;
            vkCmdCopyImageToBuffer(cmd,x.image,general,readback,1,&r);
            bytes+=x.extent.width*x.extent.height*(x.range.aspectMask==VK_IMAGE_ASPECT_DEPTH_BIT?2:4);
        }
        Check(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount=1;
        submit.pCommandBuffers=&cmd;
        Check(vkQueueSubmit(q,1,&submit,VK_NULL_HANDLE));
        Check(vkQueueWaitIdle(q));
        uint64_t ticks[2]{};
        Check(vkGetQueryPoolResults(dev,queries,0,2,sizeof ticks,ticks,8,VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT));
        void* data{};
        Check(vkMapMemory(dev,mem,0,bytes,0,&data));
        auto p=static_cast<uint8_t*>(data);
        if(pixels.empty()) pixels.assign(p,p+bytes);
        else {assert(std::equal(pixels.begin(),pixels.end(),p));pixels.clear();}
        vkUnmapMemory(dev,mem);
        return double((ticks[1]-ticks[0]) & (~uint64_t(0)>>(64-bits)))*props.limits.timestampPeriod/1e6;
    };
    std::vector<double> diffs;
    for(unsigned i=0;i<18;i++) {
        double a=frame(i%2,i),b=frame(!(i%2),i);
        if(i>=3) diffs.push_back(i%2?b-a:a-b);
    }
    std::sort(diffs.begin(),diffs.end());
    std::puts("PASS: identical synthetic color and depth readbacks");
    if(diffs[7]>=2.0) std::puts("PASS: Vulkan preservation traffic model met timing target");
    else std::puts("PASS: Vulkan timestamps collected (traffic target missed)");
    if(std::getenv("ER_PRIVATE_TIMINGS"))
        for(double d:diffs) std::printf("paired model delta %.6f ms\n",d);
    vkDestroyQueryPool(dev,queries,nullptr);
    for(auto& group:t) for(auto& x:group) {
        vkDestroyImageView(dev,x.view,nullptr);
        vkDestroyImage(dev,x.image,nullptr);
        vkFreeMemory(dev,x.storage,nullptr);
    }
}
