// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace Vulkan::ShadowProbe {
using Wide = unsigned long long;
enum class Action { Normal, Omit, Discard, ReadOnly, EmptyScissor, NoDepth, DepthOnly, DisableOptimization, NoSample, DepthNoSample };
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
constexpr bool OtherPS(Draw d) {
    return d.ps && !d.Setup() && d.ps != 0x4e76b84d &&
           !(d.vs == 0x004e11d3 && d.ps == 0xb927fe9c);
}
constexpr bool Pair11(Draw d) { return d.vs == 0x6698e929 && d.ps == 0xb28edf25; }
constexpr bool Pair12(Draw d) { return d.vs == 0x41dd2f90 && d.ps == 0x8822fc3b; }
constexpr Action Select(unsigned mode, Draw d) {
    if (d.Setup()) return Action::Normal;
    switch (mode) {
    case 1: return Action::Omit;
    case 2: return Action::Discard;
    case 3: return Action::ReadOnly;
    case 4: if (!d.ps) return Action::Omit; break;
    case 5: if (d.ps) return Action::Omit; break;
    case 9:
        if (OtherPS(d)) return Action::Omit;
        [[fallthrough]];
    case 6: if (d.vs == 0x05e95f5f && !d.ps) return Action::Omit; break;
    case 10: if (OtherPS(d)) return Action::Omit; break;
    case 11: if (Pair11(d)) return Action::Omit; break;
    case 12: if (Pair12(d)) return Action::Omit; break;
    case 13: if (Pair11(d) || Pair12(d)) return Action::Omit; break;
    case 14: if (Pair11(d)) return Action::Discard; break;
    case 15: if (Pair11(d)) return Action::ReadOnly; break;
    case 16: if (Pair11(d)) return Action::EmptyScissor; break;
    case 17: if (Pair11(d)) return Action::NoDepth; break;
    case 18: if (Pair11(d)) return Action::DepthOnly; break;
    case 19: if (Pair11(d)) return Action::DisableOptimization; break;
    case 20: if (Pair11(d)) return Action::NoSample; break;
    case 21: if (Pair11(d)) return Action::DepthNoSample; break;
    case 7: if (d.vs == 0x004e11d3 && d.ps == 0xb927fe9c) return Action::Omit; break;
    case 8: if (d.ps == 0x4e76b84d) return Action::Omit; break;
    }
    return Action::Normal;
}
// Decide only at recording time. The pipeline cache has no draw order.
constexpr Action AtOrdinal(unsigned mode, Draw d, Wide prior) {
    if (Pair11(d) && ((mode == 22 && prior < 12) ||
                      (mode == 23 && prior >= 12 && prior < 24)))
        return Action::EmptyScissor;
    return Select(mode,d);
}
constexpr bool NoSample(Action a) {
    return a == Action::NoSample || a == Action::DepthNoSample;
}
constexpr bool WithoutPS(Action a) {
    return a == Action::DepthOnly || a == Action::DepthNoSample;
}
constexpr bool Variant(Action a) {
    return WithoutPS(a) || NoSample(a) || a == Action::DisableOptimization;
}
constexpr Action Resolve(Action a, bool available) {
    return Variant(a) && !available ? Action::Normal : a;
}
inline unsigned Mode() {
    static const unsigned mode = [] {
        const auto* s = std::getenv("BB_ELDEN_SHADOW_TEST");
        if (s && s[0] == '2' && s[1] >= '0' && s[1] <= '3' && !s[2])
            return 20u + unsigned(s[1]-'0');
        if (s && s[0] == '1' && s[1] >= '0' && s[1] <= '9' && !s[2])
            return 10u + unsigned(s[1]-'0');
        return s && s[0] >= '0' && s[0] <= '9' && !s[1] ? unsigned(s[0]-'0') : 0u;
    }();
    return mode;
}
// Keep prior dynamic state intact even when the next draw reuses the same pipeline.
template<class Cmd, class Emit>
inline void Execute(Cmd cmd, Action a, bool discard, bool writes, bool test, Emit emit) {
    if (a == Action::Omit) return;
    if (a == Action::Discard && !discard) cmd.setRasterizerDiscardEnable(true);
    const bool disable_write = writes && (a == Action::ReadOnly || a == Action::NoDepth);
    if (disable_write) cmd.setDepthWriteEnable(false);
    if (a == Action::NoDepth && test) cmd.setDepthTestEnable(false);
    emit();
    if (a == Action::NoDepth && test) cmd.setDepthTestEnable(true);
    if (disable_write) cmd.setDepthWriteEnable(true);
    if (a == Action::Discard && !discard) cmd.setRasterizerDiscardEnable(false);
}

struct Counts {
    Wide tick{}, setup{}, mesh{}, indirect{}, no_ps{}, omitted{}, discard{}, readonly{},
         family_a{}, family_b{}, family_c{}, already_off{};
    Draw last{}, last_kept{};
    struct Group {
        unsigned vs{}, ps{};
        Wide total{}, kept{}, indexed{}, indirect{}, direct_elements{};
    };
    std::array<Group, 10> groups{};
    unsigned used{};
    Wide other{}, overflow{};
    // Independent of the bounded list of distinct pairs in busy windows.
    Wide pair11{}, pair12{}, kept11{}, kept12{};
    Wide elements11{}, indirect11{}, raster11{}, depth11{};
    Wide empty11{}, test11{}, omitted_ps11{}, late_ticks{};
    Wide depth_only11{}, no_opt11{}, fallback11{};
    Wide sample_off11{}, load18{}, load19{};
    Wide load91{}, exact301{}, first_empty{}, second_empty{};
    struct Item {
        unsigned count, instances, width, height;
        bool indexed, indirect, empty;
    };
    std::array<Item,24> order{};
    bool Load91() const {
        return setup == 2 && !indirect && mesh >= 298 && mesh <= 301 &&
               pair11 == 24 && pair12 == 36 && elements11 == 89193;
    }
    void Capture(Draw d, Action action, unsigned width, unsigned height) {
        if (Pair11(d) && pair11 < order.size()) {
            order[pair11] = {d.count,d.instances,width,height,d.indexed,d.indirect,
                             action == Action::EmptyScissor};
        }
    }
    void PrintOrder() const {
        if (!pair11) return;
        char line[1792]{};
        int pos = std::snprintf(line,sizeof(line),
            "ER92 order tick=%llu mesh=%llu pair11=%llu first24=type:count*instances@original_scissor(-empty) ",
            tick,mesh,pair11);
        for (unsigned i=0; i<pair11 && i<order.size() && pos>=0 && unsigned(pos)<sizeof(line); ++i) {
            const auto& e = order[i];
            pos += std::snprintf(line+pos,sizeof(line)-pos,"%u:%c%u*%u@%ux%u%s ", i+1,
                e.indirect ? 'M' : e.indexed ? 'I' : 'D',e.count,e.instances,e.width,e.height,
                e.empty ? "-" : "");
        }
        std::puts(line);
    }
    bool Load18() const {
        return setup == 2 && !indirect && mesh >= 307 && mesh <= 310 &&
               no_ps >= 106 && no_ps <= 109 && pair11 >= 24 && pair11 <= 26 && pair12 == 36;
    }
    bool Load19() const {
        return setup == 2 && !indirect && mesh == 332 && no_ps == 177 &&
               pair11 == 24 && pair12 == 36;
    }
    bool LateLoad() const {
        return setup == 2 && mesh == 337 && !indirect && no_ps == 167 &&
               pair11 == 23 && pair12 == 40 && elements11 == 81096;
    }
    bool Transition() const {
        return setup == 2 && mesh >= 337 && mesh <= 339 && !indirect &&
               pair11 >= 27 && pair11 <= 29 && pair12 == 36;
    }
    void GroupPS(Draw d, bool keep) {
        ++other;
        if (Pair11(d)) { ++pair11; kept11 += keep; }
        if (Pair12(d)) { ++pair12; kept12 += keep; }
        unsigned i = 0;
        while (i < used && (groups[i].vs != d.vs || groups[i].ps != d.ps)) ++i;
        if (i == groups.size()) { ++overflow; return; }
        if (i == used) groups[used++] = Group{d.vs, d.ps};
        auto& g = groups[i];
        ++g.total;
        g.kept += keep;
        g.indexed += d.indexed;
        g.indirect += d.indirect;
        if (!d.indirect) g.direct_elements += Wide(d.count) * d.instances;
    }
    void Add(Draw d, Action action, bool writes, bool killed, bool test = true, bool omitted_ps = false) {
        if (d.Setup()) { ++setup; return; }
        ++mesh;
        indirect += d.indirect;
        no_ps += !d.ps;
        omitted += action == Action::Omit;
        discard += action == Action::Discard && !killed;
        readonly += (action == Action::ReadOnly || action == Action::NoDepth) && writes;
        already_off += killed || !writes;
        family_a += !d.ps && d.vs == 0x05e95f5f;
        family_b += d.vs == 0x004e11d3 && d.ps == 0xb927fe9c;
        family_c += d.ps == 0x4e76b84d;
        if (Pair11(d)) {
            if (d.indirect) ++indirect11;
            else elements11 += Wide(d.count) * d.instances;
            const bool raster = !killed && action != Action::Omit && action != Action::Discard;
            raster11 += raster;
            empty11 += action == Action::EmptyScissor;
            test11 += raster && test && action != Action::NoDepth;
            omitted_ps11 += omitted_ps || WithoutPS(action);
            depth_only11 += WithoutPS(action);
            sample_off11 += NoSample(action);
            no_opt11 += action == Action::DisableOptimization;
            depth11 += raster && writes && action != Action::ReadOnly && action != Action::NoDepth;
        }
        last = d;
        if (action != Action::Omit) last_kept = d;
        if (OtherPS(d)) GroupPS(d, action != Action::Omit);
    }
    void Print(const char* kind) const {
        std::printf("ER92 shadow %s mode=%u tick=%llu setup=%llu mesh=%llu indirect=%llu no_ps=%llu "
                    "omit=%llu discard=%llu write_off=%llu already_off=%llu "
                    "vs05e95f5f=%llu pair004e11d3=%llu ps4e76b84d=%llu seen=%08x/%08x "
                    "kept=%llu last_kept=%08x/%08x other_ps=%llu overflow=%llu "
                    "pair11=%llu kept11=%llu pair12=%llu kept12=%llu "
                    "elements11=%llu indirect11=%llu raster_enabled11=%llu depth_write_enabled11=%llu "
                    "empty11=%llu depth_test_enabled11=%llu pipeline_omit_ps11=%llu late_ticks=%llu "
                    "depth_only11=%llu no_opt11=%llu fallback11=%llu sample_off11=%llu load18=%llu load19=%llu "
                    "load91=%llu exact301=%llu empty_first=%llu empty_second=%llu\n",
                    kind,Mode(),tick,setup,mesh,indirect,no_ps,omitted,discard,readonly,already_off,
                    family_a,family_b,family_c,last.vs,last.ps,mesh-omitted,
                    last_kept.vs,last_kept.ps,other,overflow,pair11,kept11,pair12,kept12,
                    elements11,indirect11,raster11,depth11,empty11,test11,omitted_ps11,late_ticks,
                    depth_only11,no_opt11,fallback11,sample_off11,load18,load19,
                    load91,exact301,first_empty,second_empty);
        if (!used) return;
        char line[1536]{};
        int pos = std::snprintf(line, sizeof(line),
            "ER92 other_ps %s tick=%llu vs/ps:total/kept/indexed/indirect/direct_elements",kind,tick);
        for (unsigned i=0; i<used && pos>=0 && unsigned(pos)<sizeof(line); ++i) {
            const auto& g = groups[i];
            pos += std::snprintf(line+pos,sizeof(line)-pos," %08x/%08x:%llu/%llu/%llu/%llu/%llu",
                                 g.vs,g.ps,g.total,g.kept,g.indexed,g.indirect,g.direct_elements);
        }
        std::puts(line);
    }
};
inline std::mutex gate;
inline Counts window, matched, transition, comparable;
inline Wide matches{}, transitions{};
inline std::array<Counts,8> recent;
inline unsigned cursor{};
inline Action Record(Wide tick, Draw d, bool writes, bool killed, bool test = true,
                     bool omitted_ps = false, bool available = false,
                     unsigned width = 0, unsigned height = 0) {
    const unsigned mode = Mode();
    std::lock_guard lock{gate};
    if (!cursor || recent[(cursor-1)%recent.size()].tick != tick) {
        if (cursor) {
            const auto& prev = recent[(cursor-1)%recent.size()];
            if (prev.Load91()) {
                ++window.load91;
                if (prev.mesh == 301) ++window.exact301;
                if (!window.exact301 || prev.mesh == 301) comparable = prev;
            }
            window.load18 += prev.Load18();
            window.load19 += prev.Load19();
            if (prev.LateLoad()) ++window.late_ticks;
            if (prev.Transition()) {
                ++transitions;
                transition = prev;
            }
            if (prev.setup == 2 && prev.mesh == 72 && prev.family_a == 62 &&
                prev.other == 10 && !prev.indirect) {
                ++matches;
                matched = prev;
            }
        }
        auto& item = recent[cursor++%recent.size()];
        item = {};
        item.tick = tick;
    }
    auto& current = recent[(cursor-1)%recent.size()];
    const auto requested = AtOrdinal(mode,d,current.pair11);
    const auto action = Resolve(requested,available);
    current.Capture(d,action,width,height);
    if (action == Action::EmptyScissor && current.pair11 < 24) {
        if (current.pair11 < 12) { ++current.first_empty; ++window.first_empty; }
        else { ++current.second_empty; ++window.second_empty; }
    }
    if (requested != action) {
        ++recent[(cursor-1)%recent.size()].fallback11;
        ++window.fallback11;
    }
    recent[(cursor-1)%recent.size()].Add(d,action,writes,killed,test,omitted_ps);
    window.tick = tick;
    window.Add(d,action,writes,killed,test,omitted_ps);
    return action;
}
inline void Periodic() {
    Counts sample, control, heavy, comparison;
    Wide hits, heavy_hits;
    {
        std::lock_guard lock{gate};
        heavy_hits = transitions;
        if (heavy_hits) heavy = transition;
        transitions = 0;
        hits = matches;
        if (hits) control = matched;
        matches = 0;
        if (window.load91) comparison = comparable;
        sample = window;
        window = {};
    }
    if (hits) {
        std::printf("ER92 shadow matched_ticks=%llu last_tick=%llu\n",hits,control.tick);
        control.Print("matched");
    }
    if (heavy_hits) {
        std::printf("ER92 shadow transition_ticks=%llu last_tick=%llu\n",heavy_hits,heavy.tick);
        heavy.Print("transition");
    }
    if (sample.load91) comparison.PrintOrder();
    if (sample.tick || sample.late_ticks) sample.Print("window");
}
inline void LossReport() {
    std::lock_guard lock{gate};
    if (window.tick) window.Print("partial");
    if (window.load91) comparable.PrintOrder();
    if (cursor) recent[(cursor-1)%recent.size()].PrintOrder();
    if (cursor > 1) recent[(cursor-2)%recent.size()].PrintOrder();
    if (transitions) transition.Print("transition");
    if (matches) matched.Print("matched");
    for (unsigned i=0; i<cursor && i<recent.size(); ++i)
        recent[(cursor-1-i)%recent.size()].Print("recorded");
}
} // namespace Vulkan::ShadowProbe
