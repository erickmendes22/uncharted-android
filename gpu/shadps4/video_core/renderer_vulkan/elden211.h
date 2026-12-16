// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include "elden213.h"
#include <span>
#include <unordered_set>
#include <cstddef>
namespace Er211 {
constexpr bool Target(std::uint32_t ps,bool gbuffer,unsigned colors) {
    if (gbuffer) return ps==0x9c0e8998 || ps==0xb572822e || ps==0x455f6cb8 ||
                        ps==0xad1d27c0 || ps==0x9fe4e040 || ps==0x7910cdc9;
    if (colors==0) return ps==0x8822fc3b || ps==0x4e76b84d || ps==0x92340964;
    return colors==2 && (ps==0x0709c795 || ps==0xc2f0f4b9);
}
constexpr bool KeepSource(std::uint32_t ps,const char* hot) {
    if (hot && *hot=='2') return Er213::Hot(ps);
    return hot && *hot=='1' && (Target(ps,true,3)||Target(ps,false,0)||Target(ps,false,2));
}
struct Work {
    unsigned ops{},kills{},demotes{},stores{},image_writes{},terminations{};
    bool valid{};
};
// Conservative structural filter only, never a time estimate. The full
// Khronos validator runs first. Ignore metadata and declarations.
inline Work Inspect(std::span<const std::uint32_t> words) {
    Work x{};
    if(words.size()<5 || words[0]!=0x07230203) return x;
    bool body=false;
    // Only direct stores to function-private OpVariable IDs are removable
    // temporaries. Unknown pointers and access chains remain observable.
    std::unordered_set<std::uint32_t> local;
    for(std::size_t i=5;i<words.size();) {
        unsigned n=words[i]>>16,op=words[i]&65535;
        if (!n || n>words.size()-i) return {};
        if (op==54) body=true; // OpFunction
        if (op==56) body=false;
        if (body && op!=0 && op!=8 && op!=317 && op!=54 && op!=55 && op!=248)
            ++x.ops;
        x.kills+=op==252;
        x.demotes+=op==5380;
        if (body && op==59 && n>=4 && words[i+3]==7) local.insert(words[i+2]);
        if (op==62 && (n<3 || !local.contains(words[i+1]))) ++x.stores;
        x.image_writes+=op==99;
        x.terminations+=op==4416;
        i+=n;
    }
    x.valid=!body && x.ops;
    return x;
}
inline bool Candidate(Work a,Work b) {
    return a.valid && b.valid && b.ops<a.ops && a.kills==b.kills &&
        a.demotes==b.demotes && a.stores==b.stores && a.image_writes==b.image_writes &&
        a.terminations==b.terminations;
}
}
