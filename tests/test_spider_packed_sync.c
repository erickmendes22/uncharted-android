// Exercise opaque guest slots straddling 16-byte and cache line boundaries.
#include <runtime_mutex.c>
#include <assert.h>
#include <stdint.h>

enum { THREADS=4, ITERATIONS=8000 };
static _Alignas(64) unsigned char storage[256];
static void *m, *c;
static int total, entered, resume;
static pthread_barrier_t start;

static void *worker(void *unused) {
    (void)unused;
    pthread_barrier_wait(&start);
    for (int i=0;i<ITERATIONS;i++) {
        assert(!mutex_lock(m));
        ++total;
        assert(!mutex_unlock(m));
    }
    return NULL;
}

static void *waiter(void *unused) {
    (void)unused;
    assert(!posix_mutex_lock(m));
    entered=1;
    assert(!posix_cond_signal(c));
    while (!resume) assert(!posix_cond_wait(c,m));
    assert(!posix_mutex_unlock(m));
    return NULL;
}

static void check(unsigned offset, uintptr_t initial) {
    memset(storage,0xad,sizeof(storage));
    m=storage+offset;
    c=storage+offset+64;
    memcpy(m,&initial,sizeof(initial));
    memcpy(c,&initial,sizeof(initial));
    total=entered=resume=0;
    size_t before=atomic_load(&created);
    pthread_t threads[THREADS];
    assert(!pthread_barrier_init(&start,NULL,THREADS));
    for (int i=0;i<THREADS;i++) assert(!pthread_create(&threads[i],NULL,worker,NULL));
    for (int i=0;i<THREADS;i++) assert(!pthread_join(threads[i],NULL));
    assert(!pthread_barrier_destroy(&start));
    assert(total==THREADS*ITERATIONS && atomic_load(&created)==before+1);
    assert(!mutex_trylock(m));
    assert(posix_mutex_trylock(m)==16);
    assert(!pthread_create(threads,NULL,waiter,NULL));
    while (!entered) assert(!cond_timedwait(c,m,2000000));
    resume=1;
    assert(!cond_broadcast(c));
    assert(!mutex_unlock(m));
    assert(!pthread_join(threads[0],NULL));
    assert(!mutex_timedlock(m,100000));
    assert(cond_timedwait(c,m,100)==timed_error(ETIMEDOUT));
    assert(!mutex_unlock(m));
    assert(!cond_destroy(c) && !mutex_destroy(m));
    assert(posix_mutex_lock(m)==22 && posix_mutex_unlock(m)==22);
    assert(!mutex_init(m,NULL,NULL) && !cond_init(c,NULL,NULL));
    assert(!mutex_lock(m) && !mutex_unlock(m));
    assert(!cond_signal(c) && !cond_destroy(c) && !mutex_destroy(m));
    for (size_t i=0;i<sizeof(storage);i++)
        if (i-offset>=sizeof(void *) && i-offset-64>=sizeof(void *)) assert(storage[i]==0xad);
}

int main(void) {
    check(60,0);
    for (int i=0;i<8;i++) check(56+i,1);
    puts("PASS: packed and aligned slots, 288000 contended sections, lazy init, wake, timeout, destroy, canaries");
}
