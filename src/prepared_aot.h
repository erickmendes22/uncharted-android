/* Identity and layout of prepared guest images. Shared by the native preparer,
 * loader and host gates; no game bytes or translation backend are embedded here.
 * AOT identity covers the COMPLETE immutable BBPROBE file, including its link
 * tables. Hash the bytes read into memory, before relocations or runtime patches. */
#ifndef BB_PREPARED_AOT_H
#define BB_PREPARED_AOT_H
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t h[8];
    uint64_t bytes;
    unsigned char block[64];
    size_t used;
} BbPreparedSha256;

static inline uint32_t bb_prepared_rotr(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}
static inline void bb_prepared_sha256_block(BbPreparedSha256 *s, const unsigned char *p) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
    };
    uint32_t w[64];
    for (unsigned i=0;i<16;++i)
        w[i]=(uint32_t)p[4*i]<<24 | (uint32_t)p[4*i+1]<<16 | (uint32_t)p[4*i+2]<<8 | p[4*i+3];
    for (unsigned i=16;i<64;++i) {
        uint32_t x=w[i-15], y=w[i-2];
        uint32_t a=bb_prepared_rotr(x,7)^bb_prepared_rotr(x,18)^(x>>3);
        uint32_t b=bb_prepared_rotr(y,17)^bb_prepared_rotr(y,19)^(y>>10);
        w[i]=w[i-16]+a+w[i-7]+b;
    }
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (unsigned i=0;i<64;++i) {
        uint32_t s1=bb_prepared_rotr(e,6)^bb_prepared_rotr(e,11)^bb_prepared_rotr(e,25);
        uint32_t t1=h+s1+((e&f)^(~e&g))+k[i]+w[i];
        uint32_t s0=bb_prepared_rotr(a,2)^bb_prepared_rotr(a,13)^bb_prepared_rotr(a,22);
        uint32_t t2=s0+((a&b)^(a&c)^(b&c));
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}
static inline void bb_prepared_sha256_init(BbPreparedSha256 *s) {
    static const uint32_t initial[8]={0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
                                     0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    memcpy(s->h,initial,sizeof(initial)); s->bytes=0; s->used=0;
}
static inline void bb_prepared_sha256_update(BbPreparedSha256 *s, const void *data, size_t n) {
    const unsigned char *p=(const unsigned char *)data;
    s->bytes+=n;
    while (n) {
        if (!s->used && n>=64) {
            bb_prepared_sha256_block(s,p); p+=64; n-=64;
        } else {
            size_t take=64-s->used;
            if (take>n) take=n;
            memcpy(s->block+s->used,p,take); s->used+=take; p+=take; n-=take;
            if (s->used==64) { bb_prepared_sha256_block(s,s->block); s->used=0; }
        }
    }
}
static inline void bb_prepared_sha256_finish(BbPreparedSha256 *s, char hex[65]) {
    const uint64_t bits=s->bytes*8;
    unsigned char pad[128]={0x80};
    size_t n=s->used<56 ? 56-s->used : 120-s->used;
    for (unsigned i=0;i<8;++i) pad[n+i]=(unsigned char)(bits>>(56-8*i));
    bb_prepared_sha256_update(s,pad,n+8);
    static const char digits[]="0123456789abcdef";
    for (unsigned i=0;i<32;++i) {
        unsigned b=(s->h[i/4]>>(24-8*(i%4)))&255;
        hex[2*i]=digits[b>>4]; hex[2*i+1]=digits[b&15];
    }
    hex[64]=0;
}
/* Update from precisely the bytes returned by fread, not a second path/open of
 * the input. This also covers import names, relocations and zero-filled ranges. */
static inline size_t bb_prepared_read(FILE *f, void *data, size_t size, BbPreparedSha256 *hash) {
    size_t n=fread(data,1,size,f);
    if (hash) bb_prepared_sha256_update(hash,data,n);
    return n;
}

#define BB_PREPARED_IMAGE_BASE UINT64_C(0x400000)
#define BB_PREPARED_AOT_MODULES 4
typedef struct { uint64_t address,size,flags; } BbPreparedSegment;
typedef struct { uint64_t base,size,init,tls_address,tls_memsz,tls_filesz,tls_module; } BbPreparedLinkedModule;
typedef struct { const char *name; uint64_t offset,size,entry; } BbPreparedAotModule;
typedef struct { size_t count; BbPreparedAotModule modules[BB_PREPARED_AOT_MODULES]; } BbPreparedAotPlan;

/* The names and order are the preparer's BBPROBE5 link contract. The executable
 * owns alignment padding up to libc; PRXs own exactly their recorded ranges.
 * No plugin path or address is taken from an unverified sidecar manifest. */
static inline int bb_prepared_aot_plan(BbPreparedAotPlan *out, uint64_t size, uint64_t entry,
                                      const BbPreparedSegment *segments, size_t ns,
                                      const BbPreparedLinkedModule *linked, size_t nm) {
    static const char *const names[BB_PREPARED_AOT_MODULES]={"eboot","libc.prx","libSceFios2.prx","libSceNpCppWebApi.prx"};
    if (!out || !size || !segments || !ns || nm>=BB_PREPARED_AOT_MODULES || (nm && !linked)) return -1;
    BbPreparedAotPlan p; memset(&p,0,sizeof p);
    p.count=nm+1;
    p.modules[0]=(BbPreparedAotModule){names[0],0,nm ? linked[0].base : size,entry};
    uint64_t previous=0;
    for (size_t i=0;i<p.count;++i) {
        if (i) p.modules[i]=(BbPreparedAotModule){names[i],linked[i-1].base,linked[i-1].size,linked[i-1].init};
        const BbPreparedAotModule *m=&p.modules[i];
        if (!m->size || m->offset<previous || m->offset>=size || m->size>size-m->offset ||
            m->entry<m->offset || m->entry-m->offset>=m->size) return -1;
        previous=m->offset+m->size;
        int executable=0;
        for (size_t s=0;s<ns;++s) {
            const BbPreparedSegment *r=&segments[s];
            if ((r->flags&1) && r->address<=m->entry && m->entry-r->address<r->size) executable=1;
        }
        if (!executable) return -1;
    }
    if (previous!=size) return -1;
    for (size_t s=0;s<ns;++s) {
        const BbPreparedSegment *r=&segments[s];
        if (r->address>size || r->size>size-r->address || r->flags>7) return -1;
        if (!r->size) continue;
        int owned=0;
        for (size_t i=0;i<p.count;++i) {
            const BbPreparedAotModule *m=&p.modules[i];
            if (r->address>=m->offset && r->address-m->offset<=m->size &&
                r->size<=m->size-(r->address-m->offset)) ++owned;
        }
        if (owned!=1) return -1;
    }
    *out=p;
    return 0;
}
static inline int bb_prepared_aot_path(char *out, size_t size, const char *boot, const char *name) {
    if (!out || !size || !boot || !name || strchr(name,'/') || strchr(name,'\\')) return -1;
    const char *slash=strrchr(boot,'/');
    size_t prefix=slash ? (size_t)(slash-boot)+1 : 0;
    if (prefix>size || strlen(name)>size || prefix+strlen(name)+8>size) return -1;
    if (prefix) memcpy(out,boot,prefix);
    int n=snprintf(out+prefix,size-prefix,"aot/%s.so",name);
    return n<0 || (size_t)n>=size-prefix ? -1 : 0;
}
/* Instruction bytes compiled into a plugin cannot be changed in guest memory
 * and then executed as if the plugin had changed too. This deliberately treats
 * literal pools in an executable segment conservatively as code. */
static inline int bb_prepared_aot_code_overlap(const BbPreparedSegment *segments, size_t ns,
                                               uint64_t offset, uint64_t length) {
    if (length>UINT64_MAX-offset) return 1;
    for (size_t i=0;i<ns;++i) {
        const BbPreparedSegment *s=&segments[i];
        if (!(s->flags&1) || !s->size) continue;
        if (s->size>UINT64_MAX-s->address) return 1;
        if (offset<s->address+s->size && s->address<offset+length) return 1;
    }
    return 0;
}
static inline int bb_prepared_aot_write_manifest(FILE *f, const char *sha256, uint64_t image_size,
                                                const BbPreparedAotPlan *plan,
                                                const BbPreparedSegment *segments, size_t ns) {
    if (!f || !sha256 || strlen(sha256)!=64 || !plan) return -1;
    fprintf(f,"{\n  \"format\": \"BBAOT1\",\n  \"boot_sha256\": \"%s\",\n"
              "  \"image_base\": %" PRIu64 ",\n  \"image_size\": %" PRIu64 ",\n  \"modules\": [\n",
            sha256,BB_PREPARED_IMAGE_BASE,image_size);
    for (size_t i=0;i<plan->count;++i) {
        const BbPreparedAotModule *m=&plan->modules[i];
        fprintf(f,"    {\"name\": \"%s\", \"path\": \"aot/%s.so\", \"offset\": %" PRIu64
                  ", \"guest_base\": %" PRIu64 ", \"size\": %" PRIu64 ", \"entry_offset\": %" PRIu64 ", \"exec_ranges\": [",
                m->name,m->name,m->offset,BB_PREPARED_IMAGE_BASE+m->offset,m->size,m->entry);
        size_t written=0;
        for (size_t s=0;s<ns;++s) {
            const BbPreparedSegment *r=&segments[s];
            if (!(r->flags&1) || !r->size || r->address<m->offset || r->address-m->offset>=m->size) continue;
            fprintf(f,"%s{\"offset\": %" PRIu64 ", \"size\": %" PRIu64 "}",written++ ? ", " : "",r->address,r->size);
        }
        fprintf(f,"]}%s\n",i+1<plan->count ? "," : "");
    }
    fputs("  ]\n}\n",f);
    return ferror(f) ? -1 : 0;
}
#endif
