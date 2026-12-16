// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <atomic>

namespace Er210 {
inline bool Enabled(const char* key) {
    const char* value = std::getenv(key);
    return !value || *value != '0';
}
inline bool Fast() {
    static const bool on = Enabled("BB_ELDEN_FAST_SETS");
    return on;
}
// Monotonic negative filter. Page aliases and retired writes only cause extra
// exact checks. Never clear a bit while a GPU range can survive.
struct WritePages {
    using U=unsigned long long;
    static constexpr unsigned mask=(1u<<18)-1;
    std::atomic<U> words[(mask+1)/64]{};
    std::atomic<bool> saturated{};
    void Add(U a,U n) {
        if (!n) return;
        if (n>(64ull<<20) || a+n-1<a) { saturated.store(true); return; }
        for (U p=a>>16;p<=((a+n-1)>>16);++p) {
            auto& w=words[(p&mask)>>6];
            const U bit=1ull<<(p&63);
            if (!(w.load(std::memory_order_relaxed)&bit)) w.fetch_or(bit);
        }
    }
    bool Maybe(U a,U n) const {
        if (!n || n>(2ull<<20) || a+n-1<a || saturated.load()) return true;
        for (U p=a>>16;p<=((a+n-1)>>16);++p)
            if (words[(p&mask)>>6].load() & (1ull<<(p&63))) return true;
        return false;
    }
};
constexpr bool Atlas(bool block, bool writable, unsigned long long bytes) {
    return block && !writable && bytes && bytes <= (8u<<20);
}
constexpr bool Refresh(unsigned prevFrame, unsigned long long oldHash, unsigned long long hash) {
    return prevFrame==~0u || oldHash!=hash;
}
struct Stats {
    unsigned paired{}, resident{}, calls{}, keys{}, readonly{}, negative{}, hud{}, checks{}, changed{}, snapshots{};
    unsigned long long pool_bytes{}, copied{}, hashed{};
    std::chrono::steady_clock::time_point start=std::chrono::steady_clock::now();
    void Tick() {
        if ((++calls & 1023) || std::chrono::steady_clock::now()-start < std::chrono::seconds(5)) return;
        std::printf("Elden210 binds=%u pairedStores=%u residentHits=%u prepKeys=%u sameRead=%u noWrite=%u hud=%u atlas=%u changed=%u bytes=%llu snapshots=%u copied=%llu poolBytes=%llu\n",
            calls,paired,resident,keys,readonly,negative,hud,checks,changed,hashed,snapshots,copied,pool_bytes);
        *this=Stats{};
    }
};
inline thread_local Stats stats;
}
