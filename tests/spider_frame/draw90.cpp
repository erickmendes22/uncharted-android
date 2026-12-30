// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include <cassert>
#include <cstring>
using namespace Vulkan;
struct Check {
    unsigned seq{};
    static void Read(void* p,const u8* bytes,u32 n) {
        auto& state=*static_cast<Check*>(p);
        unsigned v;
        std::memcpy(&v,bytes,sizeof(v));
        assert(v==state.seq++ && n==128 && bytes[127]==u8(v));
    }
};
int main(){
    Check c;
    DrawPipe pipe(Check::Read,&c,true);
    for(unsigned i=0;i<250000;++i){
        BbAndroidCpu::render_starved.store((i/113)%3!=0);
        auto* p=pipe.Begin(128);
        std::memset(p,i,128);
        std::memcpy(p,&i,sizeof(i));
        pipe.Commit(128);
        if(i%29<3 || i%83==0){
            pipe.Drain();
            assert(c.seq==i+1 && pipe.Idle());
        }
        if(i%127==0) std::this_thread::sleep_for(std::chrono::microseconds(15));
    }
    pipe.Drain();
    assert(c.seq==250000);
}
