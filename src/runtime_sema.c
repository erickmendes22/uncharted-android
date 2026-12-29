/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
typedef struct Waiter {
    int32_t need, result;
    int done;
    pthread_cond_t event;
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    Waiter *first;
    struct Sema *next;
} Sema;
/* Only allocating IDs needs a global lock. Wait, cancellation and deletion
 * all use the same permanent mutex for a given ID, even after unlink. */
static pthread_mutex_t id_lock=PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    _Alignas(64) pthread_mutex_t mutex;
    size_t created, deleted, acquired, signaled, timed_out;
    size_t sem_blocks, flag_blocks, polls, grants, unrelated;
} WaitShard;
#define WAIT_SHARD { .mutex=PTHREAD_MUTEX_INITIALIZER }
#define WAIT_GROUP WAIT_SHARD,WAIT_SHARD,WAIT_SHARD,WAIT_SHARD
#define WAIT_ROW WAIT_GROUP,WAIT_GROUP,WAIT_GROUP,WAIT_GROUP
enum { WAIT_SHARDS = 64 };
static WaitShard shards[WAIT_SHARDS]={WAIT_ROW,WAIT_ROW,WAIT_ROW,WAIT_ROW};
#undef WAIT_ROW
#undef WAIT_GROUP
#undef WAIT_SHARD
/* Keep membership, waiter lifetime and unlinking under the same lock.
 * Distinct full IDs can share a bucket, including after a deletion. */
enum { ID_BUCKETS = 256 };
static Sema *registry[ID_BUCKETS];
static uint32_t next_id=1;

static Sema *find(uint32_t id) {
    for (Sema *s=registry[id % ID_BUCKETS];s;s=s->next) if (s->id==id) return s;
    return NULL;
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    pthread_mutex_lock(&id_lock);
    if (next_id==UINT32_MAX) { pthread_mutex_unlock(&id_lock); free(s); return ERR(28); }
    s->id=next_id++;
    pthread_mutex_unlock(&id_lock);
    uint32_t id=s->id;
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    s->next=registry[s->id % ID_BUCKETS];
    registry[s->id % ID_BUCKETS]=s; *out=s->id; ++shard->created;
    if (strcmp(name,"POSIX") || getenv("BB_TRACE_SEMA"))
        printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    pthread_mutex_unlock(&shard->mutex);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block,
                          const struct timespec *absolute) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; ++shard->acquired; }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); ++shard->timed_out; }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        if (getenv("BB_TRACE_SEMA")) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        ++shard->sem_blocks;
        Waiter w={.need=need};
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,absolute ? CLOCK_REALTIME : WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end=absolute ? *absolute
            : (struct timespec){.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        while (!w.done) {
            int e=(timeout || absolute) ? pthread_cond_timedwait(&w.event,&shard->mutex,&end)
                                       : pthread_cond_wait(&w.event,&shard->mutex);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; ++shard->timed_out;
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        result=w.result;
        if (!result) ++shard->acquired;
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        host_check(pthread_cond_destroy(&w.event));
        if (!--s->active && s->deleted) free(s);
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return wait_count(id,need,timeout,1,NULL); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0,NULL); }
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; ++shard->signaled;
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            host_check(pthread_cond_signal(&w->event));
        }
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; w->done=1; ++count;
        host_check(pthread_cond_signal(&w->event));
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    Sema **p=&registry[id % ID_BUCKETS];
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&shard->mutex); return ERR(3); }
    Sema *s=*p; *p=s->next; s->deleted=1; ++shard->deleted;
    wake_all(s,ERR(13));
    if (!s->active) free(s);
    pthread_mutex_unlock(&shard->mutex);
    return 0;
}
/* A PS4 POSIX sem_t is an opaque handle stored in an eight-byte guest slot.
 * POSIX operations share the kernel semaphore queue, returning -1 with guest errno. */
static int32_t sem_errno(int32_t error) {
    if (!error) return 0;
    error&=0xff;
    *runtime_errno()=error==3 ? 22 : error;
    return -1;
}
static uint32_t posix_sem_id(const uint64_t *slot) {
    return slot && *slot<=UINT32_MAX ? (uint32_t)*slot : 0;
}
static ABI int32_t posix_sem_init(uint64_t *slot,int32_t pshared,uint32_t value) {
    (void)pshared; /* The PS4 ABI accepts this argument for unnamed semaphores. */
    if (!slot || value>INT32_MAX) return sem_errno(ERR(22));
    uint32_t id;
    int32_t result=sem_create(&id,"POSIX",1,(int32_t)value,INT32_MAX,NULL);
    if (!result) *slot=id;
    return sem_errno(result);
}
static ABI int32_t posix_sem_destroy(uint64_t *slot) {
    int32_t result=sem_delete(posix_sem_id(slot));
    if (!result) *slot=0;
    return sem_errno(result);
}
static ABI int32_t posix_sem_wait(const uint64_t *slot) {
    return sem_errno(sem_wait(posix_sem_id(slot),1,NULL));
}
static ABI int32_t posix_sem_timedwait(const uint64_t *slot,const int64_t *deadline) {
    if (!deadline || deadline[1]<0 || deadline[1]>=1000000000) return sem_errno(ERR(22));
    if (deadline[0]<0) {
        int32_t result=sem_poll(posix_sem_id(slot),1);
        return sem_errno(result==ERR(16) ? ERR(60) : result);
    }
    struct timespec end={.tv_sec=(time_t)deadline[0],.tv_nsec=(long)deadline[1]};
    return sem_errno(wait_count(posix_sem_id(slot),1,NULL,1,&end));
}
static ABI int32_t posix_sem_post(const uint64_t *slot) {
    int32_t result=sem_signal(posix_sem_id(slot),1);
    return sem_errno(result==ERR(22) ? ERR(84) : result);
}

typedef struct FlagWaiter {
    uint64_t mask,result;
    uint32_t mode;
    int priority,done;
    pthread_cond_t changed;
    int32_t error;
    struct FlagWaiter *next;
} FlagWaiter;
typedef struct EventFlag {
    uint64_t id,bits;
    uint32_t attributes,active;
    int deleted;
    FlagWaiter *waiters;
    struct EventFlag *next;
} EventFlag;
static EventFlag *flags[ID_BUCKETS];
static uint64_t next_flag=1;

static EventFlag *find_flag(uint64_t id) {
    for (EventFlag *f=flags[id % ID_BUCKETS];f;f=f->next) if (f->id==id) return f;
    return NULL;
}
static ABI int32_t flag_create(uint64_t *out,const char *name,uint32_t attributes,
                               uint64_t bits,const void *options) {
    if (!out || !name || options || (attributes & ~0x33u) ||
        (attributes & 3)==3 || (attributes & 0x30)==0x30) return ERR(22);
    if (strlen(name)>=32) return ERR(63);
    EventFlag *f=calloc(1,sizeof(*f));
    if (!f) return ERR(12);
    f->bits=bits; f->attributes=attributes;
    pthread_mutex_lock(&id_lock);
    f->id=next_flag++;
    pthread_mutex_unlock(&id_lock);
    uint64_t id=f->id;
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    f->next=flags[f->id % ID_BUCKETS];
    flags[f->id % ID_BUCKETS]=f; *out=f->id;
    pthread_mutex_unlock(&shard->mutex);
    return 0;
}
static int flag_grant(EventFlag *f,FlagWaiter *w) {
    const uint64_t matching=f->bits & w->mask;
    const int ready=(w->mode & 3)==1 ? matching==w->mask : matching!=0;
    if (!ready) return 0;
    w->result=f->bits;
    if (w->mode & 0x10) f->bits=0;
    if (w->mode & 0x20) f->bits&=~w->mask;
    w->done=1;
    return 1;
}
static int32_t flag_wait_for(uint64_t id,uint64_t mask,uint32_t mode,uint64_t *result,
                             uint32_t *timeout,int poll) {
    if (!mask || (mode & ~0x33u) || !(mode & 3) ||
        (mode & 3)==3 || (mode & 0x30)==0x30) return ERR(22);
    FlagWaiter w={.mask=mask,.mode=mode,.priority=(poll || (timeout && !*timeout)) ? 0 : runtime_thread_priority()};
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    EventFlag *f=find_flag(id);
    if (!f) {
        pthread_mutex_unlock(&shard->mutex);
        return ERR(3);
    }
    if (!(f->attributes & 0x20) && f->waiters) {
        pthread_mutex_unlock(&shard->mutex);
        return ERR(1);
    }
    if (poll) ++shard->polls;
    if (!flag_grant(f,&w)) {
        if (poll || (timeout && !*timeout)) {
            w.result=f->bits;
            w.error=poll ? ERR(16) : ERR(60);
        } else {
            /* One condvar per blocked waiter. A set on an unrelated bit
             * must not wake every thread to contend for this mutex. */
            pthread_condattr_t attr;
            host_check(pthread_condattr_init(&attr));
            host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
            host_check(pthread_cond_init(&w.changed,&attr));
            host_check(pthread_condattr_destroy(&attr));
            ++shard->flag_blocks;
            FlagWaiter **position=&f->waiters;
            while (*position && (!(f->attributes & 2) || (*position)->priority<=w.priority))
                position=&(*position)->next;
            w.next=*position; *position=&w; ++f->active;
            const uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
            const struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
            while (!w.done && !f->deleted) {
                int status=timeout ? pthread_cond_timedwait(&w.changed,&shard->mutex,&end)
                                   : pthread_cond_wait(&w.changed,&shard->mutex);
                if (status==ETIMEDOUT && !w.done && !f->deleted) {
                    w.error=ERR(60); w.result=f->bits; *timeout=0;
                    break;
                }
                if (status!=ETIMEDOUT) host_check(status);
            }
            if (!w.done) {
                position=&f->waiters;
                while (*position!=&w) position=&(*position)->next;
                *position=w.next;
                if (f->deleted) w.error=ERR(13);
            }
            host_check(pthread_cond_destroy(&w.changed));
            if (!--f->active && f->deleted) free(f);
        }
    }
    if (result) *result=w.result;
    pthread_mutex_unlock(&shard->mutex);
    return w.error;
}
static ABI int32_t flag_wait(uint64_t id,uint64_t mask,uint32_t mode,uint64_t *result,uint32_t *timeout) {
    return flag_wait_for(id,mask,mode,result,timeout,0);
}
static ABI int32_t flag_poll(uint64_t id,uint64_t mask,uint32_t mode,uint64_t *result) {
    return flag_wait_for(id,mask,mode,result,NULL,1);
}
static ABI int32_t flag_set(uint64_t id,uint64_t bits) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    EventFlag *f=find_flag(id);
    const int32_t result=f ? 0 : ERR(3);
    if (f) {
        f->bits|=bits;
        FlagWaiter **next=&f->waiters;
        size_t matched=0, pending=0;
        while (*next) {
            FlagWaiter *w=*next;
            if (flag_grant(f,w)) {
                ++matched;
                *next=w->next;
                host_check(pthread_cond_signal(&w->changed));
            }
            else { ++pending; next=&w->next; }
        }
        if (matched) {
            shard->grants+=matched;
            shard->unrelated+=pending;
        }
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static ABI int32_t flag_clear(uint64_t id,uint64_t mask) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    EventFlag *f=find_flag(id);
    const int32_t result=f ? 0 : ERR(3);
    if (f) f->bits&=mask;
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static ABI int32_t flag_cancel(uint64_t id,uint64_t bits,int32_t *waiters) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    EventFlag *f=find_flag(id);
    const int32_t result=f ? 0 : ERR(3);
    if (f) {
        f->bits=bits;
        int32_t count=0;
        while (f->waiters) {
            FlagWaiter *w=f->waiters;
            f->waiters=w->next;
            w->error=ERR(85); w->result=bits; w->done=1;
            host_check(pthread_cond_signal(&w->changed));
            ++count;
        }
        if (waiters) *waiters=count;
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
static ABI int32_t flag_delete(uint64_t id) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    EventFlag **item=&flags[id % ID_BUCKETS];
    while (*item && (*item)->id!=id) item=&(*item)->next;
    EventFlag *f=*item;
    const int32_t result=f ? 0 : ERR(3);
    if (f) {
        *item=f->next;
        f->deleted=1;
        for (FlagWaiter *w=f->waiters;w;w=w->next)
            host_check(pthread_cond_signal(&w->changed));
        if (!f->active) free(f);
    }
    pthread_mutex_unlock(&shard->mutex);
    return result;
}
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    WaitShard *shard=&shards[id % WAIT_SHARDS];
    pthread_mutex_lock(&shard->mutex);
    Sema *s=find(id); unsigned n=0;
    if (s) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&shard->mutex);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#p#J")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#p#J")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#p#J")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#p#J")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#p#J")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#p#J")) return (uintptr_t)sem_delete;
    if (!strcmp(name,"pDuPEf3m4fI#I#J")) return (uintptr_t)posix_sem_init;
    if (!strcmp(name,"cDW233RAwWo#I#J")) return (uintptr_t)posix_sem_destroy;
    if (!strcmp(name,"YCV5dGGBcCo#I#J")) return (uintptr_t)posix_sem_wait;
    if (!strcmp(name,"w5IHyvahg-o#I#J")) return (uintptr_t)posix_sem_timedwait;
    if (!strcmp(name,"IKP8typ0QUk#I#J")) return (uintptr_t)posix_sem_post;
    if (!strcmp(name,"BpFoboUJoZU#p#J")) return (uintptr_t)flag_create;
    if (!strcmp(name,"8mql9OcQnd4#p#J")) return (uintptr_t)flag_delete;
    if (!strcmp(name,"IOnSvHzqu6A#p#J")) return (uintptr_t)flag_set;
    if (!strcmp(name,"JTvBflhYazQ#p#J")) return (uintptr_t)flag_wait;
    if (!strcmp(name,"9lvj5DjHZiA#p#J")) return (uintptr_t)flag_poll;
    if (!strcmp(name,"7uhBFWRAS60#p#J")) return (uintptr_t)flag_clear;
    if (!strcmp(name,"PZku4ZrXJqg#p#J")) return (uintptr_t)flag_cancel;
    return 0;
}
void runtime_sema_report(void) {
    size_t created=0, deleted=0, acquired=0, signaled=0, timed_out=0;
    for (unsigned i=0;i<WAIT_SHARDS;++i) {
        WaitShard *shard=&shards[i];
        pthread_mutex_lock(&shard->mutex);
        created+=shard->created;
        deleted+=shard->deleted;
        acquired+=shard->acquired;
        signaled+=shard->signaled;
        timed_out+=shard->timed_out;
        pthread_mutex_unlock(&shard->mutex);
    }
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created,deleted,acquired,signaled,timed_out);
}

int runtime_sema_register_args(const void *fn) {
    return fn == (const void *)sem_wait ||
           fn == (const void *)sem_poll ||
           fn == (const void *)sem_signal ||
           fn == (const void *)sem_cancel ||
           fn == (const void *)posix_sem_wait ||
           fn == (const void *)posix_sem_timedwait ||
           fn == (const void *)posix_sem_post ||
           fn == (const void *)flag_wait ||
           fn == (const void *)flag_poll ||
           fn == (const void *)flag_set ||
           fn == (const void *)flag_clear ||
           fn == (const void *)flag_cancel;
}

/* Called once per reporting window. Busy shards carry over to the next
 * sample. Pending is a count of nonmatching waiters, not measured wakeups. */
void runtime_spider_sync_window(void) {
    size_t sem=0, flags_blocked=0, polls=0, grants=0, pending=0, busy=0;
    for (unsigned i=0;i<WAIT_SHARDS;i++) {
        WaitShard *s=&shards[i];
        if (pthread_mutex_trylock(&s->mutex)) { ++busy; continue; }
        sem+=s->sem_blocks; flags_blocked+=s->flag_blocks; polls+=s->polls;
        grants+=s->grants; pending+=s->unrelated;
        s->sem_blocks=s->flag_blocks=s->polls=s->grants=s->unrelated=0;
        pthread_mutex_unlock(&s->mutex);
    }
    printf("Spider-Man sync window: semaphore blocks=%zu flag blocks=%zu polls=%zu "
           "targeted grants=%zu nonmatching waiters=%zu busy shards=%zu\n",
           sem,flags_blocked,polls,grants,pending,busy);
}
