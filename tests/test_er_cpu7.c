#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <assert.h>
static cpu_set_t masks[5];
static int mock_get(int tid,size_t size,cpu_set_t *out) {
    assert(size==sizeof *out); *out=masks[tid-1]; return 0;
}
static int mock_set(int tid,size_t size,const cpu_set_t *in) {
    assert(size==sizeof *in); masks[tid-1]=*in; return 0;
}
#define sched_getaffinity mock_get
#define sched_setaffinity mock_set
static int fake_sample(int tid,unsigned long long *t,int *cpu) {
    *t=100; *cpu=7; return tid>0;
}
#define ER_CPU7_MOCK
#include "../src/er_cpu7.h"
#undef er_sample
static void tick(double *cur) {
    for (int i=0;i<5;i++) {
        ErWorker *w=er_workers+i;
        w->ready=1; w->last_cpu=7;
        unsigned long long t; int cpu;
        assert(fake_sample(w->tid,&t,&cpu));
        w->ticks=t-5;
    }
    er_decide(cur,cur,1,1);
}
int main(void) {
    assert(er_index("FD4JobWorker:1")==0 && er_index("FD4JobWorker:5")==4);
    assert(er_index("FD4JobWorker:0")==-1 && er_index("FD4JobWorker:11")==-1);
    assert(er_index("DrawRec")==-1 && er_index("VkRecorder")==-1);
    double p[8]={70,70,70,70,70,86,94,90};
    cpu_set_t allowed;
    assert(er_budget(p,p,0,&allowed)==26 && CPU_COUNT(&allowed)==5);
    for(int i=5;i<8;i++) assert(!CPU_ISSET(i,&allowed));
    p[7]=73; assert(!er_budget(p,p,0,&allowed) && er_budget(p,p,1,&allowed));
    p[7]=90;
    for (int i=0;i<5;i++) {
        er_workers[i].tid=i+1;
        for(int j=0;j<8;j++) CPU_SET(j,masks+i);
    }
    CPU_CLR(7,masks);
    tick(p);
    assert(CPU_COUNT(masks)==7 && CPU_COUNT(masks+1)==5 && CPU_COUNT(masks+2)==5);
    assert(CPU_COUNT(masks+3)==8 && CPU_COUNT(masks+4)==8);
    CPU_CLR(1,masks+1);
    p[2]=82; tick(p);
    assert(CPU_COUNT(masks+1)==4 && CPU_COUNT(masks+2)==8);
    p[2]=70; tick(p); tick(p); assert(CPU_COUNT(masks+2)==8);
    tick(p); assert(CPU_COUNT(masks+2)==5);
    er_decide(p,p,1,0);
    assert(CPU_COUNT(masks+2)==8);
    assert(er_skip[3] && er_skip[4] && er_skip[6]);
    puts("PASS CPU7");
}
