// SPDX-License-Identifier: GPL-2.0-or-later
#include "elden_aot_profile.h"
#include <algorithm>
#include <cassert>
#include <thread>
#include <vector>
#include <sys/stat.h>
int main() {
    char dir[]="/tmp/er242-XXXXXX";
    assert(mkdtemp(dir));
    const std::string file=std::string(dir)+"/test.map";
    std::vector<unsigned char> image(131072,0x90);
    const uintptr_t base=reinterpret_cast<uintptr_t>(image.data());
    BbPreparedSegment seg[]={{0,65536,5},{65536,32768,6},{102400,28672,5}};
    ErAot::Profile first;
    assert(first.Init(file.c_str(),base,image.size(),seg,3) && !first.Load());
    assert(!first.Valid(base-1)&&first.Valid(base+65520)&&!first.Valid(base+65521));
    assert(!first.Valid(base+65536)&&!first.Valid(base+100000)&&first.Valid(base+102400));
    assert(!first.Valid(base+image.size())&&!first.Valid(UINTPTR_MAX));
    first.training=true;
    first.Record(base-1);first.Record(base+100000);first.Record(base+67000);
    assert(!first.count);
    std::array<std::thread,8> workers;
    for(unsigned i=0;i<workers.size();i++)workers[i]=std::thread([&,i]{
        for(unsigned j=i;j<first.Limit;j+=8)first.Record(base+j);
    });
    for(auto& t:workers)t.join();
    first.Record(base+30000);
    assert(first.count==first.Limit&&!first.training);
    struct stat st{};
    assert(!stat(file.c_str(),&st) && (st.st_mode&077)==0);
    auto moved=image;
    moved[70000]=0;
    ErAot::Profile warm;
    assert(warm.Init(file.c_str(),reinterpret_cast<uintptr_t>(moved.data()),moved.size(),seg,3));
    assert(warm.Load() && warm.pcs==first.pcs);
    std::sort(warm.pcs.begin(),warm.pcs.end());
    for(unsigned i=0;i<warm.Limit;i++)assert(warm.pcs[i]==i);
    image[128]^=1;
    ErAot::Profile patched;
    assert(patched.Init(file.c_str(),base,image.size(),seg,3)&&!patched.Load()&&!patched.count);
    int fd=open(file.c_str(),O_RDWR);
    assert(fd>=0);
    unsigned char b;
    assert(pread(fd,&b,1,55)==1);b^=1;
    assert(pwrite(fd,&b,1,55)==1 && !warm.Load()&&!warm.count);
    assert(ftruncate(fd,7)==0&&!warm.Load());
    close(fd);
    first.pcs[0]=67584;
    assert(first.Save()&&!warm.Load());
    seg[1].address=4096;
    ErAot::Profile bad;
    assert(!bad.Init(file.c_str(),base,image.size(),seg,3));
    assert(!bad.Init(file.c_str(),base,image.size(),seg,65));
    unlink(file.c_str());rmdir(dir);
    puts("PASS AOT profile bounds, concurrent recording, rebase, patch invalidation and corruption");
}
