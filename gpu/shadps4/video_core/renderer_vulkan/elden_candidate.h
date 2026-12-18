// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <array>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
namespace EldenCandidate {
inline unsigned Mode() {
    static const unsigned mode=[] {
        const char* m=std::getenv("BB_ELDEN_PROFILE221");
        return m && m[0] && !m[1] && (m[0]=='1' || m[0]=='2') ? unsigned(m[0]-'0') : 0u;
    }();
    return mode;
}
inline std::atomic<bool> disabled{false};
inline std::atomic<bool> gpu_trial{true};
inline bool Enabled() {
    return Mode()!=0 && !disabled.load(std::memory_order_relaxed);
}
// Independent experiments must never bypass the paired profile rollback.
inline bool Standalone(const char* key) {
    const char* v=std::getenv(key);
    return Mode()==0 && v && v[0]=='1' && !v[1];
}
inline bool Instance239() {
    static const bool on=Standalone("BB_ELDEN_INSTANCE239");
    return on;
}
inline bool Graphics() {
    return Enabled() && gpu_trial.load(std::memory_order_relaxed);
}
struct Guard {
    std::array<double,12> active{}, total{};
    unsigned size{};
    bool Add(double gpu, double elapsed) {
        active[size]=gpu;
        total[size++]=elapsed;
        if (size<active.size()) return false;
        size=0;
        const auto loses=[](auto values) {
            std::sort(values.begin(),values.end());
            return (values[5]+values[6])*.5 < -0.15 && values[7]<0;
        };
        return loses(active)||loses(total);
    }
};
inline void Observe(double active,double elapsed) {
    if (Mode()!=2 || !Enabled()) return;
    static Guard guard;
    if (guard.Add(active,elapsed)) {
        disabled.store(true,std::memory_order_relaxed);
        std::printf("ER221 automatic rollback: paired GPU or elapsed time regression\n");
    }
}
}
