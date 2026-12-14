// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_perf.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <numeric>
#include <random>
#include <vector>

using namespace EldenPerf;
struct Range { std::uint64_t src,dst,size; };
struct Mip { std::uint32_t offset,size,pitch,height; };
struct Extent { std::uint32_t levels=1,layers=1; bool operator==(const Extent&) const=default; };
struct Props { bool is_tiled{},is_pow2{},is_block{},is_volume{},is_depth{},has_stencil{}; };
struct Image {
    std::uint64_t guest_address=0x1000,guest_size=4096;
    Extent size{},resources{};
    std::uint32_t pixel_format=1,type=2,num_bits=32,num_samples=1,pitch=32,
        tile_mode=1,array_mode=1,bank_swizzle=0,alt_tile=0,micro_tiled_mips=0;
    Props props{};
    std::array<Mip,16> mips_layout{};
};
int main() {
    static_assert(PresentWidth720(2688, 1216) == 1592);
    static_assert(PresentWidth720(1920, 1080) == 1280);
    static_assert(PresentWidth720(1280, 720) == 0);
    static_assert(PresentWidth720(1216, 2688) == 0);
    static_assert(PresentWidth720(1280, 800) == 0);
    static_assert(PresentWidth720(0, 0) == 0);
    for (unsigned h = 721; h <= 2160; ++h) {
        for (unsigned w = (h * 16 + 8) / 9; w <= 3 * h; ++w) {
            const unsigned target = PresentWidth720(w, h);
            assert(target >= 1280 && target <= w && !(target & 1));
            assert(target * h <= w * 720 + h && target * h + h >= w * 720);
        }
    }
    constexpr auto limit = 8u * 1024 * 1024;
    static_assert(!OpenGeometrySpill(limit - 1024, 1024, false));
    static_assert(OpenGeometrySpill(limit - 65536, 65536, true));
    static_assert(!OpenGeometrySpill(limit - 65535, 65536, true));
    static_assert(!OpenGeometrySpill(0, 65537, true));
    static_assert(!OpenGeometrySpill(UINT64_MAX, 1, true));
    static_assert(!OpenGeometrySpill(0, 0, true));
    for (unsigned frame = 0; frame < 300; ++frame) {
        auto used = SpillLimit(SceneStreamBudget, true);
        const auto bindings = frame % 2 ? 58u : 33u;
        unsigned streamed = 0;
        for (unsigned i = 0; i < bindings; ++i) {
            if (OpenGeometrySpill(used, 42 * 1024, true)) {
                used += 42 * 1024;
                ++streamed;
            }
        }
        assert(streamed == std::min(48u, bindings) && used <= limit);
    }
    static_assert(SceneStreamBudget == 1024 * 1024);
    static_assert(FitsSceneStream(0,26624));
    static_assert(FitsSceneStream(SceneStreamBudget-26624,26624));
    static_assert(!FitsSceneStream(SceneStreamBudget-26623,26624));
    static_assert(!FitsSceneStream(UINT64_MAX,1));
    static_assert(FitsSceneStream(1024*1024-26624,26624,1024*1024));
    static_assert(!FitsSceneStream(1024*1024-26623,26624,1024*1024));
    static_assert(!FitsSceneStream(0,26624,0));
    static_assert(SceneStreamBudgetFromKiB(0)==0);
    static_assert(SceneStreamBudgetFromKiB(1024)==1024*1024);
    static_assert(SceneStreamBudgetFromKiB(1024)==SceneStreamBudget);
    static_assert(SceneStreamBudgetFromKiB(4096)==4*1024*1024);
    static_assert(SceneStreamBudgetFromKiB(UINT64_MAX)==MaxSceneStreamBudget);
    static_assert(ReuseExact(true,true,7,7));
    static_assert(!ReuseExact(true,true,7,8));
    static_assert(!ReuseExact(false,true,7,7));
    static_assert(!ReuseExact(true,false,7,7));
    static_assert(SeparatePages(0x1000,0x2000,0x2000,0x3000));
    static_assert(!SeparatePages(0x1000,0x1800,0x1800,0x2000));
    static_assert(!SeparatePages(0,0,4096,8192));
    std::array<Range,2> long_copies{{{0,0x10000,8192},{8192,0x12000,8196}}};
    assert(CoalesceSorted(std::span<Range>{long_copies})==2);
    Image x{}, y=x;
    x.mips_layout[0]=y.mips_layout[0]={0,4096,32,32};
    assert(SameLayout(x,y));
    y.bank_swizzle=1; assert(!SameLayout(x,y)); y=x;
    y.mips_layout[0].offset=16; assert(!SameLayout(x,y)); y=x;
    y.props.is_pow2=true; assert(!SameLayout(x,y)); y=x;
    y.resources.levels=2; assert(!SameLayout(x,y)); y=x;
    y.pitch=64; assert(!SameLayout(x,y)); y=x;
    y.pixel_format=2; assert(!SameLayout(x,y));
    std::mt19937 rng(17);
    std::uint64_t before=0,after=0;
    for(unsigned trial=0;trial<2000;++trial) {
        std::vector<Range> ranges;
        std::array<unsigned char,32768> src{}, ref{}, opt{};
        for (auto& b:src) b=static_cast<unsigned char>(rng());
        for (unsigned i=0;i<108;++i) {
            const unsigned gap=(trial%3==0)?0:(i/9)*16;
            ranges.push_back({i*128u+gap,i*128u+gap,128});
        }
        std::shuffle(ranges.begin(),ranges.end(),rng);
        for(auto r:ranges) std::copy_n(src.begin()+r.src,r.size,ref.begin()+r.dst);
        before+=ranges.size();
        std::sort(ranges.begin(),ranges.end(),[](auto a,auto b){return a.dst<b.dst;});
        const auto n=CoalesceSorted(std::span{ranges});
        after+=n;
        for(std::size_t i=0;i<n;++i) {
            auto r=ranges[i];std::copy_n(src.begin()+r.src,r.size,opt.begin()+r.dst);
        }
        assert(ref==opt);
    }
    std::array<Mip,4> mips{{{0,4096,32,32},{4096,1024,16,16},
                            {5120,256,8,8},{5376,256,8,8}}};
    auto w=DenseMipWindow(std::span<const Mip>{mips},2,3,5632,256);
    assert(w && w->begin==5120 && w->end==5632);
    assert(!DenseMipWindow(std::span<const Mip>{mips},0,3,5632,256));
    assert(!DenseMipWindow(std::span<const Mip>{mips},3,4,5632,256));
    assert(!DenseMipWindow(std::span<const Mip>{mips},2,3,5500,256));
    mips[3].offset+=16;
    assert(!DenseMipWindow(std::span<const Mip>{mips},2,3,5632,256));
    std::printf("PASS: 2000 shuffled-copy equivalence cases; copy regions %llu -> %llu\n",
        (unsigned long long)before,(unsigned long long)after);
    std::printf("PASS: exact-cache generation/layout guards; mip window; bounded 1 MiB default stream budget and explicit override\n");
}
