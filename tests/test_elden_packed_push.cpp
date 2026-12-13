// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_packed_push.h"
#include <cassert>
#include <random>
using namespace Vulkan::DescriptorRecording;
int main() {
    PackedPush m;
    std::mt19937 gen(84);
    using T = vk::DescriptorType;
    std::array<T,64> types{};
    std::array<vk::DescriptorBufferInfo,64> buffers{};
    std::array<vk::DescriptorImageInfo,64> images{};
    std::array<vk::WriteDescriptorSet,64> w{};
    constexpr T choices[]{T::eStorageBuffer,T::eSampler,T::eSampledImage,T::eStorageImage};
    for (unsigned i=0;i<64;++i) {
        types[i]=choices[i%4];
        w[i].dstBinding=i;
        w[i].descriptorCount=1;
        w[i].descriptorType=types[i];
        if (i%4) w[i].pImageInfo=&images[i];
        else w[i].pBufferInfo=&buffers[i];
    }
    for (unsigned n=1;n<=64;++n) {
        auto update=[&](unsigned layout=1) {
            return m.Update(vk::PipelineLayout{(VkPipelineLayout)(uintptr_t)layout},
                {w.data(),n},{types.data(),n});
        };
        assert(update().value()!=0);
        assert(update().value()==0);
        for (unsigned j=0;j<1000;++j) {
            unsigned k=gen()%n;
            if (k%4==0) ++buffers[k].offset;
            else if (k%4==1) images[k].sampler=vk::Sampler{(VkSampler)(uintptr_t)(n*1000+j+1)};
            else {
                images[k].imageLayout=vk::ImageLayout::eGeneral;
                images[k].imageView=vk::ImageView{(VkImageView)(uintptr_t)(n*1000+j+1)};
            }
            auto result=update();
            assert(result && *result);
            for (unsigned i=0;i<n;++i) {
                auto p=m.Data()+i*PackedPush::Stride;
                if (i%4==0) {
                    vk::DescriptorBufferInfo b;
                    std::memcpy(&b,p,sizeof(b));
                    assert(b==buffers[i]);
                } else {
                    vk::DescriptorImageInfo im;
                    std::memcpy(&im,p,sizeof(im));
                    assert(im==images[i]);
                }
            }
            assert(!update().value());
        }
        assert(update(2).value());
        w[0].descriptorCount=2;
        assert(!update(2));
        w[0].descriptorCount=1;
        assert(update(2).value());
        m.Invalidate();
        assert(update(2).value());
    }
    assert(!m.Update({}, {}, {}));
}
