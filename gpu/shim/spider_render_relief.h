// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bbport_android_cpu.h"
#include <atomic>
namespace BbAndroidCpu {
// One shared flag in libbbgpu. Only the measured AOT profile writes it.
inline std::atomic<bool> render_starved{};
inline cpu_set_t RenderPool(std::span<const Core> cores, int prime, int draw, int main, int cmd) {
    cpu_set_t allowed{};
    if (prime<0 || prime>=CPU_SETSIZE || prime==draw) return allowed;

    if (main<0 || cmd<0) return allowed;
    Core top{};
    for (auto c:cores) if (int(c.id)==prime) top=c;
    for (auto c:cores) {
        const int id=int(c.id);
        if (c.id>=CPU_SETSIZE || id==prime || id==draw || id==main || id==cmd) continue;
        const auto speed=top.max_khz ? c.max_khz : c.capacity;
        const auto ref=top.max_khz ? top.max_khz : top.capacity;
        if (!ref || speed*100<ref*72 || (top.capacity && c.capacity*100<top.capacity*65)) continue;
        CPU_SET(c.id,&allowed);
    }
    return allowed;
}

// Select a single fast spare from the original permitted set. Never put
// Render on the recorder or on the last observed Main/Command CPU.
inline int FastSpare(std::span<const Core> cores, int prime, int draw, int main, int cmd) {
    if(main<0 || cmd<0) return -1;
    Core top{};
    for(auto c:cores) if(int(c.id)==prime) top=c;
    int best=-1;
    std::uint64_t score=0;
    for(auto c:cores) {
        const int id=int(c.id);
        if(c.id>=CPU_SETSIZE || id==prime || id==draw || id==main || id==cmd) continue;
        const auto speed=top.max_khz ? c.max_khz : c.capacity;
        const auto ref=top.max_khz ? top.max_khz : top.capacity;
        if(!ref || speed*100 < ref*72 || (top.capacity && c.capacity*100<top.capacity*65)) continue;
        if(speed>=score) {best=id; score=speed;}
    }
    return best;
}

struct RenderRelief {
    static constexpr unsigned Count=24;
    enum Action { Stay, ProbeSpare, Restore, Keep };
    enum Phase { Normal, Testing, Active };
    Phase phase=Normal;
    unsigned count=0, slow=0, cooldown=0, failures=0;
    bool pooled=false;
    RenderLoad sum{}, base{}, latest{};
    std::array<std::uint64_t,Count> frames{};
    std::uint64_t worst=0, base_worst=0;
    void Clear() { count=slow=0; sum={}; worst=0; }
    Action Cancel() {
        Clear(); phase=Normal; failures=std::min(4u,failures+1); cooldown=48u<<failures;
        return Restore;
    }
    Action Feed(const RenderLoad& f) {
        if(cooldown) { --cooldown; return Stay; }
        if (phase!=Normal && pooled && (!f.frame_ns ||
            (f.frame_ns>base_worst+20'000'000 && f.frame_ns>2*base.frame_p95_ns))) {
            latest=f;
            latest.frame_p95_ns=f.frame_ns;
            return Cancel();
        }
        if(!f.frame_ns || f.frame_ns>150'000'000) {
            Clear();
            return phase==Testing ? Cancel() : Stay;
        }
        frames[count++]=f.frame_ns;
        worst=std::max(worst,f.frame_ns);
        sum.frame_ns+=f.frame_ns;
        sum.draws+=f.draws; sum.dispatches+=f.dispatches; sum.upload_bytes+=f.upload_bytes;
        for(unsigned i=0;i<RenderRoleCount;++i) {
            sum.cpu[i].run+=f.cpu[i].run;
            sum.cpu[i].wait+=f.cpu[i].wait;
        }
        slow+=f.cpu[GuestRender].wait>10'000'000;
        if(phase==Testing && count>=8 && (sum.frame_ns>count*(base.frame_ns+2'000'000) ||
            sum.cpu[GuestRender].wait>count*base.cpu[GuestRender].wait)) {
            latest=sum;
            latest.frame_ns/=count; latest.draws/=count;
            latest.cpu[GuestRender].wait/=count;
            latest.frame_p95_ns=FrameP95<std::uint64_t>({frames.data(),count});
            return Cancel();
        }
        if(count<Count) return Stay;
        RenderLoad m=sum;
        m.frame_ns/=Count; m.draws/=Count; m.dispatches/=Count; m.upload_bytes/=Count;
        for(auto& c:m.cpu) {c.wait/=Count;c.run/=Count;}
        m.frame_p95_ns=FrameP95<std::uint64_t>(frames);
        latest=m;
        const auto queue=m.cpu[GuestRender].wait;
        const bool starved=slow*4>=3*Count && queue>=12'000'000 && queue*2>=m.frame_ns &&
            queue>=2*m.cpu[GuestRender].run && m.cpu[Recorder].wait<2'000'000;
        const auto peak=worst;
        Clear();
        if(phase==Testing) {
            if(!ComparableRenderLoad(base,m) || queue*2>base.cpu[GuestRender].wait ||
               m.frame_ns+1'000'000>base.frame_ns || m.frame_p95_ns>base.frame_p95_ns ||
               peak>base_worst) return Cancel();
            for(auto i:{Main,Command,Recorder})
                if(m.cpu[i].wait>base.cpu[i].wait+1'000'000) return Cancel();
            failures=0; phase=Active;
            return Keep;
        }
        if(phase==Active) {
            if (pooled && ComparableRenderLoad(base,m)) {
                for (auto i:{Main,Command,Recorder})
                    if (m.cpu[i].wait>base.cpu[i].wait+1'000'000) return Cancel();
            }
            if(starved || (queue>12'000'000 && slow*4>=3*Count) || (ComparableRenderLoad(base,m) &&
                (m.frame_ns>base.frame_ns || m.frame_p95_ns>base.frame_p95_ns))) return Cancel();
            return Stay;
        }
        if(!starved || m.frame_ns<19'000'000 || m.draws<900) return Stay;
        pooled=failures!=0; base=m; base_worst=peak; phase=Testing;
        return ProbeSpare;
    }
};
}
