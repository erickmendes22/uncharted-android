// SPDX-License-Identifier: GPL-2.0-or-later
#include "spider_render_relief.h"
#include <cassert>
#include <thread>
#include "video_core/renderer_vulkan/vk_intervals.h"
using namespace BbAndroidCpu;
int main() {
    for (unsigned size : {511u,512u,650u,1449u}) {
        Vulkan::LinearIntervals intervals;
        intervals.Boundary(false);
        for(int cycle=0;cycle<2;++cycle) {
            for(unsigned i=0;i<size;++i) intervals.Draw();
            intervals.Boundary(true);
            intervals.Boundary(false);
        }
        for(unsigned i=0;i<47;++i) intervals.Draw();
        assert(!intervals.Due(8));
        intervals.Draw();
        assert(!intervals.Due(3));
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        assert(!intervals.Take(8,[]{return 1;}));
        assert(intervals.Take(8,[]{return 0;})==(size>=512));
        for(unsigned i=48;i<size;++i) {
            intervals.Draw();
            assert(!intervals.Due(8));
        }
    }
    for (int main=-1;main<8;++main) for (int cmd=-1;cmd<8;++cmd)
    for (unsigned bits=0; bits<64; ++bits) {
        std::array<Core,8> cores{};
        std::array<cpu_set_t,RenderRoleCount> allowed{};
        for (unsigned i=0;i<8;++i) {
            cores[i]={i,i>=6?1024u:800u,i>=6?4600u:((1u<<i)&bits)?3600u:2200u};
            for (auto& mask:allowed) CPU_SET(i,&mask);
        }
        auto plan=FixedRenderLayout(cores,allowed);
        auto mask=StableRenderMask(cores,plan,main,cmd);
        assert(CPU_ISSET(6,&mask) && !CPU_ISSET(7,&mask));
        int count=1;
        for(int i=0;i<6;++i) {
            bool eligible=(bits&(1u<<i)) && i!=main && i!=cmd;
            assert(!CPU_ISSET(i,&mask) || eligible);
            count+=eligible;
        }
        assert(CPU_COUNT(&mask)==std::min(4,count));
        assert(CPU_COUNT(&plan.masks[Recorder])==1 && CPU_ISSET(7,&plan.masks[Recorder]));
        for (auto role:{Main,Command}) assert(CPU_EQUAL(&plan.masks[role],&allowed[role]));
    }
}
