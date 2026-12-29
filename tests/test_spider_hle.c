// Host-only paired workload. Build with -I<revision>/src -I. -O3 -pthread
// -ffunction-sections -fdata-sections -Wl,--gc-sections -DBB_SPIDER_FEX
// Direct runtime calls on Linux, no assumed FEX transition or GPU wait cost.
#include <runtime_mutex.c>
#define created sem_created
#include <runtime_sema.c>
#undef created
#include <runtime.c>
#include <assert.h>
#include <inttypes.h>
int runtime_thread_priority(void) { return 700; }
int32_t *runtime_errno(void) { static _Thread_local int32_t e; return &e; }

enum { OBJECTS=72, WORKERS=4, WARMUP=32, SAMPLES=256 };
static int draws, workers, stride;
static pthread_barrier_t start;
static uint32_t ids[OBJECTS];
static uint64_t events[OBJECTS];
static uint64_t times[WORKERS][SAMPLES], sums[WORKERS];
static GuestMutex *shared;
static int total;
static uint64_t ns(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC,&t));
    return t.tv_sec*UINT64_C(1000000000)+t.tv_nsec;
}
static void *exercise(void *arg) {
    for (int n=0;n<5000;n++) {
        assert(!mutex_lock(&shared));
        total++;
        assert(!mutex_unlock(&shared));
    }
    return arg;
}
static void *blocked(void *arg) {
    return (void *)(uintptr_t)(uint32_t)sem_wait(*(uint32_t*)arg,1,NULL);
}
static void check(void) {
    pthread_t t[WORKERS];
    for (int i=0;i<WORKERS;i++) assert(!pthread_create(t+i,NULL,exercise,NULL));
    for (int i=0;i<WORKERS;i++) assert(!pthread_join(t[i],NULL));
    assert(total==WORKERS*5000);
    assert(!mutex_trylock(&shared) && mutex_trylock(&shared)==ERR(16));
    assert(!mutex_unlock(&shared) && !mutex_timedlock(&shared,1000));
    assert(!mutex_unlock(&shared) && !mutex_destroy(&shared));
    assert(mutex_lock(&shared)==ERR(22));
    uint32_t sem[513];
    uint64_t flag[513];
    for(int n=0;n<513;n++) {
        assert(!sem_create(&sem[n],"POSIX",1,0,1,NULL));
        assert(!flag_create(&flag[n],"test",0,1,NULL));
    }
    for(int n=0;n<513;n+=256) {
        void *status;
        assert(!pthread_create(t,NULL,blocked,&sem[n]));
        while(!runtime_sema_waiters(sem[n])) sched_yield();
        if(!n) assert(!sem_delete(sem[n]));
        else if(n==256) assert(!sem_cancel(sem[n],0,NULL));
        else assert(!sem_signal(sem[n],1));
        assert(!pthread_join(t[0],&status));
        assert((int32_t)(uintptr_t)status==(n==0?ERR(13):n==256?ERR(85):0));
    }
    for(int n=512;n>=0;n--) {
        assert(!flag_poll(flag[n],1,1,NULL));
        assert(!flag_delete(flag[n]) && flag_poll(flag[n],1,1,NULL)==ERR(3));
        if(n) {
            uint32_t us=0;
            assert(sem_wait(sem[n],1,&us)==ERR(60));
            assert(!sem_delete(sem[n]));
        }
        assert(sem_poll(sem[n],1)==ERR(3));
    }
    puts("mutex contention, semaphore wake/cancel/delete, ID collisions OK");
}
enum { LISTENERS=8 };
static uint64_t channel;
static uint32_t ack;
static int rounds, handoffs, interval;
static void *listener(void *arg) {
    unsigned tid=(uintptr_t)arg;
    for(int j=0;j<rounds;j++) {
        uint64_t result=0;
        assert(!flag_wait(channel,1ull<<tid,0x21,&result,NULL));
        assert(result==(1ull<<tid));
        assert(!sem_signal(ack,1));
    }
    return NULL;
}
static void *pending(void *arg) {
    uint32_t us=2000000;
    return (void *)(uintptr_t)(uint32_t)flag_wait(channel,(uintptr_t)arg,0x21,NULL,&us);
}
static void flag_checks(void) {
    pthread_t threads[LISTENERS];
    for(int n=0;n<2;n++) {
        assert(!flag_create(&channel,"test",0x22,0,NULL));
        uint32_t us=100;
        assert(flag_wait(channel,1,1,NULL,&us)==ERR(60) && !us);
        for(unsigned i=0;i<LISTENERS;i++)
            assert(!pthread_create(threads+i,NULL,pending,(void *)(uintptr_t)(1u<<i)));
        for(;;) {
#ifdef CANDIDATE
            pthread_mutex_t *mu=&shards[channel % WAIT_SHARDS].mutex;
#else
            pthread_mutex_t *mu=&lock;
#endif
            pthread_mutex_lock(mu);
            int ready=find_flag(channel)->active==LISTENERS;
            pthread_mutex_unlock(mu);
            if(ready) break;
            sched_yield();
        }
        assert(!flag_set(channel,5));
        if(n) assert(!flag_delete(channel));
        else {
            int32_t count;
            assert(!flag_cancel(channel,0,&count) && count==LISTENERS-2);
            assert(!flag_delete(channel));
        }
        for(unsigned i=0;i<LISTENERS;i++) {
            void *result;
            assert(!pthread_join(threads[i],&result));
            assert((int32_t)(uintptr_t)result==((i==0 || i==2)?0:n?ERR(13):ERR(85)));
        }
    }
    puts("selective multi-wake, timeout, cancel and delete OK");
}
#ifdef __aarch64__
// Exercise the actual adapters extracted from the two revisions. Set up a
// guest register image, not a translated program. No JIT or GPU time here.
extern void bb_call_host(const void *,const void *,const void *,uint64_t *,const void *);
extern void bb_call_sysv_regs(const void *,const void *,const void *,uint64_t *);
static _Thread_local uint64_t gpr[16], xmm[16], stack_args[11];
static __attribute__((noinline,noclone)) uintptr_t bridge(const void *fn,uint64_t a,
                                                           uint64_t b,uint64_t c,uint64_t d) {
    uint64_t out[4];
    gpr[7]=a; gpr[6]=b; gpr[2]=c; gpr[10]=d;
    gpr[4]=(uintptr_t)stack_args;
    __asm__ volatile("" ::: "memory");
#ifdef CANDIDATE
    bb_call_sysv_regs(fn,gpr,xmm,out);
#else
    uint64_t x[8]={gpr[7],gpr[6],gpr[2],gpr[10],gpr[8],gpr[9]},vec[8],stack[8];
    memcpy(x+6,(void *)(gpr[4]+8),16);
    memcpy(stack,(void *)(gpr[4]+24),64);
    for(int n=0;n<8;n++) vec[n]=xmm[n*2];
    bb_call_host(fn,x,vec,out,stack);
#endif
    return out[0];
}
#define OP(fn,a,b,c,d) bridge((const void *)fn,(uintptr_t)(a),(uintptr_t)(b),(uintptr_t)(c),(uintptr_t)(d))
#define mutex_lock(a) ((int32_t)OP(mutex_lock,a,0,0,0))
#define mutex_unlock(a) ((int32_t)OP(mutex_unlock,a,0,0,0))
#define guest_memcpy(a,b,c) ((void *)OP(guest_memcpy,a,b,c,0))
#define sem_poll(a,b) ((int32_t)OP(sem_poll,a,b,0,0))
#define sem_signal(a,b) ((int32_t)OP(sem_signal,a,b,0,0))
#define sem_wait(a,b,c) ((int32_t)OP(sem_wait,a,b,c,0))
#define flag_poll(a,b,c,d) ((int32_t)OP(flag_poll,a,b,c,d))
#define flag_set(a,b) ((int32_t)OP(flag_set,a,b,0,0))
#endif
static void *work(void *arg) {
    int tid=(int)(uintptr_t)arg;
    GuestMutex *m=NULL;
    unsigned char a[512],b[512];
    memset(a,tid,sizeof(a));
    uint64_t sum=0;
    for(int frame=-WARMUP;frame<SAMPLES;frame++) {
        pthread_barrier_wait(&start);
        uint64_t begin=ns();
        for(int i=0;i<draws;i++) {
            if(!tid && handoffs && i%interval==0 && i/interval<handoffs) {
                int seq=i/interval;
                assert(!flag_set(channel,1ull<<(seq%LISTENERS)));
                assert(!sem_wait(ack,1,NULL));
            }
            unsigned len=64u<<((i+tid)&3);
            int at=(i+tid)%len;
            a[at]=(unsigned char)(i+frame);
            assert(!mutex_lock(&m));
            assert(guest_memcpy(b,a,len)==b);
            sum+=b[at]+b[len-1];
            assert(!mutex_unlock(&m));
            if(i%stride==0) {
                unsigned pos=((i/stride*7)%18)*4+tid;
                assert(!sem_poll(ids[pos],1));
                assert(!sem_signal(ids[pos],1));
                assert(!flag_poll(events[pos],1,1,NULL));
            }
        }
        uint64_t elapsed=ns()-begin;
        if(frame>=0) times[tid][frame]=elapsed;
    }
    sums[tid]=sum;
    assert(!mutex_destroy(&m));
    return NULL;
}
int main(int argc,char **argv) {
#ifdef CANDIDATE
    runtime_mutex_init_stats();
    assert(runtime_mutex_register_args(mutex_trylock));
    assert(runtime_libc_register_args(guest_memcpy));
    assert(runtime_sema_register_args(flag_wait));
    assert(!runtime_sema_register_args(sem_create));
#endif
    runtime_start(0);
    if(argc==1) { check(); flag_checks(); return 0; }
    assert(argc==5);
    workers=atoi(argv[1]); draws=atoi(argv[2]); stride=atoi(argv[3]);
    assert(workers>=1 && workers<=WORKERS && stride>0 && draws>0);
    pthread_t t[WORKERS];
    for(int n=0;n<OBJECTS;n++) {
        assert(!sem_create(ids+n,"POSIX",1,1,1,NULL));
        assert(!flag_create(events+n,"test",0,1,NULL));
    }
    handoffs=atoi(argv[4]);
    assert(handoffs>=0 && handoffs<=draws && handoffs%LISTENERS==0);
    pthread_t listeners[LISTENERS];
    if(handoffs) {
        interval=draws/handoffs;
        rounds=(WARMUP+SAMPLES)*(handoffs/LISTENERS);
        assert(!flag_create(&channel,"handoff",0x20,0,NULL));
        assert(!sem_create(&ack,"POSIX",1,0,1,NULL));
        for(int i=0;i<LISTENERS;i++) assert(!pthread_create(listeners+i,NULL,listener,(void *)(uintptr_t)i));
    }
    assert(!pthread_barrier_init(&start,NULL,workers));
    for(int i=0;i<workers;i++) assert(!pthread_create(t+i,NULL,work,(void *)(uintptr_t)i));
    for(int i=0;i<workers;i++) assert(!pthread_join(t[i],NULL));
    if(handoffs) {
        for(int i=0;i<LISTENERS;i++) assert(!pthread_join(listeners[i],NULL));
        assert(!flag_delete(channel) && !sem_delete(ack));
    }
    for(int n=0;n<OBJECTS;n++) {
        assert(!flag_delete(events[n]) && !sem_delete(ids[n]));
    }
    for(int n=0;n<SAMPLES;n++) {
        uint64_t max=0;
        for(int i=0;i<workers;i++) if(times[i][n]>max) max=times[i][n];
        printf("%"PRIu64"\n",max);
    }
    for(int i=0;i<workers;i++) printf("%"PRIu64" ",sums[i]);
    puts("");
}
