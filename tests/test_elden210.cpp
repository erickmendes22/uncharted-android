// SPDX-License-Identifier: GPL-2.0-or-later
#include "elden210.h"
#include <cassert>
#include <array>
#include <string_view>
#include <functional>
int main(){
    Er210::WritePages pages;
    assert(!pages.Maybe(0x12345,1));
    for(unsigned i=0;i<100000;i++){
        unsigned long long a=(i*7919ull)<<3;
        unsigned n=(i*71u)%200000+1;
        pages.Add(a,n);
        assert(pages.Maybe(a,n));
        assert(pages.Maybe(a+n-1,1));
        assert(pages.Maybe(a+1,n));
        assert(pages.Maybe(a+(1ull<<34),1));
    }
    pages.Add(~0ull,2);
    assert(pages.Maybe(0,1));
    assert(Er210::Atlas(true,false,8388608));
    assert(!Er210::Atlas(true,true,1));
    assert(!Er210::Atlas(true,false,8388609));
    assert(!Er210::Atlas(false,false,1));
    std::array<char,65536> bytes{};
    auto hash=[&]{return std::hash<std::string_view>{}({bytes.data(),bytes.size()});};
    assert(Er210::Refresh(~0u,hash(),hash()));
    assert(!Er210::Refresh(10,hash(),hash()));
    for(unsigned i: {0,64,4096,32768,65535}) {
        auto h=hash(); bytes[i]^=1;
        assert(Er210::Refresh(10,h,hash()));
    }
}
