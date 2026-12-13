// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace Vulkan::ShadowProbe {
using Wide = unsigned long long;
enum class Action { Normal, Omit, Discard, ReadOnly };
struct Draw {
    unsigned vs, ps, count, instances;
    bool indexed, indirect;
    constexpr bool Setup() const {
        return !indexed && !indirect && count == 3 && instances == 1 &&
               vs == 0xdc8cd6bd && ps == 0x9b4c8ae2;
    }
};
constexpr bool Atlas(bool elden, unsigned colors, bool depth, bool d16,
                     unsigned w, unsigned h) {
    return elden && !colors && depth && d16 && w == 4096 && h == 4096;
}
constexpr Action Select(unsigned mode, Draw d) {
    if (d.Setup()) return Action::Normal;
    switch (mode) {
    case 1: return Action::Omit;
    case 2: return Action::Discard;
    case 3: return Action::ReadOnly;
    case 4: if (!d.ps) return Action::Omit; break;
    case 5: if (d.ps) return Action::Omit; break;
    case 6: if (d.vs == 0x05e95f5f && !d.ps) return Action::Omit; break;
    case 7: if (d.vs == 0x004e11d3 && d.ps == 0xb927fe9c) return Action::Omit; break;
    case 8: if (d.ps == 0x4e76b84d) return Action::Omit; break;
    }
    return Action::Normal;
}
inline unsigned Mode() {
    static const unsigned mode = [] {
        const auto* s = std::getenv("BB_ELDEN_SHADOW_TEST");
        return s && s[0] >= '0' && s[0] <= '8' && !s[1] ? unsigned(s[0]-'0') : 0u;
    }();
    return mode;
}
// Keep prior dynamic state intact even when the next draw reuses the same pipeline.
template<class Cmd, class Emit>
inline void Execute(Cmd cmd, Action a, bool discard, bool writes, Emit emit) {
    if (a == Action::Omit) return;
    if (a == Action::Discard && !discard) cmd.setRasterizerDiscardEnable(true);
    if (a == Action::ReadOnly && writes) cmd.setDepthWriteEnable(false);
    emit();
    if (a == Action::ReadOnly && writes) cmd.setDepthWriteEnable(true);
    if (a == Action::Discard && !discard) cmd.setRasterizerDiscardEnable(false);
}

struct Counts {
    Wide tick{}, setup{}, mesh{}, indirect{}, no_ps{}, omitted{}, discard{}, readonly{},
         family_a{}, family_b{}, family_c{}, already_off{};
    Draw last{};
    void Add(Draw d, Action action, bool writes, bool killed) {
        if (d.Setup()) { ++setup; return; }
        ++mesh;
        indirect += d.indirect;
        no_ps += !d.ps;
        omitted += action == Action::Omit;
        discard += action == Action::Discard && !killed;
        readonly += action == Action::ReadOnly && writes;
        already_off += killed || !writes;
        family_a += !d.ps && d.vs == 0x05e95f5f;
        family_b += d.vs == 0x004e11d3 && d.ps == 0xb927fe9c;
        family_c += d.ps == 0x4e76b84d;
        last = d;
    }
    void Print(const char* kind) const {
        std::printf("ER85 shadow %s mode=%u tick=%llu setup=%llu mesh=%llu indirect=%llu no_ps=%llu "
                    "omit=%llu discard=%llu write_off=%llu already_off=%llu "
                    "vs05e95f5f=%llu pair004e11d3=%llu ps4e76b84d=%llu last=%08x/%08x\n",
                    kind,Mode(),tick,setup,mesh,indirect,no_ps,omitted,discard,readonly,already_off,
                    family_a,family_b,family_c,last.vs,last.ps);
    }
};
inline std::mutex gate;
inline Counts window;
inline std::array<Counts,8> recent;
inline unsigned cursor{};
inline Action Record(Wide tick, Draw d, bool writes, bool killed) {
    const auto action = Select(Mode(),d);
    std::lock_guard lock{gate};
    if (!cursor || recent[(cursor-1)%recent.size()].tick != tick) {
        auto& item = recent[cursor++%recent.size()];
        item = {};
        item.tick = tick;
    }
    recent[(cursor-1)%recent.size()].Add(d,action,writes,killed);
    window.tick = tick;
    window.Add(d,action,writes,killed);
    return action;
}
inline void Periodic() {
    Counts sample;
    {
        std::lock_guard lock{gate};
        sample = window;
        window = {};
    }
    if (sample.tick) sample.Print("window");
}
inline void LossReport() {
    std::lock_guard lock{gate};
    for (unsigned i=0; i<cursor && i<recent.size(); ++i)
        recent[(cursor-1-i)%recent.size()].Print("recorded");
}
} // namespace Vulkan::ShadowProbe
