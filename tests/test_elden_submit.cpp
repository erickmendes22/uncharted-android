#include "video_core/amdgpu/submit_policy.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
using EldenSubmit::ShouldFlush;
struct Result {double end; unsigned submits;};
Result Run(const std::vector<double>& cpu,const std::vector<double>& gpu,bool adaptive) {
    double now=0, tail=0, work=0;unsigned count=0, submits=0;
    std::vector<double> ends;
    auto flush=[&] {if(!count)return; tail=std::max(tail,now)+work+0.033;ends.push_back(tail);work=0;count=0;++submits;};
    for(std::size_t i=0;i<cpu.size();++i) {
        now+=cpu[i];work+=gpu[i];++count;
        auto pending=std::count_if(ends.begin(),ends.end(),[&](double t){return t>now;});
        if(adaptive&&ShouldFlush(count,8,4,pending,1,3))flush();
    }
    flush();return {tail,submits};
}
int main(){
    static_assert(!ShouldFlush(1,8,4,0,1,3));static_assert(ShouldFlush(4,8,4,0,1,3));
    static_assert(!ShouldFlush(8,8,4,3,1,3));static_assert(ShouldFlush(16,8,4,99,1,3));
    static_assert(!ShouldFlush(7,8,4,2,1,3));static_assert(ShouldFlush(8,8,4,2,1,3));
    std::mt19937 rng(87);
    for(auto total:std::array<std::array<double,2>,4>{{{13,12},{7,19},{19,7},{3,2}}}){
        for(unsigned n: {16u,48u,96u}) {
            double before=0,after=0,batches=0;
            for(unsigned trial=0;trial<500;++trial){
                std::vector<double> c(n),g(n);double cs=0,gs=0;
                for(unsigned i=0;i<n;++i){c[i]=1+rng()%100;g[i]=1+rng()%100;cs+=c[i];gs+=g[i];}
                for(unsigned i=0;i<n;++i){c[i]*=total[0]/cs;g[i]*=total[1]/gs;}
                auto a=Run(c,g,false), b=Run(c,g,true);before+=a.end;after+=b.end;batches+=b.submits;
                assert(b.submits<=(n+3)/4);assert(b.end>=std::max(total[0],total[1]));
            }
            std::printf("CPU %.0f GPU %.0f packets %u: %.2f -> %.2f ms, %.1f submits/frame\n",total[0],total[1],n,before/500,after/500,batches/500);
        }
    }
    std::puts("PASS: 6000 synthetic frame schedules; min batch and queue-depth policy");
}
