// Executes the production native backend and its host ABI bridge. The trace
// fixture implements the published ABI; it is not a game/performance workload.
#include "guest_cpu_aot.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

struct alignas(64) State {
    uint64_t gpr[16];
    uint64_t rip, fs, gs;
    uint8_t xmm[16][16];
    uint32_t mxcsr;
    uint16_t fcw;
    uint8_t df;
    uint8_t otherwise[185];
};
struct Memory {};
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr,"check %u failed at %s:%d: %s\n", checks, __FILE__, __LINE__, #c); std::abort(); } } while (0)
constexpr uint64_t Base = 0x400000;
constexpr uint64_t Stop = 0x0000dead0000beefull;
static constexpr char Hash[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static GuestAotStateLayout Layout() {
    GuestAotStateLayout l{};
    l.abi_version = GUEST_AOT_ABI_VERSION; l.struct_size = sizeof(l);
    l.state_size = sizeof(State); l.state_alignment = alignof(State);
    for (unsigned i=0;i<16;++i) { l.gpr[i] = offsetof(State,gpr)+8*i; l.xmm[i]=offsetof(State,xmm)+16*i; }
    l.rip=offsetof(State,rip); l.fs_base=offsetof(State,fs); l.gs_base=offsetof(State,gs);
    l.mxcsr=offsetof(State,mxcsr); l.fcw=offsetof(State,fcw); l.df=offsetof(State,df);
    return l;
}
static uint64_t Load(uint64_t p) { uint64_t v; std::memcpy(&v,reinterpret_cast<void*>(p),8); return v; }
static void Store(uint64_t p,uint64_t v) { std::memcpy(reinterpret_cast<void*>(p),&v,8); }
static Memory* Ret(State* s,Memory* m) { s->rip=Load(s->gpr[GUEST_RSP]); s->gpr[GUEST_RSP]+=8; return m; }
static const unsigned ArgRegs[6]={GUEST_RDI,GUEST_RSI,GUEST_RDX,GUEST_RCX,GUEST_R8,GUEST_R9};
static uintptr_t sum_host, ms_host, float_host, pair_host, trap_host, nested_host, switch_host, resume_host;
static bool forbidden_continuation;
static bool nested_ok;
static State* outer_state;
static GuestContext saved_fiber;
alignas(16) static std::array<uint64_t,512> fiber_stack;

static uint64_t Sum16(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f,
                     uint64_t g,uint64_t h,uint64_t i,uint64_t j,uint64_t k,uint64_t l,
                     uint64_t m,uint64_t n,uint64_t o,uint64_t p) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i+10*j+11*k+12*l+13*m+14*n+15*o+16*p;
}
static double Float8(double a,double b,double c,double d,double e,double f,double g,double h) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h;
}
struct Pair { uint64_t a,b; };
static Pair ReturnPair() { return {0xabc123,0xdef456}; }
static uint64_t Trap(uint32_t id,uint64_t arg) { return (uint64_t(id)<<32)^arg; }
static uint64_t NestedHost() {
    const State before=*outer_state;
    GuestContext context{};
    const bool inside=guest_context_get(&context)==1;
    fenv_t caller_fpu;
    std::fegetenv(&caller_fpu);
    std::fesetround(FE_TOWARDZERO);
    const auto r=guest_aot_call_checked(Base+0x60,nullptr,0,nullptr);
    nested_ok=inside && r.status==0 && r.rax==0x12345678 &&
              std::fegetround()==FE_TOWARDZERO &&
              std::memcmp(&before,outer_state,sizeof(State))==0;
    std::fesetenv(&caller_fpu);
    return r.rax+1;
}
static uint64_t SwitchHost() {
    if (!guest_context_get(&saved_fiber)) std::abort();
    GuestContext target=saved_fiber;
    target.rip=Base+0x80;
    target.gpr[GUEST_RSP]=reinterpret_cast<uint64_t>(&fiber_stack.back());
    fiber_stack.back()=Stop;
    target.gpr[GUEST_RAX]=0x778899;
    target.mxcsr=0x1f80; target.fcw=0x037f;
    if (!guest_context_set(&target)) std::abort();
    return 0xbadbad; // Must never overwrite the replacement context.
}
static uint64_t ResumeHost() {
    GuestContext target=saved_fiber;
    target.gpr[GUEST_RAX]=0x112233;
    if (!guest_context_set(&target)) std::abort();
    return 0xbadbad;
}

static Memory* Args(State* s,uint64_t,Memory* m) {
    uint64_t sum=0;
    for(unsigned i=0;i<6;++i)sum+=(i+1)*s->gpr[ArgRegs[i]];
    sum+=7*Load(s->gpr[GUEST_RSP]+8)+8*Load(s->gpr[GUEST_RSP]+16);
    s->gpr[GUEST_RAX]=sum; return Ret(s,m);
}
static Memory* HostArgs(State* s,uint64_t pc,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP], call_sp=sp-160;
    Store(call_sp,Base+0xf0); s->gpr[GUEST_RSP]=call_sp;
    const bool ms=pc==Base+0x20;
    if(ms) {
        s->gpr[GUEST_RCX]=1;s->gpr[GUEST_RDX]=2;s->gpr[GUEST_R8]=3;s->gpr[GUEST_R9]=4;
        for(unsigned i=4;i<16;++i)Store(call_sp+40+8*(i-4),i+1);
    } else {
        for(unsigned i=0;i<6;++i)s->gpr[ArgRegs[i]]=i+1;
        for(unsigned i=6;i<16;++i)Store(call_sp+8+8*(i-6),i+1);
    }
    ps4rt_dispatch_call(s,ms?ms_host:sum_host,m);
    s->gpr[GUEST_RSP]=sp; return Ret(s,m);
}
static Memory* Floats(State* s,uint64_t,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP]; s->gpr[GUEST_RSP]-=96;Store(s->gpr[GUEST_RSP],Base+0xf0);
    for(unsigned i=0;i<8;++i) { double v=i+0.5;std::memcpy(s->xmm[i],&v,8); }
    ps4rt_dispatch_call(s,float_host,m); std::memcpy(&s->gpr[GUEST_RAX],s->xmm[0],8);
    s->gpr[GUEST_RSP]=sp;return Ret(s,m);
}
static Memory* Pairs(State* s,uint64_t,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP];s->gpr[GUEST_RSP]-=96;Store(s->gpr[GUEST_RSP],Base+0xf0);
    ps4rt_dispatch_call(s,pair_host,m);s->gpr[GUEST_RAX]^=s->gpr[GUEST_RDX]<<24;
    s->gpr[GUEST_RSP]=sp;return Ret(s,m);
}
static Memory* Traps(State* s,uint64_t,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP];s->gpr[GUEST_RSP]-=96;Store(s->gpr[GUEST_RSP],Base+0xf0);
    s->gpr[GUEST_RDI]=0x123456;ps4rt_dispatch_call(s,trap_host,m);
    s->gpr[GUEST_RSP]=sp;return Ret(s,m);
}
static Memory* Clobber(State* s,uint64_t,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP], rip=Load(sp);
    std::memset(s,0xa7,sizeof(State));s->gpr[GUEST_RSP]=sp+8;s->rip=rip;
    s->gpr[GUEST_RAX]=0x12345678;return m;
}
static Memory* Nested(State* s,uint64_t,Memory* m) {
    const uint64_t sp=s->gpr[GUEST_RSP];s->gpr[GUEST_RSP]-=96;Store(s->gpr[GUEST_RSP],Base+0xf0);
    s->gpr[GUEST_R15]=0xfedcba987;s->df=1;std::memset(s->otherwise,0x5a,sizeof(s->otherwise));
    std::memset(s->xmm[15],0x6c,16);outer_state=s;
    ps4rt_dispatch_call(s,nested_host,m);
    s->gpr[GUEST_RSP]=sp;return Ret(s,m);
}
static Memory* FiberStart(State* s,uint64_t,Memory* m) {
    s->gpr[GUEST_RSP]-=8;Store(s->gpr[GUEST_RSP],Base+0x90);
    ps4rt_dispatch_call(s,switch_host,m);
    forbidden_continuation=true;return Ret(s,m);
}
static Memory* FreshFiber(State* s,uint64_t,Memory* m) {
    s->gpr[GUEST_RAX]+=s->mxcsr;return Ret(s,m);
}
static Memory* FiberAfter(State* s,uint64_t,Memory* m) {
    s->gpr[GUEST_RAX]+=7;return Ret(s,m);
}
static Memory* FiberResume(State* s,uint64_t,Memory* m) {
    s->gpr[GUEST_RSP]-=8;Store(s->gpr[GUEST_RSP],Base+0xf0);
    ps4rt_dispatch_call(s,resume_host,m);
    forbidden_continuation=true;return Ret(s,m);
}
static Memory* TLS(State* s,uint64_t,Memory* m) {
    s->gpr[GUEST_RAX]=s->fs^s->gs^s->gpr[GUEST_RDI];
    if(s->fs!=s->gpr[GUEST_RDI]||s->gs!=s->gpr[GUEST_RDI])s->gpr[GUEST_RAX]=0;
    return Ret(s,m);
}
static Memory* Missing(State* s,uint64_t,Memory* m) { return ps4rt_dispatch_missing(s,0x12349999,m); }
static Memory* Hypercall(State* s,uint64_t,Memory* m) {
    ps4rt_hypercall(s,m,static_cast<uint32_t>(s->gpr[GUEST_RDI])); return Ret(s,m);
}
static Memory* BareRet(State* s,uint64_t,Memory* m) { return Ret(s,m); }

int main() {
    auto layout=Layout();
    GuestAotTrace traces[]={
        {Base,Args},{Base+0x10,HostArgs},{Base+0x20,HostArgs},{Base+0x30,Floats},
        {Base+0x40,Pairs},{Base+0x50,Traps},{Base+0x60,Clobber},{Base+0x70,FiberStart},
        {Base+0x80,FreshFiber},{Base+0x90,FiberAfter},{Base+0xa0,FiberResume},
        {Base+0xb0,TLS},{Base+0xc0,Nested},{Base+0xd0,Missing},{Base+0xe0,Hypercall},{Base+0xf0,BareRet}};
    GuestAotModule module{1,sizeof(GuestAotModule),GUEST_AOT_NO_TSO|GUEST_AOT_STRICT,0,
                          "fixture",Hash,Base,0x1000,&layout,traces,std::size(traces)};
    CHECK(guest_cpu_init()==0);CHECK(guest_context_get(nullptr)==0);CHECK(guest_context_set(nullptr)==0);
    CHECK(guest_aot_call_checked(Base,nullptr,0,nullptr).status!=0);
    auto Bad=[&](GuestAotModule test) {
        const auto before=guest_aot_trace_count();
        CHECK(guest_aot_register_module(&test,"fixture",Hash,Base,0x1000)==-1);
        CHECK(guest_aot_trace_count()==before);
    };
    auto invalid=module;invalid.flags=GUEST_AOT_NO_TSO;Bad(invalid);
    invalid=module;invalid.reserved=1;Bad(invalid);
    invalid=module;invalid.abi_version=2;Bad(invalid);
    invalid=module;invalid.name="wrong";Bad(invalid);
    invalid=module;invalid.image_sha256="wrong";Bad(invalid);
    invalid=module;invalid.guest_base++;Bad(invalid);
    auto bad_layout=layout;bad_layout.xmm[0]=bad_layout.gpr[0];invalid=module;invalid.state_layout=&bad_layout;Bad(invalid);
    bad_layout=layout;bad_layout.fcw=bad_layout.state_size;Bad(invalid);
    bad_layout=layout;bad_layout.state_alignment=7;Bad(invalid);
    GuestAotTrace invalid_traces[2]={{Base,BareRet},{Base,BareRet}};
    invalid=module;invalid.traces=invalid_traces;invalid.trace_count=2;Bad(invalid);
    invalid_traces[1].address=Base+0x1000;Bad(invalid);
    invalid_traces[1].address=Base+2;invalid_traces[1].function=nullptr;Bad(invalid);
    CHECK(guest_aot_register_module(&module,"fixture",Hash,Base,0x1000)==0);
    CHECK(guest_aot_trace_count()==std::size(traces));Bad(module);
    CHECK(guest_aot_has_entry(Base));CHECK(!guest_aot_has_entry(Base+1));
    CHECK(guest_aot_load_module("/definitely/no/aot/plugin","fixture",Hash,Base,0x1000)==-1);
    sum_host=guest_host_function(reinterpret_cast<const void*>(&Sum16),"sum16",GUEST_ABI_SYSV);
    ms_host=guest_host_function(reinterpret_cast<const void*>(&Sum16),"sum16-ms",GUEST_ABI_MS);
    float_host=guest_host_function(reinterpret_cast<const void*>(&Float8),"float8",GUEST_ABI_SYSV);
    pair_host=guest_host_function(reinterpret_cast<const void*>(&ReturnPair),"pair",GUEST_ABI_SYSV);
    trap_host=guest_aot_import_trap(753,reinterpret_cast<const void*>(&Trap),"unresolved");
    nested_host=guest_host_function(reinterpret_cast<const void*>(&NestedHost),"nested",GUEST_ABI_SYSV);
    switch_host=guest_host_function(reinterpret_cast<const void*>(&SwitchHost),"switch",GUEST_ABI_SYSV);
    resume_host=guest_host_function(reinterpret_cast<const void*>(&ResumeHost),"resume",GUEST_ABI_SYSV);
    CHECK(sum_host&&ms_host&&float_host&&pair_host&&trap_host&&nested_host&&switch_host&&resume_host);
    CHECK(guest_host_function(reinterpret_cast<const void*>(&Sum16),"same",GUEST_ABI_SYSV)==sum_host);
    CHECK(sum_host!=ms_host);CHECK(!guest_host_function(nullptr,"null",GUEST_ABI_SYSV));
    CHECK(guest_aot_import_trap(753,reinterpret_cast<const void*>(&Trap),"same")==trap_host);
    CHECK(guest_aot_import_trap(754,reinterpret_cast<const void*>(&Trap),"different")!=trap_host);
    uint64_t args[]={1,2,3,4,5,6,7,8};
    auto result=guest_aot_call_checked(Base,args,8,nullptr);
    CHECK(result.status==0);CHECK(result.rax==204);
    for(unsigned i=0;i<1000;++i)CHECK(guest_call(Base,args,8)==204);
    CHECK(guest_call(Base+0x10,nullptr,0)==1496);CHECK(guest_call(Base+0x20,nullptr,0)==1496);
    const auto bits=guest_call(Base+0x30,nullptr,0);double fp;std::memcpy(&fp,&bits,8);CHECK(fp==186.0);
    CHECK(guest_call(Base+0x40,nullptr,0)==(0xabc123ull^(0xdef456ull<<24)));
    CHECK(guest_call(Base+0x50,nullptr,0)==((753ull<<32)^0x123456));
    CHECK(guest_call(Base+0xc0,nullptr,0)==0x12345679);CHECK(nested_ok);
    fenv_t caller_fpu;
    CHECK(std::fegetenv(&caller_fpu)==0);
    for (const int rounding : {FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO}) {
        CHECK(std::fesetround(rounding)==0);
        CHECK(std::feclearexcept(FE_ALL_EXCEPT)==0);
        CHECK(std::feraiseexcept(FE_DIVBYZERO)==0);
        CHECK(guest_call(Base,args,8)==204);
        CHECK(std::fegetround()==rounding);
        CHECK(std::fetestexcept(FE_ALL_EXCEPT)==FE_DIVBYZERO);
        CHECK(guest_aot_call_checked(Base+0xd0,nullptr,0,nullptr).status==3);
        CHECK(std::fegetround()==rounding);
        CHECK(std::fetestexcept(FE_ALL_EXCEPT)==FE_DIVBYZERO);
        CHECK(guest_call(Base+0xc0,nullptr,0)==0x12345679 && nested_ok);
        CHECK(std::fegetround()==rounding);
        CHECK(std::fetestexcept(FE_ALL_EXCEPT)==FE_DIVBYZERO);
    }
    CHECK(std::fesetenv(&caller_fpu)==0);
    result=guest_aot_call_checked(Base+0xd0,nullptr,0,nullptr);
    CHECK(result.status==3);CHECK(result.escape_pc==0x12349999);
    CHECK(std::strstr(guest_aot_last_error(),"native guest escape 3"));
    CHECK(guest_call(Base,args,8)==204);
    CHECK(guest_aot_last_error()[0]=='\0');
    CHECK(guest_aot_call_checked(Base,args,9,nullptr).status!=0);
    CHECK(guest_aot_call_checked(Base,nullptr,1,nullptr).status!=0);
    CHECK(guest_aot_call_checked(0,args,8,nullptr).status!=0);
    CHECK(guest_call(Base+0x70,nullptr,0)==0x778899+0x1f80);CHECK(!forbidden_continuation);
    CHECK(saved_fiber.rip==switch_host+8);
    uint64_t migrated_result=0;
    std::thread migrant([&]{guest_set_gs_base(0x9988);migrated_result=guest_call(Base+0xa0,nullptr,0);});migrant.join();
    CHECK(migrated_result==0x112233+7);CHECK(!forbidden_continuation);
    std::atomic<unsigned> thread_failures{};
    std::vector<std::thread> readers;
    for(unsigned t=0;t<4;++t)readers.emplace_back([&,t]{
        const uint64_t gs=0x123400+t;guest_set_gs_base(gs);
        for(unsigned i=0;i<500;++i) {
            if(guest_call(Base,args,8)!=204||guest_call(Base+0xb0,&gs,1)!=gs)++thread_failures;
        }
    });
    for(unsigned i=0;i<100;++i) {
        GuestAotTrace trace{Base+0x2000+16*i,BareRet};
        GuestAotModule extra=module;extra.guest_base=Base+0x2000+16*i;extra.guest_size=16;
        extra.traces=&trace;extra.trace_count=1;
        CHECK(guest_aot_register_module(&extra,"fixture",Hash,extra.guest_base,16)==0);
        CHECK(guest_aot_import_trap(1000+i,reinterpret_cast<const void*>(&Trap),"concurrent")!=0);
    }
    for(auto&thread:readers)thread.join();
    CHECK(thread_failures==0);
    CHECK(guest_aot_trace_count()==std::size(traces)+100);
    const uint64_t rdtsc=0x103,unknown=0xdead;
    CHECK(guest_aot_call_checked(Base+0xe0,&rdtsc,1,nullptr).status==0);
    CHECK(guest_aot_call_checked(Base+0xe0,&unknown,1,nullptr).status==5);
    CHECK(guest_cpu_signal(11,nullptr,nullptr)==0);
    CHECK(guest_context_get(&saved_fiber)==0);CHECK(guest_context_set(&saved_fiber)==0);
    char description[1024];CHECK(guest_cpu_describe_thread(description,sizeof(description))>0);
    CHECK(guest_cpu_describe_registers(description,sizeof(description))>0);
    CHECK(guest_cpu_return_address()==0);CHECK(guest_cpu_fault_rip(0)==0);
    CHECK(guest_call(Base,args,8)==204);
    std::printf("production AOT backend: PASS %u checks; native ABI, state restore, fibers, TLS, transactional dispatch\n",checks);
}
