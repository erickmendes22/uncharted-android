// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_image_cache.h"
#include "video_core/renderer_vulkan/elden_perf.h"
#include "video_core/renderer_vulkan/elden_workload.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <random>
#include <vector>

enum class Binding { Texture, RenderTarget, DepthTarget, Storage, VideoOut };
enum class Type { Color2D, Color3D, Color1D, Color2DArray };
struct Extent {
    std::uint32_t width=1024,height=576,depth=1;
    bool operator==(const Extent&) const=default;
};
struct Resources {
    std::uint32_t levels=1,layers=1;
    bool operator==(const Resources&) const=default;
};
struct Props { bool is_tiled=true,is_pow2=false,is_block=false,is_volume=false,
    is_depth=false,has_stencil=false; };
struct Mip { std::uint32_t offset=0,size=1024*576*4,pitch=1024,height=576; };
struct Info {
    std::uint64_t guest_address=0x1000000000ull,guest_size=1024*576*4;
    Extent size{};
    Resources resources{};
    Type type=Type::Color2D;
    std::uint32_t pixel_format=1,num_bits=32,num_samples=1,pitch=1024,
        tile_mode=1,array_mode=1,bank_swizzle=0,alt_tile=0,micro_tiled_mips=0;
    Props props{};
    std::array<Mip,16> mips_layout{};
};
struct Desc { Info info{}; Binding type=Binding::Texture; };

static bool Reuse(const Desc& desc,const Info& backing,bool unique,bool registered,
                  std::uint64_t saved,std::uint64_t epoch,int mip=-1,int layer=-1) {
    // The real lookup additionally checks its descriptor key and slot allocation
    // before returning the identity. Keep those separate from the policy under test.
    return mip<0 && layer<0 && EldenImageCache::IsExactColorLookup(desc) &&
        EldenPerf::ReuseExact(unique,registered,saved,epoch) &&
        EldenPerf::SameLayout(backing,desc.info);
}

struct Entry { unsigned id=UINT32_MAX; std::uint64_t epoch=0; bool unique=false; };
struct Result {
    std::uint64_t hits=0,scans=0,visits=0,checksum=0;
    double milliseconds=0,cpu_milliseconds=0;
};

// Structural lookup microbenchmark, not a Vulkan/device timing. It uses the log's
// approximate lookup/draw volume but synthetic identity/alias distributions.
// Every slow query walks all image records in the touched registry bucket, like
// ForEachImageInRegion; only an overlapping exact image is an eligible cache hit.
static Result Run(bool optimized,unsigned target_queries,unsigned frames) {
    constexpr unsigned texture_count=768, buckets=64, records_per_bucket=24;
    constexpr unsigned queries_per_frame=12813, sampled_queries=7261, target_total=3254;
    std::array<std::array<unsigned,records_per_bucket>,buckets> registry{};
    for(unsigned b=0;b<buckets;++b)
        for(unsigned j=0;j<records_per_bucket;++j) registry[b][j]=b+j*buckets;
    std::array<Entry,4096> cache{};
    struct Query { unsigned id; Binding binding; bool unique; };
    std::vector<Query> trace;
    trace.reserve(queries_per_frame);
    std::mt19937 rng(20261210);
    for(unsigned q=0;q<queries_per_frame;++q) {
        // The log contains 12,813 image lookups/frame and 7,261 descriptor
        // decodes/frame. Three MRTs x 1,084.8 G-buffer binds suggest at most
        // 3,254 reusable target lookups. Exact identities are not in the log:
        // 80% unique sampled images and 0/50/100% unique MRTs are assumptions.
        if(q<target_total) {
            const bool unique=q<target_queries;
            trace.push_back({texture_count+(q%3)+(unique?0u:3u),Binding::RenderTarget,unique});
        } else if(q<target_total+sampled_queries) {
            const unsigned id=rng()%texture_count;
            trace.push_back({id,Binding::Texture,id%5!=0});
        } else {
            trace.push_back({texture_count+6+(q%8),Binding::DepthTarget,false});
        }
    }
    Result result;
    std::uint64_t epoch=1;
    const auto cpu_start=std::clock();
    const auto start=std::chrono::steady_clock::now();
    for(unsigned frame=0;frame<frames;++frame) {
        if(frame%50==0) ++epoch; // registry churn invalidates both paths equally
        for(auto query:trace) {
            const auto id=query.id;
            const auto slot=(std::uint64_t(id)*0x9e3779b97f4a7c15ull)%cache.size();
            auto& entry=cache[slot];
            Desc desc;
            desc.type=query.binding;
            if(entry.id==id && EldenPerf::ReuseExact(entry.unique,true,entry.epoch,epoch) &&
               (optimized?EldenImageCache::IsExactColorLookup(desc):desc.type==Binding::Texture)) {
                ++result.hits;
                result.checksum+=entry.id;
                continue;
            }
            ++result.scans;
            unsigned found=UINT32_MAX;
            for(unsigned candidate:registry[id%buckets]) {
                ++result.visits;
                if(candidate==id) found=candidate;
            }
            assert(found==id);
            entry={found,epoch,query.unique};
            result.checksum+=found;
        }
    }
    result.milliseconds=std::chrono::duration<double,std::milli>(
        std::chrono::steady_clock::now()-start).count();
    result.cpu_milliseconds=1000.0*double(std::clock()-cpu_start)/CLOCKS_PER_SEC;
    return result;
}

int main() {
    Desc desc;
    assert(EldenImageCache::IsExactColorLookup(desc));
    desc.type=Binding::RenderTarget;
    assert(EldenImageCache::IsExactColorLookup(desc));
    const Info backing=desc.info;
    assert(Reuse(desc,backing,true,true,7,7));
    assert(!Reuse(desc,backing,false,true,7,7)); // ambiguous/aliased identity
    assert(!Reuse(desc,backing,true,false,7,7)); // evicted slot
    assert(!Reuse(desc,backing,true,true,7,8)); // overlapping registry mutation
    assert(!Reuse(desc,backing,true,true,7,7,0)); // resolved mip/layer
    assert(!Reuse(desc,backing,true,true,7,7,-1,0));
    for(auto binding:{Binding::DepthTarget,Binding::Storage,Binding::VideoOut}) {
        desc.type=binding;assert(!EldenImageCache::IsExactColorLookup(desc));
    }
    desc.type=Binding::RenderTarget;
    for(auto type:{Type::Color3D,Type::Color1D,Type::Color2DArray}) {
        desc.info.type=type;assert(!EldenImageCache::IsExactColorLookup(desc));
    }
    desc.info=backing;
    desc.info.size.height=1;assert(!EldenImageCache::IsExactColorLookup(desc));
    desc.info=backing;
    desc.info.props.is_depth=true;assert(!EldenImageCache::IsExactColorLookup(desc));
    desc.info=backing;
    desc.info.props.has_stencil=true;assert(!EldenImageCache::IsExactColorLookup(desc));
    desc.info=backing;
    desc.info.props.is_volume=true;assert(!EldenImageCache::IsExactColorLookup(desc));
    desc.info=backing;
    desc.info.bank_swizzle=1;assert(!Reuse(desc,backing,true,true,7,7));
    desc.info=backing;
    desc.info.mips_layout[0].pitch+=16;assert(!Reuse(desc,backing,true,true,7,7));
    desc.info=backing;
    desc.info.resources.levels=2;assert(!Reuse(desc,backing,true,true,7,7));
    desc.info=backing;
    desc.info.pixel_format=2;assert(!Reuse(desc,backing,true,true,7,7));
    desc.info=backing;
    desc.info.tile_mode=2;assert(!Reuse(desc,backing,true,true,7,7));

    // A registration spanning a bucket boundary invalidates both targets. Far
    // registrations can collide conservatively, but must never preserve a stale hit.
    EldenWorkload::ImageEpochs epochs;
    auto saved=epochs.Get(backing.guest_address,backing.guest_size,0);
    epochs.Change(backing.guest_address+0x100000,4096,1);
    assert(!Reuse(desc,backing,true,true,saved,
        epochs.Get(backing.guest_address,backing.guest_size,1)));
    std::puts("PASS: sampled/color-target identity, all excluded bindings/layouts, aliases, freed slots, subresources and epoch changes");

    constexpr unsigned frames=300;
    for(unsigned target_queries:{0u,1627u,3254u}) {
        // Alternate order in repeated trials so initialization/CPU warmup does not
        // systematically favor either variant; report median of seven trials.
        std::array<double,7> old_times{},new_times{},old_cpu{},new_cpu{};
        Result old{},next{};
        for(unsigned rep=0;rep<old_times.size();++rep) {
            if(rep%2) {next=Run(true,target_queries,frames);old=Run(false,target_queries,frames);}
            else {old=Run(false,target_queries,frames);next=Run(true,target_queries,frames);}
            assert(old.checksum==next.checksum);
            assert(next.scans<=old.scans);
            old_times[rep]=old.milliseconds;new_times[rep]=next.milliseconds;
            old_cpu[rep]=old.cpu_milliseconds;new_cpu[rep]=next.cpu_milliseconds;
        }
        std::sort(old_times.begin(),old_times.end());std::sort(new_times.begin(),new_times.end());
        std::sort(old_cpu.begin(),old_cpu.end());std::sort(new_cpu.begin(),new_cpu.end());
        std::printf("synthetic texture lookup: %u lookups/frame, %u eligible MRT lookups/frame, %u frames; scans %llu -> %llu; visits %llu -> %llu; median_wall_ms %.3f -> %.3f; median_cpu_ms %.3f -> %.3f; identical result checksum %llu\n",
            12813u,target_queries,frames,(unsigned long long)old.scans,
            (unsigned long long)next.scans,(unsigned long long)old.visits,
            (unsigned long long)next.visits,old_times[3],new_times[3],old_cpu[3],new_cpu[3],
            (unsigned long long)next.checksum);
    }
}
