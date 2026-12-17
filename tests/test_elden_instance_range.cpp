// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_instance_range.h"
#include <cassert>
#include <cstdio>
#include <algorithm>
using namespace Vulkan::EldenInstance;
int main() {
    Shape s{4096,32768,Bytes,Bytes,45,1,1,64,2880,true,true,true};
    assert(s.Valid());
    for (unsigned i=0;i<14;++i) {
        auto a=s;
        switch(i) {
        case 0:a.src++; break;case 1:a.dst++;break;case 2:a.limit--;break;
        case 3:a.limit++;break;case 4:a.lanes/=2;break;case 5:a.src_bytes--;break;
        case 6:a.dst_bytes+=4;break;case 7:a.dst=a.src+Bytes-4;break;
        case 8:a.groups--;break;case 9:a.linear=false;break;case 10:a.immutable=false;break;
        case 11:a.detached=false;break;case 12:a.dst=~U{}-3;break;case 13:a.z++;break;
        }
        assert(!a.Valid());
    }
    unsigned good=0, total=0;
    for(unsigned first=0;first<=241;++first) for(unsigned count=0;count<=241;++count)
    for(unsigned delta : {0,16,32,48}) {
        bool ok=count!=0;
        for(unsigned i=0;i<count && ok;++i) ok=delta+(first+i)*48+16<=Bytes;
        bool fits=Fits(s.dst,s.dst+delta,Bytes,48,16,first,count,1,true);
        assert(ok==fits);good+=fits;++total;
    }
    assert(!Fits(s.dst,s.dst,Bytes,48,16,0,241,1,true));
    assert(!Fits(s.dst,s.dst,Bytes,48,16,0,1,2,true));
    assert(!Fits(s.dst,s.dst,Bytes,48,16,0,1,1,false));
    assert(!Fits(s.dst,s.dst,Bytes,48,16,~0u,2,1,true));
    assert(!Fits(s.dst,s.dst+32,Bytes-33,48,16,0,240,1,true));
    std::printf("direct fetch oracle %u/%u fit, all checks passed\n",good,total);
}
