#include "../src/runtime_memory.c"
#include <assert.h>
static Vma space[9200];
static double now(void){
 struct timespec t;clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return t.tv_sec*1e3+t.tv_nsec*1e-6;
}
static const uintptr_t base=0x1070000000ULL;
static unsigned next(unsigned *x){return *x=*x*1664525u+1013904223u;}
static void *reader(void *arg){
 unsigned seed=(uintptr_t)arg;
 for(unsigned k=0;k<200000;k++){
  uintptr_t addr=base+(next(&seed)%(9200*16384));
  unsigned size=next(&seed)%(16384*12);
  read_lock();
  uint64_t n=0;
  for(unsigned i=(addr-base)/16384;i<vma_count&&n<size;i++){
    if(space[i].kind==KIND_RESERVED||space[i].start>addr+n||space[i].end<=addr)break;
    n=space[i].end-addr;
  }
  const int expected=n>=size;
  // Exercise both cold boolean lookups and lookups after a clamp.
  if(k&1)assert(runtime_memory_is_mapped(addr,size)==expected);
  assert(runtime_memory_clamp(addr,size)==(n<size?n:size));
  assert(runtime_memory_is_mapped(addr,size)==expected);
  read_unlock();
 }
 return NULL;
}
int main(int argc,char **argv){
 vmas=space;vma_count=9200;
 for(unsigned i=0;i<vma_count;i++)space[i]=(Vma){.start=base+i*16384,.end=base+(i+1)*16384,.kind=KIND_DIRECT};
 if(argc==1){
  assert(runtime_memory_is_mapped(UINTPTR_MAX,0));
  assert(!runtime_memory_is_mapped(UINTPTR_MAX-7,8));
  assert(!runtime_memory_is_mapped(base-1,2));
  assert(runtime_memory_is_mapped(base,81920));
  write_lock();
  space[2].kind=KIND_RESERVED;
  assert(!runtime_memory_is_mapped(base,81920));
  write_unlock();
  assert(!runtime_memory_is_mapped(base,81920));
  write_lock();space[2].kind=KIND_DIRECT;write_unlock();
  assert(runtime_memory_is_mapped(base,81920));
  pthread_t threads[4];
  for(unsigned i=0;i<4;i++)pthread_create(threads+i,NULL,reader,(void*)(uintptr_t)i);
  for(unsigned i=0;i<9000;i++){
   write_lock();space[i].kind=i%5?KIND_FLEXIBLE:KIND_RESERVED;
   if(i%13==0)space[i].end-=4096;
   write_unlock();
  }
  for(unsigned i=0;i<4;i++)pthread_join(threads[i],NULL);
  puts("PASS 800000 clamp and 1200000 is_mapped comparisons with writes, reservations and gaps");return 0;
 }
 unsigned mode=atoi(argv[1]);unsigned seed=42;
 uintptr_t addresses[8192];unsigned sizes[8192];
 for(unsigned i=0;i<8192;i++){
   unsigned region=(next(&seed)>>8)%(mode==0?4:mode==1?128:mode==2?1024:9170);
   addresses[i]=base+region*16384+(next(&seed)&8191);
   sizes[i]=mode==0?128:mode==1?512:mode==2?24576:65536;
 }
 double start=now();uint64_t sum=0;
 for(unsigned f=0;f<64;f++)for(unsigned i=0;i<8192;i++)sum+=runtime_memory_clamp(addresses[i],sizes[i]);
 printf("%.6f %llu\n",(now()-start)/64,(unsigned long long)sum);
}
