/* Linux pthread-backed opaque PS4 mutex handles. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <stdatomic.h>
#include <time.h>
typedef struct { int type; } GuestAttr;
typedef struct { pthread_mutex_t native; } GuestMutex;
static _Atomic size_t created, locks, unlocks;
#if defined(BB_SPIDER_AOT) || defined(BB_SPIDER_FEX)
static int track_mutex_ops;
void runtime_mutex_init_stats(void) {
    const char *value=getenv("BB_MUTEX_STATS");
    track_mutex_ops=value && !strcmp(value,"1");
}
#else
static const int track_mutex_ops=1;
#endif

static void count_mutex_op(_Atomic size_t *count) {
    // Locking distinct guest mutexes should not require cores to hand over
    // ownership of the same diagnostic counter.
    if (track_mutex_ops) atomic_fetch_add_explicit(count,1,memory_order_relaxed);
}
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
/* Guest code may pack a pointer into a 4-byte aligned field crossing a
 * cache line. ARM64 LDAR/STLR cannot safely access such a slot. Serialize
 * the byte copies, not the guest mutex or the wait. Only static_init can
 * nest this lock, never the other way around. */
static pthread_mutex_t packed_slots = PTHREAD_MUTEX_INITIALIZER;
typedef uintptr_t SlotWord __attribute__((may_alias));
static __attribute__((noinline)) uintptr_t packed_load(const void *slot) {
    uintptr_t value;
    pthread_mutex_lock(&packed_slots);
    memcpy(&value,slot,sizeof(value));
    pthread_mutex_unlock(&packed_slots);
    return value;
}
static inline uintptr_t slot_load(const void *slot) {
    if (__builtin_expect(((uintptr_t)slot % sizeof(uintptr_t)) != 0, 0))
        return packed_load(slot);
    return __atomic_load_n((const SlotWord *)slot, __ATOMIC_ACQUIRE);
}
static void slot_store(void *slot, uintptr_t value) {
    if ((uintptr_t)slot % sizeof(value) == 0) {
        __atomic_store_n((SlotWord *)slot,value,__ATOMIC_RELEASE);
        return;
    }
    pthread_mutex_lock(&packed_slots);
    memcpy(slot,&value,sizeof(value));
    pthread_mutex_unlock(&packed_slots);
}

static ABI int32_t mutex_init(void *out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = malloc(sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    slot_store(out,(uintptr_t)mutex);
    atomic_fetch_add_explicit(&created,1,memory_order_relaxed);
    return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static __attribute__((cold,noinline)) int32_t create_static_mutex(void *mutex, GuestMutex **ready) {
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    uintptr_t value=slot_load(mutex);
    if (value < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) {
            value=(uintptr_t)created_mutex;
            slot_store(mutex,value);
        }
    }
    if (!e && value == 2) e=orbis_error(EINVAL);
    if (!e) *ready=(GuestMutex *)value;
    pthread_mutex_unlock(&static_init);
    return e;
}
static inline int32_t ensure_mutex(void *mutex, GuestMutex **ready) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = slot_load(mutex);
    if (__builtin_expect(value > 2, 1)) { *ready=(GuestMutex *)value; return 0; }
    if (value == 2) return orbis_error(EINVAL);
    return create_static_mutex(mutex,ready);
}
static ABI int32_t mutex_lock(void *mutex) {
    GuestMutex *ready;
    int32_t e = ensure_mutex(mutex,&ready);
    if (e) return e;
    e = orbis_error(pthread_mutex_lock(&ready->native));
    if (!e) count_mutex_op(&locks);
    return e;
}
static ABI int32_t mutex_trylock(void *mutex) {
    GuestMutex *ready;
    int32_t e = ensure_mutex(mutex,&ready);
    if (e) return e;
    e = orbis_error(pthread_mutex_trylock(&ready->native));
    if (!e) count_mutex_op(&locks);
    return e;
}
static ABI int32_t mutex_unlock(void *mutex) {
    if (!mutex) return orbis_error(EINVAL);
    GuestMutex *ready = (GuestMutex *)slot_load(mutex);
    if (__builtin_expect((uintptr_t)ready > 2, 1)) {
        int32_t e = orbis_error(pthread_mutex_unlock(&ready->native));
        if (!e) count_mutex_op(&unlocks);
        return e;
    }
    return orbis_error((uintptr_t)ready == 2 ? EINVAL : EPERM);
}
static ABI int32_t mutex_destroy(void *mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value=slot_load(mutex);
    if (value == 2) return orbis_error(EINVAL);
    if (value < 2) return 0;
    GuestMutex *ready=(GuestMutex *)value;
    int e = pthread_mutex_destroy(&ready->native);
    if (!e) { free(ready); slot_store(mutex,2); }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(void *mutex, uint32_t usec) {
    GuestMutex *ready;
    int32_t e = ensure_mutex(mutex,&ready);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(pthread_mutex_timedlock(&ready->native, &end));
    if (!e) count_mutex_op(&locks);
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
typedef struct { pthread_cond_t native; } GuestCond;
static _Atomic size_t conds, waits, wakeups;
static ABI int32_t cond_init(void *out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = malloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
    slot_store(out,(uintptr_t)c);
    atomic_fetch_add_explicit(&conds,1,memory_order_relaxed);
    return 0;
}
static int32_t ensure_cond(void *cond, GuestCond **ready) {
    if (!cond) return orbis_error(EINVAL);
    uintptr_t value=slot_load(cond);
    if (value >= 2) { *ready=(GuestCond *)value; return 0; }
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    value=slot_load(cond);
    if (value < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) {
            value=(uintptr_t)c;
            slot_store(cond,value);
        }
    }
    if (!e) *ready=(GuestCond *)value;
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(void *cond) {
    if (!cond) return orbis_error(EINVAL);
    uintptr_t value=slot_load(cond);
    if (value < 2) return 0;
    GuestCond *ready=(GuestCond *)value;
    int e = pthread_cond_destroy(&ready->native);
    if (!e) { free(ready); slot_store(cond,0); }
    return orbis_error(e);
}
static int32_t cond_wait_until(void *cond, void *mutex, const struct timespec *end) {
    GuestCond *c;
    int32_t e = ensure_cond(cond,&c);
    if (e) return e;
    if (!mutex) return orbis_error(EINVAL);
    GuestMutex *m=(GuestMutex *)slot_load(mutex);
    if ((uintptr_t)m < 3) return orbis_error(EINVAL);
    count_mutex_op(&waits);
    if (!end) return orbis_error(pthread_cond_wait(&c->native,&m->native));
    return timed_error(pthread_cond_timedwait(&c->native,&m->native,end));
}
static ABI int32_t cond_wait(void *cond, void *mutex) {
    return cond_wait_until(cond,mutex,NULL);
}
static ABI int32_t cond_timedwait(void *cond, void *mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(void *cond) {
    GuestCond *ready;
    int32_t e = ensure_cond(cond,&ready);
    if (e) return e;
    count_mutex_op(&wakeups);
    return orbis_error(pthread_cond_signal(&ready->native));
}
static ABI int32_t cond_broadcast(void *cond) {
    GuestCond *ready;
    int32_t e = ensure_cond(cond,&ready);
    if (e) return e;
    count_mutex_op(&wakeups);
    return orbis_error(pthread_cond_broadcast(&ready->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(void *cond, void *mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
/* Condition attributes carry nothing the host condvar uses (clock and pshared are fixed). */
static char condattr_handle;
static ABI int32_t condattr_init(void **out) {
    if (!out) return orbis_error(EINVAL);
    *out = &condattr_handle; return 0;
}
static ABI int32_t condattr_destroy(void **attr) {
    if (!attr || *attr != &condattr_handle) return orbis_error(EINVAL);
    *attr = NULL; return 0;
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(void *out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(void *m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(void *m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(void *m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(void *m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_condattr_init(void **a) { return posix_result(condattr_init(a)); }
static ABI int32_t posix_condattr_destroy(void **a) { return posix_result(condattr_destroy(a)); }
static ABI int32_t posix_cond_init(void *c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(void *c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(void *c, void *m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(void *c, void *m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
#if defined(BB_SPIDER_AOT) && defined(__ANDROID__) && defined(__aarch64__)
void spider_aot_cond_signaled(const void *cond);
#endif
static ABI int32_t posix_cond_signal(void *c) {
    int32_t result = posix_result(cond_signal(c));
#if defined(BB_SPIDER_AOT) && defined(__ANDROID__) && defined(__aarch64__)
    if (!result) spider_aot_cond_signaled(c);
#endif
    return result;
}
static ABI int32_t posix_cond_broadcast(void *c) { return posix_result(cond_broadcast(c)); }
#if defined(BB_SPIDER_AOT) && defined(__ANDROID__) && defined(__aarch64__)
extern void spider_aot_mutex_target(unsigned slot, int32_t (*target)(void *));
static uintptr_t render_mutex_target(unsigned slot, int32_t (*target)(void *)) {
    spider_aot_mutex_target(slot,target);
    return (uintptr_t)target;
}
#else
#define render_mutex_target(slot,target) ((uintptr_t)(target))
#endif
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"m5-2bsNfv7s#p#J")) return (uintptr_t)condattr_init;
    if (!strcmp(name,"waPcxYiR3WA#p#J")) return (uintptr_t)condattr_destroy;
    if (!strcmp(name,"mKoTx03HRWA#I#J")) return (uintptr_t)posix_condattr_init;
    if (!strcmp(name,"dJcuQVn6-Iw#I#J")) return (uintptr_t)posix_condattr_destroy;
    if (!strcmp(name,"0TyVk4MSLt0#I#J")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#I#J")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#I#J")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#I#J")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#I#J")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#I#J")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#p#J")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#p#J")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#p#J")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#p#J")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#p#J")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#p#J")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#p#J")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#I#J")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#I#J")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#I#J")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#I#J")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#I#J")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#I#J")) return render_mutex_target(4,posix_mutex_lock);
    if (!strcmp(name,"K-jXhbt2gn4#I#J")) return render_mutex_target(0,posix_mutex_trylock);
    if (!strcmp(name,"2Z+PpY6CaJg#I#J")) return render_mutex_target(1,posix_mutex_unlock);
    if (!strcmp(name, "F8bUHwAG284#p#J")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#p#J")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#p#J")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#p#J")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#p#J")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#p#J")) return render_mutex_target(5,mutex_lock);
    if (!strcmp(name, "upoVrzMHFeE#p#J")) return render_mutex_target(2,mutex_trylock);
    if (!strcmp(name, "tn3VlD0hG60#p#J")) return render_mutex_target(3,mutex_unlock);
    if (!strcmp(name, "2Of0f+3mhhE#p#J")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    if (track_mutex_ops) {
        printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n",
               atomic_load_explicit(&created,memory_order_relaxed),
               atomic_load_explicit(&locks,memory_order_relaxed),
               atomic_load_explicit(&unlocks,memory_order_relaxed));
        printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n",
               atomic_load_explicit(&conds,memory_order_relaxed),
               atomic_load_explicit(&waits,memory_order_relaxed),
               atomic_load_explicit(&wakeups,memory_order_relaxed));
    } else {
        printf("Runtime: mutexes created=%zu, condition variables created=%zu\n",
               atomic_load_explicit(&created,memory_order_relaxed),
               atomic_load_explicit(&conds,memory_order_relaxed));
    }
}


int runtime_mutex_register_args(const void *fn) {
    return fn == (const void *)mutex_lock ||
           fn == (const void *)mutex_unlock ||
           fn == (const void *)mutex_trylock ||
           fn == (const void *)mutex_timedlock ||
           fn == (const void *)cond_wait ||
           fn == (const void *)cond_timedwait ||
           fn == (const void *)cond_signal ||
           fn == (const void *)cond_broadcast ||
           fn == (const void *)posix_mutex_lock ||
           fn == (const void *)posix_mutex_trylock ||
           fn == (const void *)posix_mutex_unlock ||
           fn == (const void *)posix_cond_wait ||
           fn == (const void *)posix_cond_timedwait ||
           fn == (const void *)posix_cond_signal ||
           fn == (const void *)posix_cond_broadcast;
}
