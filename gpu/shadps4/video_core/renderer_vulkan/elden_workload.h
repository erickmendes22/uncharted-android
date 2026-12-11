#pragma once
#include <array>
#include <algorithm>
#include <cstdint>
#include <string_view>
namespace EldenWorkload {
// Each bucket is a conservative epoch for a 1 MiB guest region. Collisions only
// cause cache misses; never let a change to an overlapping image go unnoticed.
struct ImageEpochs {
    static constexpr std::uint64_t Shift=20, Limit=4096;
    std::array<std::uint64_t,Limit> epochs{};
    std::uint64_t wide_epoch=0;
    static constexpr bool Valid(std::uint64_t address,std::uint64_t size) {
        return size && size-1<=UINT64_MAX-address;
    }
    constexpr void Change(std::uint64_t address,std::uint64_t size,std::uint64_t epoch) {
        if (!Valid(address,size)) {wide_epoch=epoch;return;}
        const auto first=address>>Shift, last=(address+size-1)>>Shift;
        if (last-first>=Limit) {wide_epoch=epoch;return;}
        for(auto page=first;page<=last;++page) epochs[page%Limit]=epoch;
    }
    constexpr std::uint64_t Get(std::uint64_t address,std::uint64_t size,std::uint64_t global) const {
        if (!Valid(address,size)) return global;
        const auto first=address>>Shift,last=(address+size-1)>>Shift;
        if(last-first>=8) return global;
        auto epoch=wide_epoch;
        for(auto page=first;page<=last;++page) epoch=std::max(epoch,epochs[page%Limit]);
        return epoch;
    }
    // A set recorded at a global epoch remains valid only if every constituent
    // range has not changed since then. Wide or invalid ranges use the global
    // epoch; an invalidated sentinel or a future epoch can never become a hit.
    constexpr bool UnchangedSince(std::uint64_t address,std::uint64_t size,
                                  std::uint64_t recorded,std::uint64_t global) const {
        return recorded!=UINT64_MAX && recorded<=global && Valid(address,size) &&
               Get(address,size,global)<=recorded;
    }
};
// Caller holds the buffer region lock. Only buffer-watched, CPU-owned pages
// are eligible; GPU pages and existing writable pages are left untouched.
template<class Bits>
void ExpandCpuFault(Bits& cpu,const Bits& gpu,const Bits& writable,
                    std::size_t begin,std::size_t end) {
    cpu |= Bits(~(gpu | writable),begin,end);
}
enum class GpuLoad : unsigned { Gap, DepthOnly, Gbuffer, Color, Compute, Transfer, Other, Count };
constexpr GpuLoad Classify(std::string_view s) {
    if(s.starts_with("(between submissions:")) return GpuLoad::Gap;
    if(s.starts_with("dispatch ")) return GpuLoad::Compute;
    if(s.starts_with("image upload") || s.starts_with("image download") ||
       s.starts_with("copy ") || s.starts_with("buffer upload")) return GpuLoad::Transfer;
    if(s.starts_with("pass ")) {
        const auto a=s.find('['),b=s.find(']');
        if(a!=s.npos && b!=s.npos && b>a) {
            auto targets=s.substr(a+1,b-a-1);
            if(targets.find_first_not_of(" -")==s.npos) return GpuLoad::DepthOnly;
            if(targets.find("A2B10G10R10UnormPack32")!=s.npos &&
               targets.find("R8G8B8A8Unorm")!=s.npos && targets.find("R8G8B8A8Srgb")!=s.npos)
                return GpuLoad::Gbuffer;
        }
        return GpuLoad::Color;
    }
    return GpuLoad::Other;
}
constexpr bool IsShadowAtlas(std::string_view label) {
    return Classify(label) == GpuLoad::DepthOnly &&
           label.starts_with("pass 4096x4096 ") &&
           label.find("depth D16Unorm") != label.npos;
}
}
