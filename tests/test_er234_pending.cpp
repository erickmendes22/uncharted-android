// Differential test and CPU microbenchmark of pending-write negative lookups.
#include "video_core/renderer_vulkan/er223_pending.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <random>
#include <vector>
using U=std::uint64_t;
struct Write { U lo,hi,serial; };
struct Queue {
    Elden223::PendingMiss memo;
    std::vector<Write> writes;
    U completed{},hits{},checks{};
    void add(U lo,U n,U serial){
        memo.Invalidate();
        for(auto &w:writes) if(lo<=w.hi && w.lo<=lo+n) {
            w={std::min(lo,w.lo),std::max(lo+n,w.hi),serial};
            return;
        }
        writes.push_back({lo,lo+n,serial});
    }
    template<bool use> bool overlap(U lo,U n) {
        if((++checks&63)==0) std::erase_if(writes,[this](Write w){return w.serial<=completed;});
        auto &slot=memo.Slot(lo,n);
        const bool eligible=use && writes.size()>=32;
        if(eligible && memo.Hit(slot,lo,n)){++hits;return false;}
        for(auto w:writes) if(lo<w.hi && w.lo<lo+n && w.serial>completed)return true;
        if(eligible)slot={lo,n,memo.serial};
        return false;
    }
};
static double now(){
    timespec t{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return t.tv_sec*1.e9+t.tv_nsec;
}
template<bool use> static double bench(const std::vector<U>& keys,int len,U &sum,U &hits) {
    Queue q;
    for(int i=0;i<len;i++)q.add(i*16384,32,i+1);
    double start=now();
    for(size_t i=0;i<keys.size();i++) {
        if(i%32==0)q.add(0,32,len+i+1);
        sum+=q.overlap<use>(keys[i],16);
    }
    double elapsed=now()-start;hits=q.hits;return elapsed/keys.size();
}
int main(){
    Queue a,b;std::mt19937 rng(234);
    for(U i=1;i<=500000;i++){
        U addr=rng()%4096*16,len=1+rng()%80;
        if(i%11==0){a.add(addr,len,i);b.add(addr,len,i);}
        if(i%173==0) a.completed=b.completed=i-170;
        for(int j=0;j<2;j++)assert(a.overlap<false>(addr,len)==b.overlap<true>(addr,len));
    }
    b.memo.serial=~U{0};b.memo.Invalidate();assert(b.memo.serial==1);
    for(auto s:b.memo.table)assert(!s.serial);
    assert(b.hits);
    puts("PASS 1000000 comparisons, pruning, extension, invalidation and rollover");
    for(int len:{8,16,32,64}){
        std::vector<U> keys(320000);
        for(size_t i=0;i<keys.size();i++)
            keys[i]=(i%32 && rng()%100<48)?keys[i-1]:U(rng()%(len-1))*16384+16*(rng()%1024);
        std::vector<double> base,opt;
        U hits=0;
        for(int i=0;i<11;i++){
            U c=0,d=0,z=0;
            if(i%2)base.push_back(bench<false>(keys,len,c,z));
            opt.push_back(bench<true>(keys,len,d,hits));
            if(!(i%2))base.push_back(bench<false>(keys,len,c,z));
            assert(c==d);
        }
        std::sort(base.begin(),base.end());std::sort(opt.begin(),opt.end());
        printf("%d writes %.1f%% hit: %.2f -> %.2f ns/query\n",len,100.*hits/keys.size(),base[5],opt[5]);
    }
}
