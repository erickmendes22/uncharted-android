#include "video_core/buffer_cache/sparse_pool.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
using namespace EldenSparse;
int main() {
    static_assert(PageCount(0) == 0 && PageCount(1023) == 1023);
    static_assert(PageCount(1024) == 1023 && PageCount(0xffffffffu) == 1023);
    static_assert(ValidPage(7 * 16384, 16384, 8));
    static_assert(!ValidPage(8 * 16384, 16384, 8) && !ValidPage(1, 16384, 8));
    static_assert(PriorDraw(1, 0) == 0 && PriorDraw(2, 1) == 0);
    for (unsigned signal = 2; signal <= 65536; ++signal) {
        assert(PriorDraw(signal, signal - 2) == signal - 1);
        assert(!PriorDraw(signal, signal - 1));
    }
    constexpr std::uint64_t requests=6022, total=1043*64, block=16384;
    static_assert(MemoryByteOffset(40,3,14)==43*16384);
    for(unsigned kind=0;kind<3;++kind) {
        std::mt19937 rng(109+kind);
        std::vector<std::uint64_t> sizes(requests,1);
        for(std::uint64_t left=total-requests;left;) {
            unsigned i=rng()%requests;
            const std::uint64_t cap=kind==0?20:kind==1?(i%10==0?128:8):(i%4==0?64:4);
            const auto add=std::min({left,cap-sizes[i],std::uint64_t(1+rng()%16)});
            sizes[i]+=add;left-=add;
        }
        std::shuffle(sizes.begin(),sizes.end(),rng);
        Pool pool; std::vector<std::vector<unsigned>> memory;
        std::size_t current=0, allocations=0; std::uint64_t physical=0, resident=0;
        for(unsigned i=0;i<sizes.size();++i) {
            auto n=sizes[i];auto plan=pool.Reserve(n,block);std::size_t id;
            if(plan.allocate) {
                id=memory.size();memory.emplace_back(plan.allocate,0);++allocations;physical+=plan.allocate;
                if(plan.pooled)current=id;
            } else { assert(plan.pooled);id=current; }
            assert(plan.offset+n<=memory[id].size());
            for(std::uint64_t j=0;j<n;++j){auto& value=memory[id][plan.offset+j];assert(value==0);value=i+1;}
            assert(MemoryByteOffset(plan.offset,n-1,14)/block==plan.offset+n-1);
            resident+=n;
        }
        assert(resident==total&&physical>=resident);assert(allocations<requests);
        std::printf("profile %u: %llu requests -> %zu allocations, resident %.2f MiB, physical %.2f MiB, extra %.2f MiB\n",kind,(unsigned long long)requests,allocations,resident/64.,physical/64.,(physical-resident)/64.);
    }
    Pool p; auto a=p.Reserve(16,block);assert(a.allocate==256&&a.offset==0&&a.pooled);
    auto b=p.Reserve(17,block);assert(b.allocate==17&&!b.pooled);
    auto c=p.Reserve(8,block);assert(c.allocate==0&&c.offset==16&&c.pooled);
    std::puts("PASS: aligned blocks, non-overlap, exact resident pages, migration offsets and dedicated fallback");
}
