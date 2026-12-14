// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <span>

namespace Shader::EldenDiagnostics {
struct FragmentModule {
    bool valid{}, sample_rate{}, fragment_entry{};
    bool PixelRateSafe() const {
        return valid && fragment_entry && !sample_rate && !sample_builtins && !sample_decorations;
    }
    unsigned kills{}, demotes{}, sample_decorations{}, sample_builtins{};
};
inline FragmentModule InspectFragment(std::span<const std::uint32_t> words) {
    FragmentModule r;
    if(words.size()<5 || words[0]!=0x07230203u)return r;
    for(std::size_t i=5;i<words.size();) {
        const auto n=words[i]>>16,op=words[i]&65535;
        if(!n || n>words.size()-i)return {};
        if (op == 15) { // OpEntryPoint, Fragment execution model
            if (n < 4 || words[i+1] != 4 || r.fragment_entry) return {};
            r.fragment_entry = true;
        }
        if(op==252 || op==4416)++r.kills;
        if(op==5380)++r.demotes;
        if(op==17 && n==2 && words[i+1]==35)r.sample_rate=true;
        if((op==71 && n>=3)||(op==72 && n>=4)) {
            const unsigned d=op==71?2:3;
            if(words[i+d]==17)++r.sample_decorations;
            if(words[i+d]==11 && n>d+1) {
                const auto builtin=words[i+d+1];
                if(builtin==18 || builtin==19 || builtin==20 || builtin==23)
                    ++r.sample_builtins;
            }
        }
        i+=n;
    }
    r.valid=true;return r;
}
// Do not infer translated effects from incomplete metadata restored from cache.
// Inspect the actual SPIR-V, with a bounded report per hot hash and cache path.
inline void Report(std::uint32_t hash,std::span<const std::uint32_t> words,
                   bool coarse,bool preload) {
    constexpr std::array<std::uint32_t,7> hot{
        0x455f6cb8,0x9c0e8998,0xb572822e,0x8fb80459,0x4e76b84d,0x8822fc3b,0x9b4c8ae2};
    static std::array<std::atomic<unsigned>,hot.size()*2> reports{};
    unsigned i=0;while(i<hot.size() && hot[i]!=hash)++i;
    if(i==hot.size() || reports[i*2+unsigned(preload)].fetch_add(1,std::memory_order_relaxed)>=2)return;
    const auto r=InspectFragment(words);
    std::printf("Elden PS module %08x: preload=%u coarse=%u valid=%u words=%zu kill=%u demote=%u sampleRate=%u sampleDecor=%u sampleBuiltin=%u\n",
                hash,unsigned(preload),unsigned(coarse),unsigned(r.valid),words.size(),r.kills,r.demotes,
                unsigned(r.sample_rate),r.sample_decorations,r.sample_builtins);
}
} // namespace Shader::EldenDiagnostics
