// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <span>
namespace Shader::EldenGraphics {
// A default subgroup of 64 is equivalent to the explicit requirement when
// varying subgroup size is not requested. On other devices, only a module
// with no subgroup declarations can safely drop the requirement. Incomplete
// shader metadata from a warm cache is NOT a proof of lane independence.
inline bool MayDropWave64(std::span<const std::uint32_t> words, unsigned native_size) {
    if(native_size==64)return true;
    if(words.size()<5 || words[0]!=0x07230203u)return false;
    for(std::size_t i=5;i<words.size();) {
        const auto n=words[i]>>16,op=words[i]&65535;
        if(!n || n>words.size()-i)return false;
        if(op==17) {
            if(n!=2)return false;
            const auto c=words[i+1];
            if(c==18 || c==58 || (c>=61 && c<=68) || c==4423 || c==4431 ||
               c==5087 || c==5297 || (c>=5568 && c<=5570) || c==5579 ||
               (c>=5696 && c<=5698) || c==6026 || c==6400)return false;
        }
        if((op>=259 && op<=271)||(op>=333 && op<=366))return false;
        if((op==71 && n>=4)||(op==72 && n>=5)) {
            const auto d=op==71?2u:3u;
            if(words[i+d]==11) {
                const auto b=words[i+d+1];
                if((b>=36 && b<=41)||(b>=4416 && b<=4420))return false;
            }
        }
        i+=n;
    }
    return true;
}
} // namespace Shader::EldenGraphics
