// SPDX-License-Identifier: GPL-2.0-or-later
// Native ABI 2 backend. The pinned upstream source is staged by stage_elden_aot.sh.
#define guest_cpu_init bbr_init_engine
#define guest_cpu_return_address bbr_return_pc
#include <guest_cpu_aot.cpp>
#undef guest_cpu_init
#undef guest_cpu_return_address

extern "C" {
struct ErContext { uint64_t gpr[16], rip; uint32_t mxcsr; uint16_t fcw; };
void er_init(void* (*map)(size_t,int)) {
    bbr_init_engine(map);
    std::printf("Elden ARM64 AOT ABI 2, no TSO, native dispatch only\n");
}
void er_image(uintptr_t base,size_t bytes) { guest_cpu_code(base,bytes); }
uintptr_t guest_aot_import_trap(uint32_t id,const void* fn,const char*) {
    if(id>=65536) return 0;
    er_unresolved= reinterpret_cast<void(*)(uint32_t,uintptr_t)>(const_cast<void*>(fn));
    return guest_cpu_host_function(&er_traps[id]);
}
uintptr_t guest_host_function(const void* fn,const char* name,int abi) {
    if(abi) Fatal("unsupported MS host ABI");
    return guest_cpu_host_function(const_cast<void*>(fn));
}
uint64_t guest_call(uintptr_t pc,const uint64_t* args,unsigned n) {
    return guest_cpu_call(pc,n,args);
}
uint64_t guest_call_on_stack(uintptr_t pc,const uint64_t* args,unsigned n,void* top) {
    guest_cpu_thread_stack(top,0);
    return guest_cpu_call(pc,n,args);
}
void guest_set_gs_base(uint64_t base){guest_cpu_set_gs(reinterpret_cast<void*>(base));}
void guest_set_stack(void* top){guest_cpu_thread_stack(top,0);}
int guest_cpu_signal(int sig,void* si,void* uc){
    return guest_cpu_handle_fault(sig,static_cast<siginfo_t*>(si),uc);
}
int guest_context_get(ErContext* out) {
    if (!out || !er_host) return 0;
    auto& s=*er_host->s;
    std::memcpy(out->gpr,s.gregs,sizeof(out->gpr));
    out->rip=er_host->target+8;
    out->mxcsr=s.mxcsr;out->fcw=s.FCW;
    return 1;
}
int guest_context_set(const ErContext* in) {
    if(!er_host || !in) return 0;
    std::memcpy(er_host->regs,in->gpr,sizeof(in->gpr));
    er_host->rip=in->rip; er_host->mx=in->mxcsr; er_host->fcw=in->fcw;
    er_host->replace=true;
    return 1;
}
uint64_t guest_cpu_return_address(){return bbr_return_pc(0);}
uint64_t guest_cpu_guest_rsp(){return guest_cpu_stack_pointer();}
uint64_t guest_cpu_fault_rip(uintptr_t){return self && self->s && self->depth ? self->s->rip : 0;}
int guest_cpu_describe_thread(char* dst,size_t len){
    if(!len || !self || !self->s) return 0;
    int n=std::snprintf(dst,len,"AOT ARM64 pc=%#llx sp=%#llx%s\n",
        (unsigned long long)self->s->rip,(unsigned long long)self->s->gregs[GUEST_RSP],
        er_host?" in host function":"");
    return n>0?int(std::min<size_t>(len-1,n)):0;
}
int guest_cpu_describe_stack(char* dst,size_t len){
    if(!len || !er_host)return 0;
    int n=std::snprintf(dst,len,"AOT return=%#llx\n",(unsigned long long)bbr_return_pc(0));
    return n>0?int(std::min<size_t>(len-1,n)):0;
}
int guest_cpu_describe_registers(char* dst,size_t len){
    if(!self || !self->s || !len)return 0;
    size_t pos=0;
    for(int i=0;i<16 && pos+1<len;i++){
        int n=std::snprintf(dst+pos,len-pos,"r%d=%#llx%c",i,
            (unsigned long long)self->s->gregs[i],i%4==3?'\n':' ');
        if(n<=0)break;
        pos+=std::min<size_t>(len-pos-1,n);
    }
    return int(pos);
}
}
