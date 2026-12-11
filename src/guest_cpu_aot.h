/* ABI for ahead-of-time native guest modules. No FEX or x86 executable veneers. */
#ifndef BB_GUEST_CPU_AOT_H
#define BB_GUEST_CPU_AOT_H
#include <stddef.h>
#include <stdint.h>
#include "guest_cpu.h"
#ifdef __cplusplus
extern "C" {
#endif

#define GUEST_AOT_ABI_VERSION 1u
#define GUEST_AOT_NO_TSO 1u
#define GUEST_AOT_STRICT 2u
#define GUEST_AOT_MISSING_OFFSET UINT32_MAX
#if defined(__GNUC__)
#define GUEST_AOT_EXPORT __attribute__((visibility("default")))
#else
#define GUEST_AOT_EXPORT
#endif

struct State;
struct Memory;
typedef struct Memory* (*GuestAotTraceFn)(struct State*, uint64_t, struct Memory*);

/* Offsets must come from the same Remill target data layout as the native code.
 * The loader validates every offset/width before publishing any traces. */
typedef struct GuestAotStateLayout {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t state_size;
    uint32_t state_alignment;
    uint32_t gpr[16]; /* GuestContext order: RAX,RCX,RDX,RBX,RSP,RBP,RSI,RDI,R8..R15 */
    uint32_t rip, fs_base, gs_base;
    uint32_t xmm[16]; /* complete 128-bit registers; wider state remains in state_size */
    uint32_t mxcsr, fcw, df;
} GuestAotStateLayout;

typedef struct GuestAotTrace {
    uint64_t address; /* exact address in the mapped prepared guest image */
    GuestAotTraceFn function;
} GuestAotTrace;

typedef struct GuestAotModule {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t flags; /* NO_TSO and STRICT are required in this backend */
    uint32_t reserved;
    const char* name;
    const char* image_sha256; /* SHA256 of the complete prepared BBPROBE image */
    uint64_t guest_base;
    uint64_t guest_size;
    const GuestAotStateLayout* state_layout;
    const GuestAotTrace* traces;
    uint64_t trace_count;
} GuestAotModule;

/* A plugin exports this getter; it must not register/execute guest constructors. */
typedef const GuestAotModule* (*GuestAotModuleGetter)(void);

/* Registration is transactional. Guest addresses, image identity, ABI and layout
 * must all agree. Modules remain loaded for the lifetime of the process. */
int guest_aot_register_module(const GuestAotModule* module, const char* expected_name,
                              const char* expected_sha256, uint64_t expected_base,
                              uint64_t expected_size);
int guest_aot_load_module(const char* path, const char* expected_name,
                          const char* expected_sha256, uint64_t expected_base,
                          uint64_t expected_size);
const char* guest_aot_last_error(void);
uint64_t guest_aot_trace_count(void);
int guest_aot_has_entry(uint64_t address);
uintptr_t guest_aot_import_trap(uint32_t import_id, const void* handler, const char* name);

typedef struct GuestAotCallResult {
    int status;
    uint64_t escape_pc;
    uint64_t rax;
} GuestAotCallResult;
GuestAotCallResult guest_aot_call_checked(uintptr_t entry, const uint64_t* args,
                                         unsigned count, void* stack_top);

/* Runtime symbols referenced by optimized lifted modules. These are implemented
 * by guest_cpu_aot.cpp; the prototype ps4rt.c must not also be linked. */
GUEST_AOT_EXPORT struct Memory* ps4rt_dispatch_call(struct State*, uint64_t, struct Memory*);
GUEST_AOT_EXPORT struct Memory* ps4rt_dispatch_jump(struct State*, uint64_t, struct Memory*);
GUEST_AOT_EXPORT struct Memory* ps4rt_dispatch_missing(struct State*, uint64_t, struct Memory*);
GUEST_AOT_EXPORT struct Memory* ps4rt_hypercall(struct State*, struct Memory*, uint32_t);
#if defined(__GNUC__)
__attribute__((noreturn))
#endif
GUEST_AOT_EXPORT void ps4rt_escape(int kind, uint64_t pc);

#ifdef __cplusplus
}
#endif
#endif
