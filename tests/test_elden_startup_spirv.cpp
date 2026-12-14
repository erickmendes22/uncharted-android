// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include "shader_recompiler/elden_startup_spirv.h"
#include "shader_recompiler/elden_spirv_diagnostics.h"
#include "shader_recompiler/elden_graphics_recovery.h"
#include "shader_recompiler/elden_startup_capture.h"

using Words = std::vector<std::uint32_t>;
static Words Module(std::uint32_t sampled = 2, std::uint32_t format = 1) {
    return {0x07230203, 0x10000, 0, 10, 0,
        (2u << 16) | 17, 1,
        (2u << 16) | 17, 49,
        (2u << 16) | 17, 55,
        (2u << 16) | 17, 56,
        (9u << 16) | 25, 2, 1, 1, 0, 0, 0, sampled, format,
        (1u << 16) | 0};
}
int main() {
    using Shader::EldenDiagnostics::InspectFragment;
    // An undecorated module with two demotes was previously re-inspected
    // after releasing its binary. The proof must survive without those words.
    const Words centered{0x07230203,0x10600,0,10,0,(5u<<16)|15,4,1,0x6e69616d,0,
                         (1u<<16)|5380,(1u<<16)|5380};
    for (unsigned size : {4093u, 4652u}) {
        auto binary = centered;
        binary.resize(size, 1u << 16);
        auto info = InspectFragment(binary);
        assert(info.demotes == 2 && info.PixelRateSafe());
        if (!info.sample_decorations) binary.clear();
        assert(!InspectFragment(binary).PixelRateSafe());
        assert(info.PixelRateSafe());
    }
    for (const auto& extra : {Words{0}, Words{2u<<16|17,35}, Words{3u<<16|71,1,17},
             Words{4u<<16|71,1,11,18}, Words{5u<<16|72,1,0,11,20}, Words{4u<<16|15,4,1,0}}) {
        auto sensitive = centered;
        sensitive.insert(sensitive.end(), extra.begin(), extra.end());
        assert(!InspectFragment(sensitive).PixelRateSafe());
    }
    auto vertex = centered;
    vertex[6] = 0;
    assert(!InspectFragment(vertex).PixelRateSafe());
    using Shader::EldenStartup::TrimImageCapabilities;
    auto w = Module();
    const auto old = w;
    assert(TrimImageCapabilities(w));
    auto expected = old;
    expected.erase(expected.begin() + 7, expected.begin() + 13);
    assert(w == expected);
    assert(!TrimImageCapabilities(w));
    // R16_UNORM is the actual failing guest descriptor. Retain capability 49.
    auto r16 = Module(2, 14);
    auto r16_expected = r16;
    r16_expected.erase(r16_expected.begin() + 9, r16_expected.begin() + 13);
    assert(TrimImageCapabilities(r16));
    assert(r16 == r16_expected);
    assert(!TrimImageCapabilities(r16));
    auto both = Module();
    both.insert(both.end(), {(9u << 16) | 25, 3, 1, 1, 0, 0, 0, 2, 14});
    auto both_expected = both;
    both_expected.erase(both_expected.begin() + 9, both_expected.begin() + 13);
    assert(TrimImageCapabilities(both) && both == both_expected);
    // Sampled images may use Unknown, but storage images may not.
    auto mixed = Module();
    mixed.insert(mixed.end(), {(9u << 16) | 25, 3, 1, 1, 0, 0, 0, 1, 0});
    assert(TrimImageCapabilities(mixed));
    for (auto candidate : {Module(2, 0), Module(2, 6), Module(0, 1), Module(1, 0),
                           Module(1, 1), Words{}, Words{0x07230203, 0, 0, 0, 0, 25}}) {
        const auto copy = candidate;
        assert(!TrimImageCapabilities(candidate));
        assert(candidate == copy);
    }
    auto truncated = Module();
    truncated.pop_back();
    truncated.pop_back();
    const auto copy = truncated;
    assert(!TrimImageCapabilities(truncated));
    assert(truncated == copy);
    // These are structural parser fixtures, not executable Vulkan modules.
    const Words ps{0x07230203,0x10600,0,10,0,
        (2u<<16)|17,35,(3u<<16)|71,1,17,(4u<<16)|71,2,11,18,
        (5u<<16)|72,3,0,11,20,(1u<<16)|252,(1u<<16)|4416,(1u<<16)|5380};
    const auto diag=Shader::EldenDiagnostics::InspectFragment(ps);
    assert(diag.valid && diag.sample_rate && diag.kills==2 && diag.demotes==1 &&
           diag.sample_decorations==1 && diag.sample_builtins==2);
    auto bad=ps;bad.push_back(0);
    assert(!Shader::EldenDiagnostics::InspectFragment(bad).valid);
    assert(!Shader::EldenDiagnostics::InspectFragment(Words{}).valid);
    using Shader::EldenGraphics::MayDropWave64;
    assert(MayDropWave64(ps,32));
    assert(!MayDropWave64(bad,32));
    assert(!MayDropWave64(Words{},32));
    assert(MayDropWave64(Words{},64));
    auto wave=ps; wave.insert(wave.end(),{(2u<<16)|17,61});
    assert(!MayDropWave64(wave,32) && MayDropWave64(wave,64));
    wave=ps;wave.insert(wave.end(),{(4u<<16)|71,2,11,36});
    assert(!MayDropWave64(wave,32));
    wave=ps;wave.insert(wave.end(),{(1u<<16)|345});
    assert(!MayDropWave64(wave,32));
    Words large(5000,0);large[0]=0x07230203;
    assert(Shader::EldenStartup::EncodeFailureModule(large).empty());
    assert(!Shader::EldenStartup::EncodeFailureModule(large,Shader::EldenStartup::MaxGraphicsCaptureWords).empty());
    large.resize(Shader::EldenStartup::MaxGraphicsCaptureWords+1);
    assert(Shader::EldenStartup::EncodeFailureModule(large,Shader::EldenStartup::MaxGraphicsCaptureWords).empty());
    std::puts("PASS: shader subgroup proof rejects lane-dependent and malformed modules; bounded graphics capture");
    std::puts("PASS: bounded hot fragment diagnostics detect actual kill, demote and sample semantics from cached SPIR-V");
    std::puts("PASS: startup R16 and RGBA32F image capability trimming retains required extended formats and rejects unknown formats");
}
