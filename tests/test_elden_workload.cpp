#include "video_core/renderer_vulkan/elden_workload.h"
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>
using namespace EldenWorkload;
struct Bits {
    std::bitset<1024> b;
    Bits()=default;
    Bits(const Bits& v,std::size_t begin,std::size_t end):b(v.b) {
        for(std::size_t i=0;i<begin;++i)b.reset(i);
        for(std::size_t i=end;i<b.size();++i)b.reset(i);
    }
    Bits operator~()const{Bits r;r.b=~b;return r;}
    Bits operator|(const Bits& o)const{Bits r;r.b=b|o.b;return r;}
    Bits& operator|=(const Bits& o){b|=o.b;return *this;}
};
static unsigned Runs(const std::bitset<1024>& m) {
    unsigned n=0;bool prev=false;
    for(unsigned i=0;i<m.size();++i){if(m[i]&&!prev)++n;prev=m[i];}return n;
}
int main(){
    std::mt19937 rng(34);
    ImageEpochs epochs;
    std::uint64_t global=0, old_misses=0, new_misses=0, lookups=0;
    struct Entry{std::uint64_t key=UINT64_MAX,epoch=0;};
    std::array<Entry,1024> old{};std::array<Entry,4096> next{};
    constexpr unsigned images=2400, frames=300, per_frame=12000;
    std::array<std::uint64_t,images> actual{};
    for(unsigned f=0;f<frames;++f){
        for(unsigned i=0;i<per_frame;++i){
            if(i%3000==0){unsigned victim=rng()%images;auto addr=0x1000000000ull+std::uint64_t(victim)*0x100000;
                epochs.Change(addr+0x2000,0x4000,++global);actual[victim]=global;}
            unsigned key=(rng()%100<80)?rng()%800:rng()%images;
            auto addr=0x1000000000ull+std::uint64_t(key)*0x100000;
            auto hash=std::uint64_t(key)*0x9e3779b97f4a7c15ull;hash^=hash>>32;
            auto& a=old[hash%old.size()];if(a.key!=key||a.epoch!=global){++old_misses;a={key,global};}
            auto epoch=epochs.Get(addr,0x20000,global);auto& b=next[hash%next.size()];
            if(b.key==key&&b.epoch==epoch){assert(epoch>=actual[key]);}
            else {++new_misses;b={key,epoch};}
            ++lookups;
        }
    }
    const auto base=0x1000000000ull;auto saved=epochs.Get(base+0xff000,0x4000,global);
    epochs.Change(base+0x100000,1,++global);assert(epochs.Get(base+0xff000,0x4000,global)!=saved);
    saved=epochs.Get(base,4096,global);epochs.Change(base+(ImageEpochs::Limit<<ImageEpochs::Shift),4096,++global);assert(epochs.Get(base,4096,global)!=saved);
    saved=epochs.Get(base,4096,global);epochs.Change(base,1ull<<34,++global);assert(epochs.Get(base,4096,global)!=saved);
    assert(new_misses<old_misses);std::printf("texture workload: %llu lookups, old misses %llu, new misses %llu\n",(unsigned long long)lookups,(unsigned long long)old_misses,(unsigned long long)new_misses);
    std::uint64_t old_runs=0,new_runs=0, cases=0;
    for(unsigned f=0;f<1000;++f){for(unsigned j=0;j<50;++j){
        Bits cpu,gpu,writable;unsigned page=rng()%1024;unsigned begin=page&~63u,end=begin+64;
        for(unsigned k=0;k<3;++k){unsigned start=begin+rng()%64,len=2+rng()%8;
            for(unsigned i=start;i<std::min(end,start+len);++i){if(k==0)gpu.b.set(i);else writable.b.set(i);}}
        gpu.b.reset(page);writable.b.reset(page);cpu.b=writable.b;
        Bits old=cpu;old.b.set(page);old_runs+=Runs(old.b^writable.b);
        Bits after=old;ExpandCpuFault(after,gpu,old,begin,end);old_runs+=Runs(after.b^old.b);
        Bits combined=cpu;combined.b.set(page);ExpandCpuFault(combined,gpu,writable,begin,end);new_runs+=Runs(combined.b^writable.b);
        assert(after.b==combined.b);assert((combined.b&gpu.b)==(cpu.b&gpu.b));++cases;
    }}
    assert(new_runs<old_runs);std::printf("fault workload: %llu events, %llu -> %llu changed runs, identical final masks\n",(unsigned long long)cases,(unsigned long long)old_runs,(unsigned long long)new_runs);
    static_assert(Classify("pass 4096x4096 [] depth D16Unorm")==GpuLoad::DepthOnly);
    static_assert(Classify("pass 1024x576 [A2B10G10R10UnormPack32 R8G8B8A8Unorm R8G8B8A8Srgb - - ] depth D32SfloatS8Uint")==GpuLoad::Gbuffer);
    static_assert(Classify("pass 1024x576 [R8G8B8A8Srgb ] depth -")==GpuLoad::Color);
    static_assert(Classify("dispatch cs 0001")==GpuLoad::Compute);
    static_assert(Classify("(between submissions: GPU idle)")==GpuLoad::Gap);
    // Production epoch predicate used by the exact texture-set fallback.
    // Replay the warm-cache log's ~1200 recurring sets/frame and ~350 global
    // invalidations, with independent synthetic address/registration patterns.
    ImageEpochs sets;
    constexpr std::uint64_t pool=0x1000000000ull;
    constexpr unsigned lookups_per_frame=1200,sets_per_group=88,set_count=sets_per_group*4,
                       image_count=6000,frames_count=200;
    struct Set {std::array<unsigned,4> ids{};std::uint64_t global{},regional{};};
    std::vector<Set> entries(set_count);
    std::vector<std::uint64_t> changed(image_count,0);
    std::uint64_t epoch=0,global_miss=0,regional_miss=0,oracle_miss=0,checks=0;
    for(auto& entry:entries)for(auto& id:entry.ids)id=rng()%image_count;
    const auto start=std::chrono::steady_clock::now();
    for(unsigned frame=0;frame<frames_count;++frame) {
        for(unsigned i=0;i<lookups_per_frame;++i) {
            if(i%300==0) {
                const auto id=rng()%image_count;
                sets.Change(pool+std::uint64_t(id)*0x100000,0x40000,++epoch);
                changed[id]=epoch;
            }
            auto& entry=entries[(i/300)*sets_per_group+(i%300)%sets_per_group];
            const bool old=entry.global==epoch;
            if(!old)++global_miss;
            entry.global=epoch;
            bool hit=entry.regional==epoch;
            bool oracle=true;
            for(auto id:entry.ids)if(changed[id]>entry.regional)oracle=false;
            if(!hit) {
                ++checks;
                hit=true;
                for(auto id:entry.ids)hit &= sets.UnchangedSince(
                    pool+std::uint64_t(id)*0x100000,0x40000,entry.regional,epoch);
            }
            assert(!hit || oracle);
            regional_miss+=!hit;oracle_miss+=!oracle;
            entry.regional=epoch;
        }
    }
    const auto check_ms=std::chrono::duration<double,std::milli>(
        std::chrono::steady_clock::now()-start).count();
    assert(regional_miss<global_miss && regional_miss>=oracle_miss);
    assert(!sets.UnchangedSince(pool,4096,UINT64_MAX,epoch));
    assert(!sets.UnchangedSince(pool,0,epoch,epoch));
    assert(!sets.UnchangedSince(pool,4096,epoch+1,epoch));
    const auto recorded=epoch;
    sets.Change(pool+0x100000,4096,++epoch);
    assert(!sets.UnchangedSince(pool+0xff000,8192,recorded,epoch));
    assert(!sets.UnchangedSince(pool,1ull<<25,recorded,epoch));
    sets.Change(pool,1ull<<34,++epoch);
    assert(!sets.UnchangedSince(pool,4096,recorded,epoch));
    std::printf("PASS: texture-set epoch replay %u frames, %llu checks; global misses %llu -> regional %llu, exact oracle %llu; %llu avoided, replay %.3f ms (host, not Adreno)\n",
        frames_count,(unsigned long long)checks,(unsigned long long)global_miss,
        (unsigned long long)regional_miss,(unsigned long long)oracle_miss,
        (unsigned long long)(global_miss-regional_miss),check_ms);
    std::puts("PASS: overlapping/cross-region registrations, hash collisions, wide invalidation, GPU-owned pages and workload classification");
}
