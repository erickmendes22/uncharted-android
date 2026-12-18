/* Optional G8 policy. Included by runtime_thread.c on Linux. All worker
 * lifetime transitions and mask operations share a private lock. */
#include <time.h>
typedef struct { unsigned long long total, idle; } ErTicks;
typedef struct {
    const void *owner;
    int tid, moved, last_cpu, ready;
    unsigned long long ticks;
    double use;
    cpu_set_t original, applied;
} ErWorker;
static ErWorker er_workers[5];
static pthread_mutex_t er_mu=PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t er_once=PTHREAD_ONCE_INIT;

static int er_index(const char *s) {
    return !strncmp(s,"FD4JobWorker:",13) && s[13]>='1' && s[13]<='5' && !s[14] ? s[13]-'1' : -1;
}
static int er_read_cores(ErTicks *out) {
    FILE *f=fopen("/proc/stat","re");
    char line[1024];
    unsigned seen=0;
    while (f && fgets(line,sizeof line,f)) {
        unsigned n;
        unsigned long long a,b,c,d,e,g,h,i;
        if (sscanf(line,"cpu%u %llu %llu %llu %llu %llu %llu %llu %llu",
                   &n,&a,&b,&c,&d,&e,&g,&h,&i)!=9 || n>=8) continue;
        out[n]=(ErTicks){a+b+c+d+e+g+h+i,d};
        seen|=1u<<n;
        if (seen==255) break;
    }
    if (f) fclose(f);
    return seen==255;
}
/* A second source for phones which deny /proc/stat. Require a complete,
 * consistent idle counter set; never substitute process CPU for system load. */
static int er_idle(ErTicks *out) {
    static int states[8];
    for (int n=0;n<8;n++) {
        struct timespec ts;
        unsigned long long sum=0,v;
        int j=0;
        for (;j<32;j++) {
            char path[128];
            snprintf(path,sizeof path,"/sys/devices/system/cpu/cpu%d/cpuidle/state%d/time",n,j);
            FILE *f=fopen(path,"re");
            if (!f) { if (errno==ENOENT) break; return 0; }
            int ok=fscanf(f,"%llu",&v)==1;
            fclose(f);
            if (!ok) return 0;
            sum+=v;
        }
        if (!j || j==32 || (states[n] && states[n]!=j)) return 0;
        states[n]=j;
        if (clock_gettime(CLOCK_MONOTONIC,&ts)) return 0;
        out[n]=(ErTicks){ts.tv_sec*1000000ULL+ts.tv_nsec/1000,sum};
    }
    return 1;
}
#ifdef ER_CPU7_MOCK
#define er_sample fake_sample
#else
static int er_sample(int tid,unsigned long long *ticks,int *cpu) {
    char path[96],line[2048],*save=NULL;
    snprintf(path,sizeof path,"/proc/self/task/%d/stat",tid);
    FILE *f=fopen(path,"re");
    if (!f) return 0;
    int ok=fgets(line,sizeof line,f)!=NULL;
    fclose(f);
    char *p=ok?strrchr(line,')'):NULL;
    if (!p) return 0;
    *ticks=0;
    p=strtok_r(p+1," ",&save);
    for (int j=3;p;j++,p=strtok_r(NULL," ",&save)) {
        if (j==14 || j==15) *ticks+=strtoull(p,NULL,10);
        if (j==39) { *cpu=atoi(p); return *cpu>=0 && *cpu<8; }
    }
    return 0;
}
#endif
static void er_restore(ErWorker *w) {
    if (!w->moved) return;
    cpu_set_t now;
    if (sched_getaffinity(w->tid,sizeof now,&now)) return;
    if (CPU_EQUAL(&now,&w->applied) &&
        sched_setaffinity(w->tid,sizeof now,&w->original)) {
        fprintf(stderr,"CPU7: restore failed tid=%d errno=%d\n",w->tid,errno);
        return;
    }
    printf("CPU7: release tid=%d\n",w->tid);
    w->moved=0;
    w->ready=0;
}
static double er_budget(const double *prev,const double *cur,int active,cpu_set_t *dest) {
    CPU_ZERO(dest);
    if (cur[7]<(active?70:75)) return 0;
    double spare=0;
    for (int i=0;i<5;i++) {
        double x=cur[i]>prev[i]?cur[i]:prev[i];
        if (x>=82) return 0;
        if (x<=75) { CPU_SET(i,dest); spare+=x<70?8:78-x; }
    }
    return CPU_COUNT(dest)>=3 ? spare*.65 : 0;
}
static unsigned er_skip[8]; /* monitor thread only */
static void er_decide(double *prev,double *cur,double tick_percent,int valid) {
    static int cool;
    int active=0;
    for (int k=0;k<5;k++) active+=er_workers[k].moved;
    cpu_set_t dest;
    double budget=er_budget(prev,cur,active,&dest);
    if (cool) { --cool; budget=0; }
    if (!valid) budget=0;
    int count=0;
    /* Charge the entire worker, even if only part of its time was on CPU7.
     * Last CPU is sampled, not used as an estimate of CPU residency. */
    for (int k=0;k<5;k++) {
        ErWorker *w=er_workers+k;
        if (!w->tid) continue;
        unsigned long long ticks;
        int cpu;
        if (!er_sample(w->tid,&ticks,&cpu) || ticks<w->ticks) {
            ++er_skip[0]; er_restore(w); w->ready=0; continue;
        }
        double use=(ticks-w->ticks)*tick_percent;
        int seen=cpu==7 || w->last_cpu==7;
        w->last_cpu=cpu; w->ticks=ticks;
        double need=use>w->use?use:w->use;
        w->use=use;
        if (!w->ready) { w->ready=1; w->use=0; continue; }
        need=1.25*(need<4?4:need);
        cpu_set_t now;
        int reason = !w->moved && !seen ? 1 : use<2 ? 2 : need>budget ? 3 :
                     count>=2 ? 4 : sched_getaffinity(w->tid,sizeof now,&now) ? 5 : -1;
        if (reason>=0) { ++er_skip[reason]; er_restore(w); continue; }
        if (w->moved) {
            if (!CPU_EQUAL(&now,&w->applied) || !CPU_EQUAL(&now,&dest)) {
                ++er_skip[6]; er_restore(w); continue;
            }
        } else {
            if (active || !CPU_ISSET(7,&now)) { ++er_skip[6]; continue; }
            cpu_set_t allowed;
            CPU_AND(&allowed,&dest,&now);
            if (!CPU_EQUAL(&allowed,&dest)) { ++er_skip[6]; continue; }
            if (sched_setaffinity(w->tid,sizeof dest,&dest)) { ++er_skip[7]; continue; }
            w->original=now; w->applied=dest; w->moved=1;
            printf("CPU7: move tid=%d load7=%.1f worker=%.1f destinations=%d\n",
                   w->tid,cur[7],use,CPU_COUNT(&dest));
        }
        budget-=need; count++;
    }
    if (active>count) cool=2;
}
static void *er_monitor(void *unused) {
    (void)unused;
    ErTicks a[8],b[8];
    double prev[8]={0},cur[8]={0};
    long hz=sysconf(_SC_CLK_TCK);
    int proc=er_read_cores(a);
    if (hz<=0 || (!proc && !er_idle(a))) {
        puts("CPU7: no system counters, unchanged"); return NULL;
    }
    printf("CPU7: monitoring via %s\n",proc?"proc":"cpuidle");
    int warm=0, windows=0;
    for (;;) {
        struct timespec wait={1,0};
        while (nanosleep(&wait,&wait) && errno==EINTR) {}
        int ok=proc?er_read_cores(b):er_idle(b);
        for (int i=0;ok && i<8;i++) {
            if (b[i].total<=a[i].total || b[i].idle<a[i].idle ||
                b[i].idle-a[i].idle>b[i].total-a[i].total) { ok=0; break; }
            cur[i]=100.-100.*(b[i].idle-a[i].idle)/(b[i].total-a[i].total);
        }
        pthread_mutex_lock(&er_mu);
        er_decide(prev,cur,100./hz,ok && warm);
        pthread_mutex_unlock(&er_mu);
        if (++windows==5) {
            printf("CPU7 skips sample=%u unseen=%u low=%u budget=%u limit=%u get=%u mask_or_active=%u set=%u\n",
                   er_skip[0],er_skip[1],er_skip[2],er_skip[3],er_skip[4],er_skip[5],er_skip[6],er_skip[7]);
            memset(er_skip,0,sizeof er_skip);
            windows=0;
        }
        if (!ok) {
            puts("CPU7: interrupted counters, restoring");
            warm=0;
            while (!(proc?er_read_cores(a):er_idle(a))) {
                sleep(2);
                pthread_mutex_lock(&er_mu);
                for (int k=0;k<5;k++) er_restore(er_workers+k);
                pthread_mutex_unlock(&er_mu);
            }
            continue;
        }
        memcpy(a,b,sizeof a); memcpy(prev,cur,sizeof cur); warm=1;
    }
    return NULL;
}
static void er_spawn(void) {
    pthread_t id;
    if (!pthread_create(&id,NULL,er_monitor,NULL)) pthread_detach(id);
}
static void er_register(const void *owner,int tid,const char *name) {
    int k=er_index(name);
    if (k<0) return;
    const char *v=getenv("BB_ELDEN_ADAPTIVE_AFFINITY");
    if (!v || strcmp(v,"1") || getenv("BB_AFFINITY_MAP") || sysconf(_SC_NPROCESSORS_CONF)!=8) return;
    pthread_mutex_lock(&er_mu);
    if (!er_workers[k].tid) {
        er_workers[k].tid=tid; er_workers[k].owner=owner;
        printf("CPU7: candidate tid=%d name=%s\n",tid,name);
    }
    pthread_mutex_unlock(&er_mu);
    pthread_once(&er_once,er_spawn);
}
static void er_remove(const void *owner,int exiting) {
    const char *v=getenv("BB_ELDEN_ADAPTIVE_AFFINITY");
    if (!v || *v!='1') return;
    pthread_mutex_lock(&er_mu);
    for (int i=0;i<5;i++) if (er_workers[i].owner==owner) {
        if (!exiting) er_restore(er_workers+i);
        if (exiting || !er_workers[i].moved) er_workers[i]=(ErWorker){0};
    }
    pthread_mutex_unlock(&er_mu);
}
