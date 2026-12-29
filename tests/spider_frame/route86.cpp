// SPDX-License-Identifier: GPL-2.0-or-later
// Unit-test the actual installed routing functions with mock AOT entry slots.
// Supply handlers with visible side effects, not a simulated game frame.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <atomic>
struct GuestState { unsigned _pad1=0; unsigned fast=0, fallback=0; };
using UnitFn=void (*)(GuestState*);
constexpr uint64_t PauseEntry=1;
constexpr struct { uint64_t offset; } QueryPause{2};
std::atomic<bool> valid{true};
[[gnu::noinline]] bool PauseIfKnown(GuestState* s,uint64_t addr) {
    assert(addr==1);
    if(!valid.load(std::memory_order_acquire)) return false;
    ++s->fast;
    return true;
}
bool QueryPauseIfKnown(GuestState* s,uint64_t addr) {
    assert(addr==2);
    return PauseIfKnown(s,1);
}
void original(GuestState* s){ ++s->fallback; }
struct {
    bool dirty_flags=true,dirty[1]={true},extra[1]={false};
    struct {UnitFn fn=original;} units[1];
} E;
std::atomic<UnitFn> slot{original};
UnitFn CurrentUnitFn(uint64_t){return slot.load();}
void SetUnitFn(uint64_t,UnitFn fn){slot.store(fn);}
#include "routing.inc"
int main(){
    for (int k=0;k<2;++k){
        auto fn=k ? DispatchPause : DispatchQueryPause;
        auto& saved=k ? saved_pause : saved_query_pause;
        slot=original;
        E.extra[0]=true;
        RoutePause(0,fn,saved); assert(slot==original);
        E.extra[0]=false;
        E.dirty[0]=false;
        RoutePause(0,fn,saved); assert(slot==original);
        E.dirty[0]=true;
        RoutePause(0,fn,saved); assert(slot==fn && saved==original);
        RoutePause(0,fn,saved); assert(saved==original);
        GuestState s;
        for(unsigned i=0;i<10000;++i){
            valid=true;
            s._pad1=0; slot.load()(&s);
            s._pad1=1; slot.load()(&s);
            s._pad1=0; valid=false; slot.load()(&s);
        }
        assert(s.fast==10000 && s.fallback==20000);
    }
    puts("AOT86 route, resume and invalidation guards: PASS");
}
