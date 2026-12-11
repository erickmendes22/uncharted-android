// SPDX-License-Identifier: GPL-2.0-or-later
#include "guest_cpu.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>

extern "C" {
void* runtime_low_map(size_t size, int prot);
void spider_aot_init(void* (*map)(size_t, int));
void runtime_mutex_init_stats();
#if defined(__ANDROID__) && defined(__aarch64__)
void spider_aot_query_published();
void bbgpu_set_spider_query_notify(void (*notify)());
void spider_aot_readback_published();
void bbgpu_set_spider_readback_notify(void (*notify)());
#endif
int spider_aot_context_get(GuestContext*);
int spider_aot_context_set(const GuestContext*);
uintptr_t spider_aot_return_address(uintptr_t);
void guest_cpu_code(uintptr_t, size_t);
uint64_t guest_cpu_call(uintptr_t, unsigned, const uint64_t*);
uintptr_t guest_cpu_host_function(void*);
void guest_cpu_thread_stack(void*, size_t);
void guest_cpu_set_gs(void*);
int guest_cpu_handle_fault(int, siginfo_t*, void*);
uintptr_t guest_cpu_stack_pointer();
}

int guest_cpu_init() {
    runtime_mutex_init_stats();
    spider_aot_init(runtime_low_map);
#if defined(__ANDROID__) && defined(__aarch64__)
    bbgpu_set_spider_query_notify(spider_aot_query_published);
    bbgpu_set_spider_readback_notify(spider_aot_readback_published);
#endif
    return 0;
}

uintptr_t guest_host_function(const void* fn, const char* name, GuestAbi abi) {
    if (!fn) return 0;
    if (abi != GUEST_ABI_SYSV) {
        std::fprintf(stderr, "AOT: unsupported host ABI for %s\n", name ? name : "callback");
        std::abort();
    }
    return guest_cpu_host_function(const_cast<void*>(fn));
}

uint64_t guest_call(uintptr_t fn, const uint64_t* args, unsigned count) {
    return guest_cpu_call(fn, count, args);
}

uint64_t guest_call_on_stack(uintptr_t fn, const uint64_t* args, unsigned count, void* top) {
    guest_set_stack(top);
    return guest_call(fn, args, count);
}

void guest_set_gs_base(uint64_t gs) { guest_cpu_set_gs(reinterpret_cast<void*>(gs)); }
void guest_set_stack(void* top) { guest_cpu_thread_stack(top, 0); }
int guest_cpu_signal(int sig, void* info, void* context) {
    return guest_cpu_handle_fault(sig, static_cast<siginfo_t*>(info), context);
}

int guest_context_get(GuestContext* out) { return spider_aot_context_get(out); }
int guest_context_set(const GuestContext* in) { return spider_aot_context_set(in); }
int guest_cpu_describe_thread(char* out, size_t size) {
    const auto sp = guest_cpu_stack_pointer();
    if (!sp) return 0;
    return std::snprintf(out, size, "AOT guest rsp=%#llx return=%#llx",
                         static_cast<unsigned long long>(sp),
                         static_cast<unsigned long long>(guest_cpu_return_address()));
}
int guest_cpu_describe_stack(char*, size_t) { return 0; }
int guest_cpu_describe_registers(char*, size_t) { return 0; }
uint64_t guest_cpu_guest_rsp() { return guest_cpu_stack_pointer(); }
uint64_t guest_cpu_return_address() { return spider_aot_return_address(0); }
