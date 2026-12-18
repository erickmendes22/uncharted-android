#define _GNU_SOURCE
#include "runtime.h"
#include <stdlib.h>

/* The settings menu of the GPU library restarts through probe.c, which tests do not link. */
void runtime_restart(void) { abort(); }
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#ifndef _WIN32
#include <ftw.h>
#endif

typedef int (ABI *Register)(GuestCallback);
typedef int (ABI *RegisterCxa)(void (ABI *)(void *), void *, void *);
typedef int (ABI *Acquire)(uint64_t *);
typedef void (ABI *Guard)(uint64_t *);
typedef int32_t (ABI *AttrInit)(void **);
typedef int32_t (ABI *AttrType)(void **, int);
typedef int32_t (ABI *MutexInit)(void **, void **, const char *);
typedef int32_t (ABI *HandleOp)(void **);
typedef int32_t (ABI *Allocate)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *);
typedef int32_t (ABI *Map)(void **, uint64_t, int, int, int64_t, uint64_t);
typedef int32_t (ABI *Unmap)(void *, uint64_t);
typedef int32_t (ABI *Release)(uint64_t, uint64_t);
#define GET(type, name) ((type)runtime_resolve(name, 0))
typedef void *(ABI *TlsAddress)(const uint64_t *);
typedef void *(ABI *ThreadSelf)(void);
typedef int32_t (ABI *ThreadGetAttr)(void *,void **);
typedef int32_t (ABI *ThreadAffinity)(void **,uint64_t *);
static void *main_identity;
static void *tls_worker(void *unused) {
    (void)unused;
    const uint64_t index[]={2,0};
    unsigned char *p=GET(TlsAddress,"vNe1w4diLCs#p#J")(index);
    assert(p[0]==42 && p[1]==17 && p[31]==0);
    p[0]=99;
    assert(GET(ThreadSelf,"aI+OeCz8xrQ#p#J")()!=main_identity);
    return NULL;
}
static void libc_support(void) {
    static const unsigned char initial[]={42,17};
    runtime_set_libc_tls(initial,sizeof(initial),32);
    const uint64_t index[]={2,0}, last[]={2,31};
    TlsAddress tls=GET(TlsAddress,"vNe1w4diLCs#p#J");
    unsigned char *p=tls(index);
    assert(p[0]==42 && p[1]==17 && p[2]==0 && p[31]==0);
    assert(tls(last)==p+31 && tls(index)==p);
    p[0]=23;
    main_identity=GET(ThreadSelf,"aI+OeCz8xrQ#p#J")();
    pthread_t worker;
    assert(pthread_create(&worker,NULL,tls_worker,NULL)==0);
    assert(pthread_join(worker,NULL)==0);
    assert(p[0]==23 && initial[0]==42);
    void *attr=NULL;
    AttrInit init=GET(AttrInit,"nsYoNRywwNg#p#J");
    ThreadGetAttr get=GET(ThreadGetAttr,"x1X76arYMxU#p#J");
    ThreadAffinity affinity=GET(ThreadAffinity,"8+s5BzZjxSg#p#J");
    HandleOp destroy=GET(HandleOp,"62KCwEMmzcM#p#J");
    uint64_t mask=0;
    assert((uint32_t)init(NULL)==0x80020016);
    assert(init(&attr)==0 && get(main_identity,&attr)==0);
    assert(affinity(&attr,&mask)==0 && mask==0x7f);
    assert((uint32_t)get(&mask,&attr)==0x80020003);
    assert((uint32_t)affinity(&attr,NULL)==0x80020016);
    assert(destroy(&attr)==0 && !attr);
    assert((uint32_t)affinity(&attr,&mask)==0x80020016);
    uint64_t param[8]={64};
    runtime_set_procparam(param);
    assert(GET(ThreadSelf,"959qrazPIrg#p#J")()==param);
    typedef void (ABI *SetHeap)(void **);
    void *heap[10]={0};
    GET(SetHeap,"p5EcQeEeJAE#p#J")(heap);
    assert(runtime_application_heap_api()==heap);
    GET(SetHeap,"p5EcQeEeJAE#p#J")(NULL);
    assert(runtime_application_heap_api()==NULL);
    runtime_set_procparam(NULL);
}
static int order[512], count;
static Register register_plain;
static ABI void first(void) { order[count++]=1; }
static ABI void second(void) { order[count++]=2; }
static ABI void with_arg(void *p) { order[count++]=(int)(uintptr_t)p; }
static ABI void add_handler(void) { order[count++]=4; assert(register_plain(first)==0); }

static void exit_handlers(void) {
    register_plain=GET(Register,"8G2LB+A3rzg#q#q");
    RegisterCxa cxa=GET(RegisterCxa,"tsvEmnenz48#q#q");
    assert(register_plain && cxa);
    assert(register_plain(first)==0);
    assert(cxa(with_arg,(void *)3,(void *)11)==0);
    assert(register_plain(second)==0);
    runtime_finalize((void *)11);
    assert(count==1 && order[0]==3);
    runtime_finalize((void *)11); assert(count==1);
    runtime_finalize(NULL);
    assert(count==3 && order[1]==2 && order[2]==1);
    runtime_finalize(NULL); assert(count==3);
    assert(register_plain(add_handler)==0);
    runtime_finalize(NULL);
    assert(count==5 && order[3]==4 && order[4]==1);
    /* Exercise reallocating the registry and strict LIFO ordering. */
    count=0;
    for (uintptr_t i=0; i<200; ++i) assert(cxa(with_arg,(void *)i,(void *)12)==0);
    runtime_finalize((void *)12);
    assert(count==200);
    for (int i=0; i<200; ++i) assert(order[i]==199-i);
}
static void guards(void) {
    uint64_t state=0;
    Acquire acquire=GET(Acquire,"3GPpjQdAMTw#q#q");
    Guard release=GET(Guard,"9rAeANT2tyE#q#q"), abort_guard=GET(Guard,"2emaaluWzUw#q#q");
    assert(acquire(&state)==1 && state==(UINT64_C(1)<<32));
    abort_guard(&state); assert(state==0);
    assert(acquire(&state)==1);
    release(&state); assert(state==1);
    assert(acquire(&state)==0);
}
static void mutexes(void) {
    AttrInit attr_init=GET(AttrInit,"F8bUHwAG284#p#J");
    AttrType type=GET(AttrType,"iMp8QpE+XO4#p#J");
    HandleOp attr_destroy=GET(HandleOp,"smWEktiyyG0#p#J");
    MutexInit init=GET(MutexInit,"cmo1RIYva9o#p#J");
    HandleOp lock=GET(HandleOp,"9UK1vLZQft4#p#J"), unlock=GET(HandleOp,"tn3VlD0hG60#p#J");
    HandleOp trylock=GET(HandleOp,"upoVrzMHFeE#p#J"), destroy=GET(HandleOp,"2Of0f+3mhhE#p#J");
    void *attr=NULL, *mutex=NULL;
    assert((uint32_t)attr_init(NULL)==0x80020016);
    assert(attr_init(&attr)==0);
    assert((uint32_t)type(&attr,99)==0x80020016);
    assert(type(&attr,2)==0 && init(&mutex,&attr,"recursive-test")==0);
    assert(attr_destroy(&attr)==0 && attr==NULL);
    assert(lock(&mutex)==0 && trylock(&mutex)==0);
    assert((uint32_t)destroy(&mutex)==0x80020010);
    assert(unlock(&mutex)==0 && unlock(&mutex)==0 && destroy(&mutex)==0);
    assert((uint32_t)lock(&mutex)==0x80020016);
    mutex=NULL;
    assert(lock(&mutex)==0); /* static initialization */
    assert((uint32_t)lock(&mutex)==0x8002000b);
    assert((uint32_t)trylock(&mutex)==0x80020010);
    assert(unlock(&mutex)==0 && destroy(&mutex)==0);
}
static void posix_mutexes(void) {
    AttrInit init=GET(AttrInit,"dQHWEsJtoE4#I#J");
    AttrType type=GET(AttrType,"mDmgMOGVUqg#I#J");
    HandleOp destroy_attr=GET(HandleOp,"HF7lK46xzjY#I#J");
    typedef int32_t (ABI *PosixInit)(void **,void **);
    PosixInit mutex_init=GET(PosixInit,"ttHNfU+qDBU#I#J");
    HandleOp lock=GET(HandleOp,"7H0iTOciTLo#I#J");
    HandleOp unlock=GET(HandleOp,"2Z+PpY6CaJg#I#J");
    HandleOp trylock=GET(HandleOp,"K-jXhbt2gn4#I#J");
    HandleOp destroy=GET(HandleOp,"ltCfaGr2JGE#I#J");
    void *a=NULL,*m=NULL;
    assert(init(NULL)==22 && init(&a)==0);
    assert(type(&a,99)==22 && type(&a,2)==0);
    assert(mutex_init(&m,&a)==0 && destroy_attr(&a)==0);
    assert(lock(&m)==0 && trylock(&m)==0 && destroy(&m)==16);
    assert(unlock(&m)==0 && unlock(&m)==0 && destroy(&m)==0);
    m=NULL;
    assert(lock(&m)==0 && lock(&m)==11 && trylock(&m)==16);
    assert(unlock(&m)==0 && destroy(&m)==0);
    assert(!runtime_resolve("dQHWEsJtoE4#q#q",0));
}
static void posix_thread_inheritance(void) {
    typedef int32_t (ABI *SetInherit)(void **, int);
    AttrInit init=GET(AttrInit,"wtkt-teR1so#I#J");
    HandleOp destroy=GET(HandleOp,"zHchY8ft5pk#I#J");
    SetInherit set_inherit=GET(SetInherit,"7ZlAakEf0Qg#I#J");
    void *attr=NULL;
    assert(set_inherit && set_inherit(NULL,0)==22 && set_inherit(&attr,0)==22);
    assert(init(&attr)==0);
    assert(set_inherit(&attr,0)==0 && set_inherit(&attr,4)==0 && set_inherit(&attr,1)==45);
    assert(destroy(&attr)==0 && set_inherit(&attr,0)==22);
}
static void thread_scheduling(void) {
    typedef void *(ABI *Self)(void);
    typedef int32_t (ABI *SetSchedule)(void *,int,const int *);
    typedef int32_t (ABI *GetSchedule)(void *,int *,int *);
    SetSchedule set=GET(SetSchedule,"oIRFTjoILbg#p#J");
    GetSchedule get=GET(GetSchedule,"P41kTWUS3EI#p#J");
    SetSchedule posix_set=GET(SetSchedule,"Xs9hdiD7sAA#I#J");
    GetSchedule posix_get=GET(GetSchedule,"FIs3-UQT9sg#I#J");
    assert(set && get && posix_set && posix_get);
    void *self=GET(Self,"aI+OeCz8xrQ#p#J")();
    int old_policy,old_priority,policy,priority;
    assert(get(self,&old_policy,&old_priority)==0);
    const int normal=700,worker=552;
    /* Same call contract as the eboot after creating HavokWorkerThread. */
    assert(set(self,3,&normal)==0);
    assert(posix_get(self,&policy,&priority)==0 && policy==3 && priority==normal);
    assert(posix_set(self,2,&worker)==0 && runtime_thread_priority()==worker);
    assert((uint32_t)set(NULL,3,&normal)==0x80020016);
    assert(posix_set(self,3,NULL)==22 && posix_get((void *)1,&policy,&priority)==3);
    assert(set(self,old_policy,&old_priority)==0);
}
static void system_display_safe_area(void) {
    typedef int32_t (ABI *SafeArea)(float *);
    SafeArea get=GET(SafeArea,"1n37q1Bvc5Y#V#W");
    struct { float ratio; unsigned char reserved[128]; } data={.ratio=-1.0f,.reserved={0xa5}};
    assert(get && (uint32_t)get(NULL)==0x80a10003);
    assert(get(&data.ratio)==0 && data.ratio==1.0f && data.reserved[0]==0xa5);
}
typedef int32_t (ABI *GetThreadId)(void);
static void check_guest_thread_handle(void *handle) {
    const uint64_t waiter=UINT64_C(1)<<63;
    const uint64_t self=(uintptr_t)handle;
    assert(self>=UINT64_C(0x0800000000) && self<UINT64_C(0x1000000000));
    /* Bink packs the owner and the waiter flag into a single mutex word. */
    atomic_uint_fast64_t owner=0;
    uint_fast64_t observed=0;
    assert(atomic_compare_exchange_strong(&owner,&observed,self));
    atomic_fetch_or(&owner,waiter);
    assert((atomic_load(&owner)&~waiter)==self);
}
static ABI void *guest_thread_identity(void *published) {
    void *self=GET(ThreadSelf,"aI+OeCz8xrQ#p#J")();
    assert(self==*(void **)published);
    check_guest_thread_handle(self);
    return (void *)(uintptr_t)GET(GetThreadId,"EI-5-jlq2dE#p#J")();
}
static void published_guest_thread_identity(void) {
    typedef int32_t (ABI *Create)(void **,void **,void *(ABI *)(void *),void *,const char *);
    typedef int32_t (ABI *Join)(void *,void **);
    Create create=GET(Create,"Jmi+9w9u0E4#I#J");
    Join join=GET(Join,"h9CcP3J0oVM#I#J");
    const int32_t main_id=GET(GetThreadId,"EI-5-jlq2dE#p#J")();
    check_guest_thread_handle(GET(ThreadSelf,"aI+OeCz8xrQ#p#J")());
    void *worker=NULL,*result=NULL;
    assert(create(&worker,NULL,guest_thread_identity,&worker,"guest-id-test")==0);
    const int64_t worker_id=*(const int64_t *)worker;
    assert(worker_id>1 && worker_id!=main_id);
    assert(join(worker,&result)==0 && (uintptr_t)result==(uintptr_t)worker_id);
}
static void wall_time(void) {
    typedef int (ABI *GetTime)(int64_t *,int32_t *);
    GetTime get=GET(GetTime,"n88vx3C5nW8#I#J");
    struct { int64_t value[2]; uint64_t canary; } t={{0,0},0xabcdef};
    struct { int32_t value[2]; uint32_t canary; } z={{0,0},0x123456};
    time_t before=time(NULL);
    assert(get(t.value,z.value)==0);
    time_t after=time(NULL);
    assert(t.value[0]>=before && t.value[0]<=after);
    assert(t.value[1]>=0 && t.value[1]<1000000);
    assert(t.canary==0xabcdef && z.canary==0x123456);
    assert(get(NULL,NULL)==0 && get(NULL,z.value)==0);
    assert(!runtime_resolve("n88vx3C5nW8#q#q",0));
}
static void direct_memory(void) {
    Allocate alloc=GET(Allocate,"rTXw65xmLIA#p#J");
    Map map=GET(Map,"L-Q3LEjIbgA#p#J");
    Unmap unmap=GET(Unmap,"cQke9UuBQOk#p#J");
    Release release=GET(Release,"MBuItvba6z8#p#J");
    int64_t a=-1,b=-1,c=-1;
    const uint64_t pool=536870912, length=16384;
    assert((uint32_t)alloc(0,pool,1,0,0,&a)==0x80020016 && a==-1);
    assert((uint32_t)alloc(0,8192,length,0,0,&a)==0x80020023);
    assert(alloc(0,pool,length,2097152,0,&a)==0 && a==0);
    assert(alloc(0,pool,length,2097152,0,&b)==0 && b==2097152);
    assert(alloc(0,pool,length,16384,0,&c)==0 && c==16384);
    void *x=NULL,*y=NULL,*invalid=NULL;
    assert((uint32_t)map(&invalid,length*2,3,0,b,0)==0x80020016);
    assert(map(&x,length,3,0,a,2097152)==0 && !((uintptr_t)x%2097152));
    assert(map(&y,length,3,0,a,0)==0);
    assert(*(uint64_t *)x==0);
    *(uint64_t *)x=UINT64_C(0xabcdef0123456789);
    assert(*(uint64_t *)y==UINT64_C(0xabcdef0123456789)); /* real shared backing */
    assert((uint32_t)unmap((char *)x+4096,length)==0x80020016); /* unaligned */
    assert(unmap(x,length)==0 && unmap(y,length)==0);
    assert(release(a,length)==0 && release(b,length)==0 && release(c,length)==0);
    assert(alloc(0,pool,length,0,0,&a)==0 && a==0);
    x=NULL; assert(map(&x,length,3,0,a,0)==0);
    assert(*(uint64_t *)x==0); /* released allocation does not leak previous data */
    assert(release(a,length)==0); /* release also unmaps owned mapping */
}
static void prt_aperture(void) {
    typedef int32_t (ABI *SetAperture)(uint32_t,uint64_t,uint64_t);
    typedef int32_t (ABI *GetAperture)(uint32_t,uint64_t *,uint64_t *);
    SetAperture set=GET(SetAperture,"BohYr-F7-is#p#J");
    GetAperture get=GET(GetAperture,"L0v2Go5jOuM#p#J");
    const uint64_t base=UINT64_C(0x1600000000),length=UINT64_C(0x8000000);
    uint64_t address,size;
    assert(set && get && get(0,&address,&size)==0 && address==0 && size==0);
    assert(set(0,base,length)==0);
    assert((uint32_t)set(0,base+1,length)==0x80020016);
    assert((uint32_t)set(3,base,length)==0x80020016);
    assert(get(0,&address,&size)==0 && address==base && size==length);
}
static void direct_type_protection(void) {
    typedef int32_t (ABI *TypeProtect)(void *,uint64_t,int,int);
    typedef int32_t (ABI *QueryType)(uint64_t,int *,void **,void **);
    typedef struct { uintptr_t start, end; uint64_t offset; int32_t protection, type;
                     uint32_t flags; char name[32]; } QueryInfo;
    typedef int32_t (ABI *QueryVirtual)(const void *,int,QueryInfo *,uint64_t);
    TypeProtect protect=GET(TypeProtect,"9bfdLIyuwCY#p#J");
    QueryType query=GET(QueryType,"BC+OG5m9+bw#p#J");
    QueryVirtual virtual_query=GET(QueryVirtual,"rVjRvHJ0X6c#p#J");
    Allocate allocate=GET(Allocate,"rTXw65xmLIA#p#J");
    Map map=GET(Map,"L-Q3LEjIbgA#p#J");
    Unmap unmap=GET(Unmap,"cQke9UuBQOk#p#J");
    Release release=GET(Release,"MBuItvba6z8#p#J");
    const uint64_t page=16384;
    int64_t physical=-1;
    void *address=NULL,*alias=NULL;
    assert(protect && query && allocate(0,3*page,3*page,0,0,&physical)==0 && physical==0);
    assert(map(&address,3*page,3,0,physical,0)==0);
    unsigned char *middle=(unsigned char *)address+page;
    assert(map(&alias,page,3,0,physical+page,0)==0);
    assert((uint32_t)protect(middle,page,3,0x32)==0x80020010);
    assert(unmap(alias,page)==0);
    assert((uint32_t)protect(middle,page,10,0x32)==0x8002000d);
    assert(protect(middle+1,page-1,3,0x32)==0);
    int type=-1;
    void *start=NULL,*end=NULL;
    assert(query(physical+page,&type,&start,&end)==0 &&
           type==3 && (uintptr_t)start==page && (uintptr_t)end==2*page);
    assert(query(physical,&type,NULL,NULL)==0 && type==0);
    assert(unmap(address,3*page)==0);
    alias=NULL;
    assert(map(&alias,2*page,3,0,physical+page,0)==0);
    QueryInfo info;
    assert(virtual_query(alias,0,&info,sizeof(info))==0 && info.type==3);
    assert(virtual_query((char *)alias+page,0,&info,sizeof(info))==0 && info.type==0);
    assert(release(physical,3*page)==0);
    assert(allocate(0,3*page,3*page,0,0,&physical)==0 && physical==0);
    assert(query(physical+page,&type,NULL,NULL)==0 && type==0);
    assert(release(physical,3*page)==0);
}
static void offline_title_storage(void) {
    typedef int32_t (ABI *CreateTitle)(uint32_t,int32_t);
    typedef int32_t (ABI *CreateRequest)(int32_t);
    typedef int32_t (ABI *Poll)(int32_t,int32_t *);
    CreateTitle title=GET(CreateTitle,"1n-dGukBgnY#libSceNpTus");
    CreateRequest request=GET(CreateRequest,"3bh2aBvvmvM#libSceNpTus");
    Poll poll=GET(Poll,"t7b6dmpQNiI#libSceNpTus");
    int32_t result=123;
    assert(title && (uint32_t)title(0,1)==0x80550006);
    assert((uint32_t)title(0,-1)==0x80550007);
    assert(request && (uint32_t)request(0)==0x8055070e);
    assert(poll && (uint32_t)poll(0,&result)==0x8055070e && result==123);
}
#ifndef _WIN32
static void flexible_memory_base(void) {
    typedef int32_t (ABI *MapFlexible)(void **,uint64_t,int,int);
    MapFlexible map_flexible=GET(MapFlexible,"IWIBBdTHit4#p#J");
    Allocate allocate=GET(Allocate,"rTXw65xmLIA#p#J");
    Map map_direct=GET(Map,"L-Q3LEjIbgA#p#J");
    Unmap unmap=GET(Unmap,"cQke9UuBQOk#p#J");
    Release release=GET(Release,"MBuItvba6z8#p#J");
    const uint64_t page=16384;
    void *gpu_base=(void *)(uintptr_t)UINT64_C(0x1000000000);
    void *flexible=NULL;
    assert(map_flexible(&flexible,page,3,0)==0 && flexible==gpu_base);
    assert(unmap(flexible,page)==0);

    runtime_memory_use_ps4_flexible_base(1);
    flexible=NULL;
    void *next=NULL;
    assert(map_flexible(&flexible,page,3,0)==0 && (uintptr_t)flexible==UINT64_C(0x200000000));
    assert(map_flexible(&next,page,3,0)==0 && (uintptr_t)next==(uintptr_t)flexible+page);
    *(uint64_t *)flexible=42;
    int64_t physical=-1;
    assert(allocate(0,page,page,0,0,&physical)==0);
    void *direct=gpu_base;
    assert(map_direct(&direct,page,3,0,physical,0)==0 && direct==gpu_base);
    assert(*(uint64_t *)flexible==42 && *(uint64_t *)direct==0);
    assert(release(physical,page)==0 && unmap(next,page)==0 && unmap(flexible,page)==0);
    runtime_memory_use_ps4_flexible_base(0);
}
#endif
static void memory_primitives(void) {
    typedef void *(ABI *Set)(void *,int,size_t);
    typedef void *(ABI *Copy)(void *,const void *,size_t);
    typedef int (ABI *Compare)(const void *,const void *,size_t);
    char a[16],b[16];
    assert(GET(Set,"8zTFvBIAIN8#q#q")(a,0x5a,sizeof(a))==a);
    assert(GET(Copy,"Q3VBxCXhUHs#q#q")(b,a,sizeof(a))==b);
    assert(GET(Compare,"DfivPArhucg#q#q")(a,b,sizeof(a))==0);
    memcpy(a,"abcdef",7);
    GET(Copy,"+P6FRGH4LfA#q#q")(a+1,a,6);
    assert(memcmp(a,"aabcdef",7)==0);
    typedef size_t (ABI *Length)(const char *);
    Length length=GET(Length,"j4ViWNHEgww#q#q");
    assert(length("")==0 && length("abc\0def")==3 && length("\xff\x80")==2);
}

static HandleOp rw_read, rw_write, rw_tryread, rw_trywrite, rw_unlock, rw_destroy;
typedef struct { int64_t seconds, nanoseconds; } TestTime;
typedef int32_t (ABI *TimedLock)(void **, const TestTime *);
static void rw_setup(void) {
    rw_read=GET(HandleOp,"Ox9i0c7L5w0#p#J"); rw_write=GET(HandleOp,"mqdNorrB+gI#p#J");
    rw_tryread=GET(HandleOp,"XD3mDeybCnk#p#J"); rw_trywrite=GET(HandleOp,"bIHoZCTomsI#p#J");
    rw_unlock=GET(HandleOp,"+L98PIbGttk#p#J"); rw_destroy=GET(HandleOp,"BB+kb08Tl9A#p#J");
    assert(rw_read && rw_write && rw_tryread && rw_trywrite && rw_unlock && rw_destroy);
}

static void imported_clock_and_posix_scope(void) {
    typedef uint64_t (ABI *ProcessClock)(void);
    typedef int32_t (ABI *Sleep)(const TestTime *, TestTime *);
    ProcessClock counter=GET(ProcessClock,"fgxnMeTNUtY#p#J");
    ProcessClock frequency=GET(ProcessClock,"BNowx2l588E#p#J");
    Sleep sleep=GET(Sleep,"NhpspxdjEKU#p#J");
    assert(counter && frequency && sleep && frequency()==1000000000);
    assert(sleep==GET(Sleep,"NhpspxdjEKU#I#J"));
    const TestTime duration={0,1000000};
    uint64_t start=counter();
    assert(sleep(&duration,NULL)==0 && counter()-start>=1000000);

    HandleOp read=GET(HandleOp,"iGjsr1WAtI0#p#J");
    HandleOp write=GET(HandleOp,"sIlRvQqsN2Y#p#J");
    HandleOp unlock=GET(HandleOp,"EgmLo6EWgso#p#J");
    HandleOp destroy=GET(HandleOp,"BB+kb08Tl9A#p#J");
    assert(read && write && unlock && destroy);
    assert(read==GET(HandleOp,"iGjsr1WAtI0#I#J"));
    assert(write==GET(HandleOp,"sIlRvQqsN2Y#I#J"));
    assert(unlock==GET(HandleOp,"EgmLo6EWgso#I#J"));
    void *lock=NULL;
    assert(read(&lock)==0 && write(&lock)==11 && unlock(&lock)==0);
    assert(write(&lock)==0 && unlock(&lock)==0 && destroy(&lock)==0);
    uintptr_t fstat=runtime_resolve("mqQMh1zPPT8#I#J",0);
    uintptr_t rmdir=runtime_resolve("c7ZnT7V1B98#p#J",0);
    assert(fstat && fstat==runtime_resolve("mqQMh1zPPT8#p#J",0));
    assert(rmdir && rmdir==runtime_resolve("c7ZnT7V1B98#I#J",0));
}

static void offline_http2_contexts(void) {
    typedef int32_t (ABI *Http2Init)(int32_t, int32_t, uint64_t, int32_t);
    typedef int32_t (ABI *Http2Term)(int32_t);
    Http2Init init=GET(Http2Init,"3JCe3lCbQ8A#libSceHttp2");
    Http2Term term=GET(Http2Term,"YiBUtz-pGkc#libSceHttp2");
    assert(init && term && !runtime_resolve("3JCe3lCbQ8A#libSceHttp",0));
    assert(init(1,2,0,4)<0 && init(1,2,4096,-1)<0);
    int32_t first=init(1,2,4096,4), second=init(1,2,4096,4);
    assert(first>0 && second>0 && first!=second);
    assert(term(first)==0 && term(first)<0 && term(second)==0);
}
static void rw_lifecycle(void) {
    rw_setup();
    MutexInit init=GET(MutexInit,"6ULAa0fq4jA#p#J");
    void *lock;
    assert((uint32_t)init(NULL,NULL,NULL)==0x80020016);
    assert(init(&lock,NULL,"rw-test")==0);
    assert(rw_read(&lock)==0 && rw_read(&lock)==0);
    assert((uint32_t)rw_trywrite(&lock)==0x80020010);
    assert((uint32_t)rw_write(&lock)==0x8002000b);
    assert((uint32_t)rw_destroy(&lock)==0x80020010);
    assert(rw_unlock(&lock)==0 && rw_unlock(&lock)==0);
    assert((uint32_t)rw_unlock(&lock)==0x80020001);
    assert(rw_write(&lock)==0);
    assert((uint32_t)rw_tryread(&lock)==0x80020010);
    assert((uint32_t)rw_read(&lock)==0x8002000b);
    assert(rw_unlock(&lock)==0 && rw_destroy(&lock)==0);
    assert((uintptr_t)lock==1);
    assert((uint32_t)rw_read(&lock)==0x80020016);
    assert((uint32_t)rw_destroy(&lock)==0x80020016);
    lock=NULL;
    assert(rw_destroy(&lock)==0);
    assert(rw_read(&lock)==0 && rw_unlock(&lock)==0 && rw_destroy(&lock)==0);
    lock=(void *)(uintptr_t)0xdead;
    assert((uint32_t)rw_tryread(&lock)==0x80020016);
}
typedef struct {
    void *lock;
    pthread_barrier_t ready, release, writer_ready;
    _Atomic int value;
} RwFixture;
static void barrier(pthread_barrier_t *b) {
    int e=pthread_barrier_wait(b); assert(e==0 || e==PTHREAD_BARRIER_SERIAL_THREAD);
}
static void *reader_worker(void *context) {
    RwFixture *f=context;
    assert(rw_read(&f->lock)==0);
    barrier(&f->ready); barrier(&f->release);
    assert(atomic_load(&f->value)==0);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void *writer_worker(void *context) {
    RwFixture *f=context;
    assert((uint32_t)rw_trywrite(&f->lock)==0x80020010);
    barrier(&f->writer_ready);
    assert(rw_write(&f->lock)==0);
    atomic_store(&f->value,1);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void *holding_writer(void *context) {
    RwFixture *f=context;
    assert(rw_write(&f->lock)==0);
    barrier(&f->ready); barrier(&f->release);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void fixture_init(RwFixture *f) {
    assert(pthread_barrier_init(&f->ready,NULL,2)==0);
    assert(pthread_barrier_init(&f->release,NULL,2)==0);
    assert(pthread_barrier_init(&f->writer_ready,NULL,2)==0);
}
static void fixture_destroy(RwFixture *f) {
    assert(rw_destroy(&f->lock)==0);
    assert(pthread_barrier_destroy(&f->ready)==0);
    assert(pthread_barrier_destroy(&f->release)==0);
    assert(pthread_barrier_destroy(&f->writer_ready)==0);
}
static void rw_concurrency(void) {
    rw_setup();
    RwFixture f={0}; fixture_init(&f);
    pthread_t reader,writer;
    assert(rw_read(&f.lock)==0);
    assert(pthread_create(&reader,NULL,reader_worker,&f)==0);
    barrier(&f.ready); /* two threads now hold read locks at once */
    assert(rw_unlock(&f.lock)==0);
    assert(pthread_create(&writer,NULL,writer_worker,&f)==0);
    barrier(&f.writer_ready);
    assert((uint32_t)rw_destroy(&f.lock)==0x80020010);
    assert(atomic_load(&f.value)==0);
    barrier(&f.release);
    assert(pthread_join(reader,NULL)==0 && pthread_join(writer,NULL)==0);
    assert(atomic_load(&f.value)==1);
    fixture_destroy(&f);
}
static void rw_timeouts(void) {
    rw_setup();
    TimedLock read_timed=GET(TimedLock,"iPtZRWICjrM#p#J"), write_timed=GET(TimedLock,"adh--6nIqTk#p#J");
    RwFixture f={0}; fixture_init(&f);
    pthread_t writer; assert(pthread_create(&writer,NULL,holding_writer,&f)==0);
    barrier(&f.ready);
    TestTime expired={0,0},invalid={0,1000000000};
    assert((uint32_t)read_timed(&f.lock,&expired)==0x8002003c);
    assert((uint32_t)write_timed(&f.lock,&expired)==0x8002003c);
    assert((uint32_t)read_timed(&f.lock,&invalid)==0x80020016);
    assert((uint32_t)rw_unlock(&f.lock)==0x80020001);
    barrier(&f.release); assert(pthread_join(writer,NULL)==0);
    assert(read_timed(&f.lock,&invalid)==0); /* available lock ignores deadline */
    assert(rw_unlock(&f.lock)==0);
    fixture_destroy(&f);
}
static uint32_t cleanup_key;
static _Thread_local int cleanup_phase;
static ABI void thread_destructors(void) {
    assert(cleanup_phase==0);
    cleanup_phase=1;
}
static ABI void key_destructor(void *value) {
    assert(cleanup_phase==1);
    cleanup_phase=2;
    *(int *)value=1;
}
static ABI void *cleanup_worker(void *arg) {
    typedef int32_t (ABI *SetKey)(uint32_t,void *);
    typedef void (ABI *Leave)(void *);
    assert(GET(SetKey,"+BzXYkqYeLE#p#J")(cleanup_key,arg)==0);
    if (*(int *)arg) GET(Leave,"3kg7rT0NQIs#p#J")(arg);
    return arg;
}
static void thread_cleanup_order(void) {
    typedef void (ABI *SetDtors)(GuestCallback);
    typedef int32_t (ABI *KeyCreate)(uint32_t *,void (ABI *)(void *));
    typedef int32_t (ABI *KeyDelete)(uint32_t);
    typedef int32_t (ABI *Create)(void **,void **,void *(ABI *)(void *),void *,const char *);
    typedef int32_t (ABI *Join)(void *,void **);
    SetDtors set_dtors=GET(SetDtors,"rNhWz+lvOMU#p#J");
    assert(set_dtors && GET(KeyCreate,"geDaqgH9lTg#p#J")(&cleanup_key,key_destructor)==0);
    set_dtors(thread_destructors);
    for (int explicit_exit=0;explicit_exit<2;++explicit_exit) {
        int done=explicit_exit ? -1 : 0;
        void *worker=NULL,*result=NULL;
        assert(GET(Create,"6UgtwV+0zb4#p#J")(&worker,NULL,cleanup_worker,&done,"cleanup-test")==0);
        assert(GET(Join,"onNY9Byn-W8#p#J")(worker,&result)==0);
        assert(result==&done && done==1);
    }
    set_dtors(NULL);
    assert(GET(KeyDelete,"PrdHuuDekhY#p#J")(cleanup_key)==0);
}
static void startup_contracts(void) {
    typedef int32_t (ABI *NoArgs)(void);
    typedef const char *const *(ABI *Arguments)(void);
    typedef int32_t (ABI *Name)(void *,char *);
    typedef int32_t (ABI *Status)(int32_t,int32_t *);
    const char *args[]={"/app0/eboot.bin","offline",NULL};
    runtime_kernel_set_args(2,args);
    assert(GET(NoArgs,"iKJMWrAumPE#p#J")()==2);
    assert(GET(Arguments,"FJmglmTMdr4#p#J")()==args);
    assert(GET(Arguments,"FJmglmTMdr4#p#J")()[2]==NULL);
    runtime_kernel_set_args(0,NULL);

    runtime_thread_attach_main();
    char name[32];
    assert(GET(Name,"How7B8Oet6k#p#J")(GET(ThreadSelf,"aI+OeCz8xrQ#p#J")(),name)==0);
    assert(!strcmp(name,"main"));

    int32_t value=123;
    assert(GET(Status,"fZo48un7LK4#V#W")(123456,&value)==(int32_t)0x80A10003);
    assert(value==123);
    assert(GET(Status,"oPO9U42YpgI#R#S")(1,&value)==0 && value==0);
    value=123;
    assert(GET(Status,"e-ZuhGEoeC4#R#S")(1,&value)==0 && value==0);
    assert(GET(NoArgs,"8Z2Jc5GvGDI#R#S")()==(int32_t)0x80550006);
}

#ifndef _WIN32
static int remove_fixture_entry(const char *path,const struct stat *st,int type,struct FTW *ftw) {
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static void package_path_case(void) {
    char dir[]="/tmp/bb-package-case-XXXXXX";
    assert(mkdtemp(dir));
    char path[256];
    snprintf(path,sizeof(path),"%s/Common",dir);
    assert(mkdir(path,0755)==0);
    snprintf(path,sizeof(path),"%s/Common/GI_Env_m10.tpfbdt",dir);
    FILE *file=fopen(path,"wb");
    assert(file && fputc('G',file)=='G' && fclose(file)==0);
    runtime_file_configure(dir,dir);

    const char *guest="/app0/common/gi_env_m10.tpfbdt";
    int fd=(int)runtime_file_open(guest,0,0);
    char value;
    assert(fd>=3 && runtime_file_read(fd,&value,1)==1 && value=='G');
    assert(runtime_file_close(fd)==0);
    uint64_t stat_record[15];
    assert(runtime_file_stat(guest,stat_record)==0);
    char translated[256];
    assert(runtime_file_translate(guest,translated,sizeof(translated))==0);
    assert(!strcmp(translated,path));
    assert(runtime_file_open("/hostapp/common/missing.tpfbdt",0,0)<0);
    assert(runtime_file_open("/app0/../Common/GI_Env_m10.tpfbdt",0,0)<0);
    assert(runtime_file_open(guest,2,0)<0);

    snprintf(path,sizeof(path),"%s/Common/gi_env_m10.tpfbdt",dir);
    file=fopen(path,"wb");
    assert(file && fputc('e',file)=='e' && fclose(file)==0);
    fd=(int)runtime_file_open("/app0/Common/gi_env_m10.tpfbdt",0,0);
    assert(fd>=3 && runtime_file_read(fd,&value,1)==1 && value=='e');
    assert(runtime_file_close(fd)==0);
    assert(runtime_file_open("/app0/Common/GI_ENV_M10.TPFBDT",0,0)<0);
    assert(nftw(dir,remove_fixture_entry,16,FTW_DEPTH|FTW_PHYS)==0);
    puts("PASS: PS4 package path casing, exact-name priority and readonly mounts");
}

static void savedata_lifecycle(void) {
    typedef int32_t (ABI *NoArgs)(void);
    typedef int32_t (ABI *Call)(const void *);
    typedef int32_t (ABI *CallResult)(const void *,void *);
    typedef int32_t (ABI *SetupV1)(int32_t,uint64_t,const void *);
    typedef int32_t (ABI *TransferV1)(int32_t,void *,uint64_t,int64_t);
    typedef int64_t (ABI *Dents)(int,char *,uint64_t);
    typedef int32_t (ABI *Chmod)(const char *,uint16_t);
    struct Setup {
        uint32_t option; int32_t user; uint64_t size, icon_size; const void *param, *icon;
        uint32_t slot; uint8_t reserved[20];
    };
    struct Result { uint64_t prior_size; uint8_t reserved[16]; };
    struct Data { void *buffer; uint64_t len; int64_t offset; uint8_t reserved[40]; };
    struct Get {
        int32_t user, pad; const struct Data *data; void *param, *icon;
        uint32_t slot; uint8_t reserved[28];
    };
    struct Set {
        int32_t user, pad; const struct Data *data; void *param, *icon;
        uint32_t count, slot; uint8_t reserved[32];
    };
    struct Sync { int32_t user; uint32_t slot, option; uint8_t reserved[28]; };
    struct Param { char title[128]; uint8_t extra[1200]; };
    struct Icon { void *buffer; uint64_t capacity,size; uint8_t reserved[32]; };
    struct Mount {
        int32_t user, pad; const char (*dir)[32]; uint64_t blocks;
        uint32_t mode; uint8_t reserved[36];
    };
    struct Mounted { char point[16]; uint64_t required; uint32_t unused,status; uint8_t reserved[32]; };
    struct Backup {
        int32_t user,pad; const char (*title)[16]; const char (*dir)[32]; const void *fingerprint;
        uint8_t reserved[32];
    };
    struct Check {
        int32_t user,pad; const char (*title)[16]; const char (*dir)[32]; struct Param *param;
        struct Icon *icon; uint8_t reserved[32];
    };
    struct Event { uint32_t type; int32_t error,user,pad; char title[16],dir[32]; uint8_t reserved[40]; };
    const int32_t not_found=(int32_t)0x809F0008, not_ready=(int32_t)0x809F0012;
    const int32_t busy=(int32_t)0x809F0003, bad_parameter=(int32_t)0x809F0000;

    char dir[]="/tmp/bb-save-test-XXXXXX";
    assert(mkdtemp(dir));
    runtime_file_configure(dir,dir);
    runtime_savedata_configure("CUSA18723");
    assert(GET(Call,"ZkZhskCPXFw#O#P")(NULL)==0);

    CallResult setup=GET(CallResult,"oQySEUfgXRA#O#P");
    Call get=GET(Call,"QwOO7vegnV8#O#P"), set=GET(Call,"cduy9v4YmT4#O#P");
    Call sync=GET(Call,"wiT9jeC7xPw#O#P");
    CallResult poll=GET(CallResult,"j8xKtiFj0SY#O#P");
    struct Event event;
    assert(poll(NULL,&event)==not_found);
    assert(get(&(struct Get){.user=1,.slot=2})==not_ready);
    /* This is the shape used by the 01.00 caller at guest offset 0xaf4bd0. */
    assert(setup(&(struct Setup){.option=1,.user=1,.size=64},NULL)==0);
    struct Param initial={.title="Elden Ring"}, read_param;
    char icon_data[]="icon", read_icon[5]={0};
    struct Icon icon={.buffer=icon_data,.capacity=sizeof(icon_data),.size=sizeof(icon_data)};
    struct Result result;
    struct Setup slot2={.user=1,.size=64,.slot=2,.param=&initial,.icon=&icon};
    assert(setup(&slot2,&result)==0 && result.prior_size==0);
    assert(setup(&slot2,&result)==0 && result.prior_size==64);
    char a[]="one",b[]="two",readback[4]={0};
    struct Data parts[]={{.buffer=a,.len=4,.offset=0},{.buffer=b,.len=4,.offset=60}};
    assert(set(&(struct Set){.user=1,.data=parts,.count=2,.slot=2})==0);
    struct Data part={.buffer=readback,.len=4,.offset=60};
    struct Icon icon_out={.buffer=read_icon,.capacity=sizeof(read_icon)};
    assert(get(&(struct Get){.user=1,.data=&part,.param=&read_param,.icon=&icon_out,.slot=2})==0);
    assert(!strcmp(readback,b) && !strcmp(read_param.title,initial.title));
    assert(icon_out.size==sizeof(icon_data) && !strcmp(read_icon,icon_data));

    parts[0].buffer=b; parts[1].offset=INT64_MAX; parts[1].len=UINT64_MAX;
    assert(set(&(struct Set){.user=1,.data=parts,.count=2,.slot=2})==bad_parameter);
    part.offset=0;
    assert(get(&(struct Get){.user=1,.data=&part,.slot=2})==0 && !strcmp(readback,a));
    assert(get(&(struct Get){.user=1,.data=&part})==0 && readback[0]==0);
    assert(sync(&(struct Sync){.user=1,.slot=2,.option=1})==0);
    assert(poll(NULL,&event)==0 && event.type==3 && event.error==0 && event.user==1);
    assert(!strcmp(event.title,"CUSA18723") && !strcmp(event.dir,"sce_sdmemory2"));
    assert(poll(NULL,&event)==not_found);

    assert(GET(SetupV1,"v7AAAMo0Lz4#O#P")(2,32,NULL)==0);
    assert(GET(TransferV1,"h3YURzXGSVQ#O#P")(2,b,4,7)==0);
    assert(GET(TransferV1,"7Bt5pBC-Aco#O#P")(2,readback,4,7)==0 && !strcmp(readback,b));
    assert(GET(TransferV1,"7Bt5pBC-Aco#O#P")(1,readback,4,7)==0 && readback[0]==0);

    const char slot[32]="ER0000",title[16]="CUSA18723";
    struct Mount request={.user=1,.dir=&slot,.blocks=96,.mode=2|32};
    struct Mounted mounted;
    struct Backup backup={.user=1,.title=&title,.dir=&slot};
    struct Check check={.user=1,.dir=&slot,.param=&read_param};
    CallResult mount=GET(CallResult,"0z45PIH+SNI#O#P");
    Call backup_save=GET(Call,"z1JA8-iJt3k#O#P"), check_backup=GET(Call,"RQOqDbk3bSU#O#P");
    Call restore=GET(Call,"lU9YRFsgwSU#O#P");
    Call umount=GET(Call,"BMR4F-Uek3E#O#P"), umount_backup=GET(Call,"VwadwBBBJ80#O#P");
    CallResult transfer_mount=GET(CallResult,"WAzWTZm1H+I#O#P");
    assert(check_backup(&check)==not_found);
    assert(mount(&request,&mounted)==0 && mounted.status==1);
    assert(backup_save(&backup)==busy && check_backup(&check)==busy && restore(&backup)==busy);
    char path[64];
    snprintf(path,sizeof(path),"%s/userdata",mounted.point);
    int fd=(int)runtime_file_open(path,2|0x200,0600);
    assert(fd>=3 && runtime_file_write(fd,a,4)==4 && runtime_file_close(fd)==0);
    assert(GET(Chmod,"fgIsQ10xYVA#p#J")(path,0640)==0);
    fd=(int)runtime_file_open(mounted.point,0,0);
    char dent[512];
    assert(fd>=3 && GET(Dents,"j2AIqSqJP0w#p#J")(fd,dent,sizeof(dent))>0 && runtime_file_close(fd)==0);
    assert(umount_backup(mounted.point)==0 && check_backup(&check)==0);
    assert(poll(NULL,&event)==0 && event.type==1 && event.error==0 && !strcmp(event.dir,slot));
    assert(backup_save(&backup)==0);
    assert(poll(NULL,&event)==0 && event.type==2 && event.error==0);
    assert(transfer_mount(&backup,&mounted)==0);
    assert(runtime_file_open(path,2,0)<0 && GET(Chmod,"fgIsQ10xYVA#p#J")(path,0644)==(int32_t)0x8002001E);
    fd=(int)runtime_file_open(path,0,0);
    assert(fd>=3 && runtime_file_read(fd,readback,4)==4 && !strcmp(readback,a) && runtime_file_close(fd)==0);
    assert(umount(mounted.point)==0);

    assert(mount(&request,&mounted)==0 && mounted.status==0);
    fd=(int)runtime_file_open(path,2|0x400,0600);
    assert(fd>=3 && runtime_file_write(fd,b,4)==4 && runtime_file_close(fd)==0);
    assert(umount(mounted.point)==0 && restore(&backup)==0);
    assert(mount(&request,&mounted)==0);
    fd=(int)runtime_file_open(path,0,0);
    assert(fd>=3 && runtime_file_read(fd,readback,4)==4 && !strcmp(readback,a) && runtime_file_close(fd)==0);
    assert(umount(mounted.point)==0);

    NoArgs terminate=GET(NoArgs,"yKDy8S5yLA0#O#P");
    assert(terminate()==0);
    assert(GET(Call,"ZkZhskCPXFw#O#P")(NULL)==0);
    assert(get(&(struct Get){.user=1,.slot=2})==not_ready);
    assert(setup(&slot2,&result)==0 && result.prior_size==64);
    assert(get(&(struct Get){.user=1,.data=&part,.slot=2})==0 && !strcmp(readback,a));
    assert(terminate()==0);
    assert(setenv("BB_ELDEN_SAVE_100","1",1)==0);
    assert(GET(Call,"ZkZhskCPXFw#O#P")(NULL)==0);
    assert(check_backup(&check)==not_found);
    assert(mount(&request,&mounted)==0 && mounted.status==1);
    assert(umount(mounted.point)==0);
    assert(setup(&slot2,&result)==0 && result.prior_size==0);
    assert(terminate()==0);
    assert(unsetenv("BB_ELDEN_SAVE_100")==0);
    assert(GET(Call,"ZkZhskCPXFw#O#P")(NULL)==0);
    assert(check_backup(&check)==0);
    assert(setup(&slot2,&result)==0 && result.prior_size==64);
    assert(get(&(struct Get){.user=1,.data=&part,.slot=2})==0 && !strcmp(readback,a));
    assert(terminate()==0);
    assert(nftw(dir,remove_fixture_entry,16,FTW_DEPTH|FTW_PHYS)==0);
}
#endif

static void test_profile_status(void) {
    typedef int32_t (ABI *Status)(void);
    typedef int32_t (ABI *Open)(const void *);
    Status status=(Status)runtime_services_resolve("3BqoiFOjSsk#h#i");
    Status update=(Status)runtime_services_resolve("haVZE9FgKqE#h#i");
    Status init=(Status)runtime_services_resolve("Lg+NCE6pTwQ#h#i");
    Open open_profile=(Open)runtime_services_resolve("uj9Cz7Tk0cc#h#i");
    Status term=(Status)runtime_services_resolve("0Sp9vJcB1-w#h#i");
    assert(status && update && init && open_profile && term);
    assert(status()==0 && init()==0 && status()==1 && status()==update());
    assert(open_profile(NULL)==0 && status()==3 && status()==update());
    assert(term()==0 && status()==0);
}

int main(int argc,char **argv) {
    runtime_start(0); assert(runtime_resolve("bzQExy189ZI#q#q",0)==0);
    runtime_start(1);
    test_profile_status();
    assert(runtime_resolve("bzQExy189ZI#wrong#module",0)==0);
    assert(runtime_resolve("unknown",0)==0);
    assert(runtime_resolve("8zTFvBIAIN8#q#q",1)==0);
    assert(runtime_resolve("f7uOxY9mM1U#p#J",0)==0);
    uint64_t *canary=(uint64_t *)runtime_resolve("f7uOxY9mM1U#p#J",1);
    assert(canary && *canary && !(*canary & 255));
    if (argc>1 && !strcmp(argv[1],"--guard-recursion")) {
        uint64_t guard=0; Acquire acquire=GET(Acquire,"3GPpjQdAMTw#q#q");
        acquire(&guard); acquire(&guard); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--bad-tls")) {
        static const char data[4]={0};
        runtime_set_libc_tls(data,4,8);
        const uint64_t index[]={2,8};
        GET(TlsAddress,"vNe1w4diLCs#p#J")(index); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--stack-failure")) {
        GET(GuestCallback,"Ou3iL1abvng#p#J")(); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--rwlock-lifecycle")) { rw_lifecycle(); return 0; }
    if (argc>1 && !strcmp(argv[1],"--rwlock-concurrency")) { rw_concurrency(); return 0; }
    if (argc>1 && !strcmp(argv[1],"--rwlock-timeouts")) { rw_timeouts(); return 0; }
#ifndef _WIN32
    if (argc>1 && !strcmp(argv[1],"--package-path-case")) { package_path_case(); return 0; }
    if (argc>1 && !strcmp(argv[1],"--savedata-flow")) { savedata_lifecycle(); return 0; }
#endif
    libc_support(); posix_mutexes(); posix_thread_inheritance(); thread_scheduling(); system_display_safe_area();
    published_guest_thread_identity();
    wall_time(); imported_clock_and_posix_scope(); offline_http2_contexts();
    exit_handlers(); guards(); mutexes(); direct_memory(); prt_aperture();
    direct_type_protection(); offline_title_storage(); memory_primitives();
#ifndef _WIN32
    flexible_memory_base();
#endif
    rw_lifecycle(); rw_concurrency(); rw_timeouts(); thread_cleanup_order();
    startup_contracts();
#ifndef _WIN32
    package_path_case();
    savedata_lifecycle();
#endif
    puts("PASS: callback lifecycle, guard ABI, mutex errors, shared direct memory, memory primitives, resolver scope");
    return 0;
}
