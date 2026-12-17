// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/elden_versioned_input.h"
#include "video_core/renderer_vulkan/elden_candidate.h"
#include <array>
#include <cassert>
#include <cstdio>
using namespace Vulkan::EldenInstance;
int main() {
    constexpr U dst=32768;
    constexpr Shape normal{4096,dst,Bytes,Bytes,45,1,1,64,2880,true,true,true};
    for (unsigned mask=0;mask<32;mask++) {
        assert(Accept(normal,mask&1,mask&2,mask&4,mask&8,mask&16)==(mask==31));
    }
    unsigned checked=0;
    for (unsigned offset: {0u,16u,32u,48u}) {
        for (unsigned start=0;start<=241;start++) {
            for (unsigned n=1;n<=241;n++) {
                const Fetch f{dst+offset,Bytes,48,16,start,n,1,true};
                auto slice=Slice(dst,4096,f);
                bool inside=true;
                for (unsigned i=start;i<start+n;i++)
                    if (offset+48*i+16>Bytes) inside=false;
                // A full descriptor always retains its original robust bounds.
                const U expected=(offset==0 || inside) ? Bytes-offset : 0;
                assert(slice==expected);
                checked++;
            }
        }
    }
    Fetch exact{dst+32,Bytes,48,16,0,240,1,true};
    assert(Slice(dst,4096,exact)==Bytes-32);
    assert(!Slice(dst,~U{}-7,exact));
    assert(!Slice(dst,4097,exact));
    exact.direct_instance=false;
    assert(!Slice(dst,4096,exact));
    exact.direct_instance=true;
    exact.divisor=2;
    assert(!Slice(dst,4096,exact));
    exact.divisor=1;
    exact.first=~0u;
    assert(!Slice(dst,4096,exact));
    EldenCandidate::Guard guard;
    for (unsigned i=0;i<24;i++) assert(!guard.Add(.4,.25));
    for (unsigned i=0;i<12;i++) assert(guard.Add(-.4,.25)==(i==11));
    for (unsigned i=0;i<12;i++) assert(guard.Add(.4,-.25)==(i==11));
    for (unsigned i=0;i<12;i++) assert(!guard.Add(i==3?-8.:.5,.25));
    std::printf("PASS %u bounded input checks and automatic rollback\n",checked);
}
