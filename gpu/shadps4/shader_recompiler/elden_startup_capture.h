// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <span>
#include <string>

namespace Shader::EldenStartup {

// Canonical little-endian SPIR-V, independent of the host's byte order.
// Bound the failure-only capture to 16 KiB binary (normally ~5.6 KiB).
inline constexpr std::size_t MaxCaptureWords=4096;
inline constexpr std::size_t MaxGraphicsCaptureWords=16384;
inline std::string EncodeFailureModule(std::span<const std::uint32_t> words,
                                       std::size_t limit=MaxCaptureWords) {
    if(words.size()<5 || words.size()>limit || limit>MaxGraphicsCaptureWords || words[0]!=0x07230203u) return {};
    constexpr char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    const std::size_t bytes=words.size()*4;
    out.reserve((bytes+2)/3*4);
    const auto byte=[&](std::size_t i) { return (words[i/4]>>(8*(i%4)))&255u; };
    for(std::size_t i=0;i<bytes;i+=3) {
        const auto left=bytes-i;
        const auto n=(byte(i)<<16)|(left>1?byte(i+1)<<8:0u)|(left>2?byte(i+2):0u);
        out+=alphabet[(n>>18)&63u];
        out+=alphabet[(n>>12)&63u];
        out+=left>1?alphabet[(n>>6)&63u]:'=';
        out+=left>2?alphabet[n&63u]:'=';
    }
    return out;
}
} // namespace Shader::EldenStartup
