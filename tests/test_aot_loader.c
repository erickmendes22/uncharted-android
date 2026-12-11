/* Production loader identity/preflight/patch gates, without GPU or translation.
 * Include the real loader and discard unused executable sections at link time.
 * Only the plugin registration boundary is stubbed: backend ABI/trace execution
 * has a separate gate. Nothing here pretends to execute translated instructions.
 * cc -std=c11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
 *    -I. -Isrc tests/test_aot_loader.c -Wl,--gc-sections -pthread -ldl -o test-aot-loader */
#define BB_GUEST_AOT 1
#define main unused_probe_main
#include "../src/probe.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"check failed: %s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while (0)
static const char digest[]="ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
static unsigned loads,lookups;
static int reject_load,missing_entry;

int guest_aot_load_module(const char *path,const char *name,const char *sha,uint64_t base,uint64_t size) {
    static const char *const expected_names[]={"eboot","libc.prx","libSceFios2.prx","libSceNpCppWebApi.prx"};
    CHECK(loads<4);
    char expected_path[128];
    snprintf(expected_path,sizeof(expected_path),"/fixture/prepared/aot/%s.so",expected_names[loads]);
    CHECK(!strcmp(path,expected_path));
    CHECK(!strcmp(name,expected_names[loads]));
    CHECK(!strcmp(sha,digest));
    CHECK(base==(uint64_t)(uintptr_t)image+loads*65536u);
    CHECK(size==(loads<3 ? 65536u : 8192u));
    ++loads;
    return reject_load && loads==2 ? -1 : 0;
}
const char *guest_aot_last_error(void) { return "fixture identity mismatch"; }
uint64_t guest_aot_trace_count(void) { return 4; }
int guest_aot_has_entry(uint64_t address) {
    CHECK(loads==4); /* Every dependency was loaded before any entry is checked. */
    CHECK(address==(uint64_t)(uintptr_t)image+lookups*65536u+16);
    ++lookups;
    return !(missing_entry && lookups==3);
}

static Segment segs[8];
static void setup(void) {
    module_count=3;
    for (unsigned i=0;i<4;++i) {
        segs[2*i]=(Segment){i*65536u,4096,5};
        segs[2*i+1]=(Segment){i*65536u+4096,4096,6};
        if (i) modules[i-1]=(LinkedModule){i*65536u,i<3 ? 65536u : 8192u,i*65536u+16,0,0,0,0};
    }
    loads=lookups=0; reject_load=missing_entry=0;
}
static void preload(void) {
    preload_aot("/fixture/prepared/boot-linked.bin",digest,3*65536u+8192,16,segs,8);
}
static void expect_failure(void (*fn)(void)) {
    fflush(NULL);
    pid_t child=fork(); CHECK(child>=0);
    if (!child) {
        FILE *discard=freopen("/dev/null","w",stderr); (void)discard;
        discard=freopen("/dev/null","w",stdout); (void)discard;
        fn(); _exit(0);
    }
    int status=0; CHECK(waitpid(child,&status,0)==child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status)==1);
}
static void rejected_module(void) { reject_load=1; preload(); }
static void missing_startup(void) { missing_entry=1; preload(); }
static void overlapping_modules(void) { modules[1].base=65536; preload(); }
static void wrong_initializer(void) { modules[0].init=modules[1].init; preload(); }
static void segment_crosses_module(void) { segs[0].size=65537; preload(); }

static void hash_vectors(void) {
    static const struct { const char *text,*sha; } cases[]={
        {"","e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc",digest},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };
    for (size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        BbPreparedSha256 hash; char got[65];
        bb_prepared_sha256_init(&hash);
        for (const char *p=cases[i].text;*p;++p) bb_prepared_sha256_update(&hash,p,1);
        bb_prepared_sha256_finish(&hash,got);
        CHECK(!strcmp(got,cases[i].sha));
    }
    BbPreparedSha256 hash; char got[65]; char as[1000]; memset(as,'a',sizeof(as));
    bb_prepared_sha256_init(&hash);
    for (unsigned i=0;i<1000;++i) bb_prepared_sha256_update(&hash,as,sizeof(as));
    bb_prepared_sha256_finish(&hash,got);
    CHECK(!strcmp(got,"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));

    /* The actual probe reader covers the exact bytes consumed from its boot
     * FILE. An unrelated patch stream must not alter the boot identity. */
    FILE *boot=tmpfile(),*patch=tmpfile(); CHECK(boot && patch);
    unsigned char data[137]; for (unsigned i=0;i<sizeof(data);++i) data[i]=(unsigned char)i;
    CHECK(fwrite(data,1,sizeof(data),boot)==sizeof(data)); rewind(boot);
    CHECK(fwrite(data,1,8,patch)==8); rewind(patch);
    aot_boot_file=boot; bb_prepared_sha256_init(&aot_boot_hash);
    CHECK(read64(boot)==UINT64_C(0x0706050403020100));
    CHECK(read64(patch)==UINT64_C(0x0706050403020100));
    unsigned char rest[129]; CHECK(read_input(boot,rest,sizeof(rest))==sizeof(rest));
    CHECK(!memcmp(rest,data+8,sizeof(rest)));
    CHECK(aot_boot_hash.bytes==sizeof(data));
    bb_prepared_sha256_finish(&aot_boot_hash,got);
    aot_boot_file=NULL; fclose(boot); fclose(patch);
    char expected[65]; bb_prepared_sha256_init(&hash);
    bb_prepared_sha256_update(&hash,data,sizeof(data)); bb_prepared_sha256_finish(&hash,expected);
    CHECK(!strcmp(got,expected));
}
static void put64_test(FILE *f,uint64_t value) {
    unsigned char b[8]; for (unsigned i=0;i<8;++i) b[i]=(unsigned char)(value>>(i*8));
    CHECK(fwrite(b,1,8,f)==8);
}
static char patch_name[128];
static Reloc patch_reloc;
static void run_patch(void) { apply_patches(patch_name,segs,8,&patch_reloc,1); }
static void write_patch(uint64_t offset,uint64_t length,uint64_t value) {
    FILE *f=fopen(patch_name,"wb"); CHECK(f);
    CHECK(fwrite("BBPATCH2",1,8,f)==8); put64_test(f,0x400000); put64_test(f,1);
    put64_test(f,offset); put64_test(f,length);
    unsigned char b[8]; for (unsigned i=0;i<8;++i) b[i]=(unsigned char)(value>>(i*8));
    CHECK(fwrite(b,1,(size_t)length,f)==length); CHECK(!fclose(f));
}
static void patch_guards(void) {
    snprintf(patch_name,sizeof(patch_name),"/tmp/bb-aot-patch-%ld.bin",(long)getpid());
    patch_reloc=(Reloc){4096,0,32,0};
    write_patch(4096,8,0x400020);
    run_patch();
    uint64_t p; memcpy(&p,image+4096,8);
    CHECK(p==(uint64_t)(uintptr_t)image+32); /* Real post-relocation data pointer rebasing. */
    write_patch(4104,8,UINT64_C(0x123456789abcdef0)); run_patch();
    memcpy(&p,image+4104,8); CHECK(p==UINT64_C(0x123456789abcdef0));
    write_patch(4096,4,0x400020); expect_failure(run_patch); /* Partial relocation. */
    write_patch(16,1,0x90); expect_failure(run_patch); /* Compiled instruction. */
    remove(patch_name);
    CHECK(bb_prepared_aot_code_overlap(segs,8,4095,2));
    CHECK(!bb_prepared_aot_code_overlap(segs,8,4096,1));
    CHECK(bb_prepared_aot_code_overlap(segs,8,UINT64_MAX,2));
}
int main(void) {
    alarm(15);
    hash_vectors();
    image=calloc(1,3*65536u+8192); CHECK(image);
    setup(); preload(); CHECK(loads==4 && lookups==4);
    setup(); expect_failure(rejected_module);
    setup(); expect_failure(missing_startup);
    setup(); expect_failure(overlapping_modules);
    setup(); expect_failure(wrong_initializer);
    setup(); expect_failure(segment_crosses_module);
    setup(); patch_guards();
    char path[80]; CHECK(!bb_prepared_aot_path(path,sizeof(path),"boot.bin","eboot"));
    CHECK(!strcmp(path,"aot/eboot.so"));
    CHECK(bb_prepared_aot_path(path,8,"boot.bin","eboot"));
    CHECK(bb_prepared_aot_path(path,sizeof(path),"boot.bin","../eboot"));
    free(image);
    printf("PASS: AOT loader identity/preload/data-relocation/code-patch gate (%u checks)\n",checks);
    return 0;
}
