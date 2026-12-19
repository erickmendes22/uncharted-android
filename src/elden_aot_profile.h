// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "prepared_aot.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <fcntl.h>
#include <unistd.h>

namespace ErAot {
// Never persist translations, guest bytes, pointers or paths supplied by a game.
// Only actual translated entry offsets from immutable readable executable segments.
struct Profile {
    static constexpr unsigned Limit = 16384;
    uintptr_t base{};
    std::array<BbPreparedSegment,64> rx{};
    size_t ranges{};
    std::string path;
    char identity[65]{};
    std::array<uint32_t,Limit> pcs{};
    unsigned count{};
    std::mutex mutex;
    std::atomic<bool> training{false};

    bool Init(const char* file,uintptr_t start,uint64_t size,const BbPreparedSegment* seg,size_t n) {
        if (!file || !*file || !start || !seg || !n || n>64 || !size ||
            size>(512ull<<20) || start>UINTPTR_MAX-size) return false;
        base=start;
        path=file;
        BbPreparedSha256 sha;
        bb_prepared_sha256_init(&sha);
        bb_prepared_sha256_update(&sha,&size,sizeof size);
        bb_prepared_sha256_update(&sha,seg,n*sizeof(*seg));
        for(size_t i=0;i<n;i++){
            const auto& s=seg[i];
            if (s.address>size || s.size>size-s.address || s.address%4096 || s.flags>7) return false;
            for(size_t j=0;j<i;j++)
                if(s.address<seg[j].address+seg[j].size && seg[j].address<s.address+s.size) return false;
            if(s.flags==5 && s.size>=16) rx[ranges++]=s;
        }
        if(!ranges) return false;
        for(size_t i=0;i<ranges;i++)
            bb_prepared_sha256_update(&sha,reinterpret_cast<const void*>(base+rx[i].address),rx[i].size);
        bb_prepared_sha256_finish(&sha,identity);
        return true;
    }
    const BbPreparedSegment* Range(uintptr_t pc) const {
        if(pc<base) return nullptr;
        const auto off=pc-base;
        for(size_t i=0;i<ranges;i++)
            if(off>=rx[i].address && off-rx[i].address<rx[i].size) return &rx[i];
        return nullptr;
    }
    bool Valid(uintptr_t pc) const {
        auto* r=Range(pc);
        return r && pc-base-r->address<=r->size-16;
    }
    void Digest(unsigned n,char (&out)[65]) const {
        BbPreparedSha256 sha;
        bb_prepared_sha256_init(&sha);
        bb_prepared_sha256_update(&sha,identity,sizeof identity);
        bb_prepared_sha256_update(&sha,&n,sizeof n);
        bb_prepared_sha256_update(&sha,pcs.data(),n*sizeof(pcs[0]));
        bb_prepared_sha256_finish(&sha,out);
    }
    bool Load() {
        count=0;
        int fd=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if(fd<0) return false;
        FILE* f=fdopen(fd,"rb");
        if(!f){close(fd);return false;}
        unsigned n=0;
        char digest[65]{},expected[65]{};
        bool ok=fread(&n,sizeof n,1,f)==1 && n && n<=Limit &&
            fread(pcs.data(),sizeof(pcs[0]),n,f)==n &&
            fread(digest,1,sizeof digest,f)==sizeof digest && fgetc(f)==EOF && !ferror(f);
        fclose(f);
        if(!ok) return false;
        Digest(n,expected);
        if(memcmp(expected,digest,sizeof digest)) return false;
        for(unsigned i=0;i<n;i++) if(!Valid(base+pcs[i])) return false;
        count=n;
        return true;
    }
    bool Save() const {
        const std::string tmp=path+".part";
        unlink(tmp.c_str());
        int fd=open(tmp.c_str(),O_WRONLY|O_CLOEXEC|O_EXCL|O_CREAT|O_NOFOLLOW,0600);
        if(fd<0) return false;
        FILE* f=fdopen(fd,"wb");
        if(!f){close(fd);unlink(tmp.c_str());return false;}
        char digest[65];
        Digest(count,digest);
        bool ok=fwrite(&count,sizeof count,1,f)==1 &&
            fwrite(pcs.data(),sizeof(pcs[0]),count,f)==count &&
            fwrite(digest,1,sizeof digest,f)==sizeof digest;
        if(fclose(f) || !ok || rename(tmp.c_str(),path.c_str())) {
            unlink(tmp.c_str());return false;
        }
        return true;
    }
    void Record(uintptr_t pc) {
        if(!training.load(std::memory_order_relaxed) || !Valid(pc)) return;
        std::lock_guard<std::mutex> lock(mutex);
        if(count==Limit) return;
        pcs[count++]=static_cast<uint32_t>(pc-base);
        if(count==Limit) {
            training.store(false,std::memory_order_relaxed);
            std::printf("ER242 AOT profile entries=%u saved=%d\n",count,int(Save()));
        }
    }
};
}
