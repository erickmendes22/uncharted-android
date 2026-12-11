// Native execution of statically translated guest modules. No FEX, decoder,
// runtime code generation or executable x86 veneers are used by this backend.
#include "guest_cpu_aot.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <csetjmp>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr size_t MaxHosts = 65536;
constexpr uintptr_t TokenStride = 16;
constexpr uintptr_t ReturnOffset = 8;
constexpr uint64_t StopAddress = 0x0000dead0000beefull;
constexpr size_t StackSize = 2u << 20;
constexpr size_t StackHeadroom = 4096;
enum { UnresolvedJump = 1, UnresolvedCall = 2, MissingBlock = 3,
       InvalidModule = 8, InvalidState = 9, Resume = 100 };

thread_local char error_text[512];
int Error(const char* message) {
    std::snprintf(error_text, sizeof(error_text), "%s", message);
    return -1;
}
[[noreturn]] void Fatal(const char* message, uint64_t pc = 0) {
    std::fprintf(stderr, "Guest CPU (AOT): %s at guest %#" PRIx64 "\n", message, pc);
    std::fflush(stderr);
    _exit(86);
}

struct Host {
    const void* function;
    std::string name;
    GuestAbi abi;
    uint32_t import_id;
    bool trap;
};
std::mutex registration_mutex;
std::array<std::atomic<const Host*>, MaxHosts> hosts{};
std::vector<std::unique_ptr<Host>> host_owners;
std::atomic<uintptr_t> tokens{};
std::atomic<size_t> host_count{};

struct TraceTable {
    std::vector<GuestAotTrace> slots;
    size_t count{};
    explicit TraceTable(size_t size) : slots(size) {}
    size_t Slot(uint64_t pc) const {
        pc ^= pc >> 30; pc *= 0xbf58476d1ce4e5b9ULL;
        pc ^= pc >> 27; pc *= 0x94d049bb133111ebULL; pc ^= pc >> 31;
        return static_cast<size_t>(pc) & (slots.size() - 1);
    }
    bool Insert(GuestAotTrace trace) {
        size_t i = Slot(trace.address);
        while (slots[i].address && slots[i].address != trace.address)
            i = (i + 1) & (slots.size() - 1);
        if (slots[i].address) return false;
        slots[i] = trace; ++count; return true;
    }
    GuestAotTraceFn Find(uint64_t pc) const {
        for (size_t i = Slot(pc); slots[i].address; i = (i + 1) & (slots.size() - 1))
            if (slots[i].address == pc) return slots[i].function;
        return nullptr;
    }
};
std::atomic<const TraceTable*> published_traces{};
// Registration is cold (one publication per module). Retaining older immutable
// tables makes readers lock-free without per-call refcounts or reclamation races.
std::vector<std::unique_ptr<TraceTable>> trace_tables;
GuestAotStateLayout state_layout{};
std::atomic<bool> layout_ready{};

GuestAotTraceFn FindTrace(uint64_t pc) {
    const auto* table = published_traces.load(std::memory_order_acquire);
    return table && pc ? table->Find(pc) : nullptr;
}
const Host* FindHost(uint64_t pc, bool* is_return = nullptr) {
    const auto begin = tokens.load(std::memory_order_acquire);
    if (!begin || pc < begin || pc - begin >= MaxHosts * TokenStride) return nullptr;
    const uintptr_t offset = static_cast<uintptr_t>(pc - begin);
    if ((offset % TokenStride) != 0 && (offset % TokenStride) != ReturnOffset) return nullptr;
    if (is_return) *is_return = (offset % TokenStride) == ReturnOffset;
    return hosts[offset / TokenStride].load(std::memory_order_acquire);
}
bool HashValid(const char* hash) {
    if (!hash || ::strnlen(hash, 65) != 64) return false;
    for (size_t i = 0; i < 64; ++i)
        if (!((hash[i] >= '0' && hash[i] <= '9') || (hash[i] >= 'a' && hash[i] <= 'f')))
            return false;
    return true;
}
bool ValidateLayout(const GuestAotStateLayout& l) {
    if (l.abi_version != GUEST_AOT_ABI_VERSION || l.struct_size != sizeof(l) ||
        l.state_size < 256 || l.state_size > (1u << 20) ||
        l.state_alignment < 16 || l.state_alignment > 4096 ||
        (l.state_alignment & (l.state_alignment - 1))) return false;
    struct Field { uint32_t offset, size; };
    std::array<Field, 38> fields{};
    size_t count = 0;
    for (auto o : l.gpr) fields[count++] = {o, 8};
    for (auto o : l.xmm) fields[count++] = {o, 16};
    fields[count++] = {l.rip, 8}; fields[count++] = {l.fs_base, 8};
    fields[count++] = {l.gs_base, 8}; fields[count++] = {l.mxcsr, 4};
    fields[count++] = {l.fcw, 2}; fields[count++] = {l.df, 1};
    for (size_t i = 0; i < count; ++i) {
        if (fields[i].offset > l.state_size || fields[i].size > l.state_size - fields[i].offset)
            return false;
        for (size_t j = 0; j < i; ++j)
            if (fields[i].offset < fields[j].offset + fields[j].size &&
                fields[j].offset < fields[i].offset + fields[i].size) return false;
    }
    return true;
}

template<class T> T Read(const State* state, uint32_t offset) {
    T value; std::memcpy(&value, reinterpret_cast<const uint8_t*>(state) + offset, sizeof(value));
    return value;
}
template<class T> void Write(State* state, uint32_t offset, T value) {
    std::memcpy(reinterpret_cast<uint8_t*>(state) + offset, &value, sizeof(value));
}
uint64_t Reg(const State* state, unsigned reg) { return Read<uint64_t>(state, state_layout.gpr[reg]); }
void Reg(State* state, unsigned reg, uint64_t value) { Write(state, state_layout.gpr[reg], value); }
uint64_t Load64(uint64_t address) {
    uint64_t value; std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}
void Store64(uint64_t address, uint64_t value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(value));
}
void ApplyFpuControls(const State* state) {
    const uint32_t mxcsr=Read<uint32_t>(state,state_layout.mxcsr);
#if defined(__aarch64__)
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    const unsigned x86_round=(mxcsr>>13)&3;
    const unsigned arm_round=((x86_round&1)<<1)|(x86_round>>1);
    fpcr=(fpcr & ~((uint64_t(3)<<22)|(uint64_t(1)<<24))) |
         (uint64_t(arm_round)<<22) | (uint64_t((mxcsr>>15)&1)<<24);
    asm volatile("msr fpcr, %0" : : "r"(fpcr));
#else
    const uint32_t safe_mxcsr=mxcsr&0xffff;
    const uint16_t fcw=Read<uint16_t>(state,state_layout.fcw);
    asm volatile("ldmxcsr %0" : : "m"(safe_mxcsr));
    asm volatile("fldcw %0" : : "m"(fcw));
#endif
}
struct HostFrame { const Host* host; uintptr_t token; bool replaced; HostFrame* previous; };
struct CallFrame {
    jmp_buf jump;
    CallFrame* previous;
    HostFrame* saved_host;
    unsigned previous_depth;
    volatile int reason;
    volatile uint64_t pc;
};
struct Thread {
    State* state{};
    uint8_t* stack_mapping{};
    size_t stack_mapping_size{};
    uint8_t* stack_top{};
    uint64_t gs{};
    unsigned depth{};
    HostFrame* host{};
    CallFrame* call{};
    std::vector<std::unique_ptr<std::vector<uint8_t>>> snapshots;
    ~Thread() {
        std::free(state);
        if (stack_mapping) munmap(stack_mapping, stack_mapping_size);
    }
};
thread_local Thread current;

bool EnsureThread() {
    if (!layout_ready.load(std::memory_order_acquire)) { Error("no validated AOT module registered"); return false; }
    auto& t = current;
    if (!t.state) {
        void* storage = nullptr;
        if (posix_memalign(&storage, state_layout.state_alignment, state_layout.state_size)) {
            Error("cannot allocate native guest state"); return false;
        }
        t.state = static_cast<State*>(storage);
        std::memset(storage, 0, state_layout.state_size);
        Write(t.state, state_layout.mxcsr, uint32_t{0x9fc0});
        Write(t.state, state_layout.fcw, uint16_t{0x037f});
        Write(t.state, state_layout.fs_base, t.gs); Write(t.state, state_layout.gs_base, t.gs);
    }
    if (!t.stack_top) {
        const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        t.stack_mapping_size = StackSize + 2 * page;
        void* map = mmap(nullptr, t.stack_mapping_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (map == MAP_FAILED) { Error("cannot reserve native guest stack"); return false; }
        t.stack_mapping = static_cast<uint8_t*>(map);
        if (mprotect(t.stack_mapping + page, StackSize, PROT_READ | PROT_WRITE)) {
            munmap(t.stack_mapping, t.stack_mapping_size); t.stack_mapping = nullptr;
            Error("cannot commit native guest stack"); return false;
        }
        t.stack_top = t.stack_mapping + page + StackSize;
    }
    return true;
}
[[noreturn]] void Jump(int reason, uint64_t pc, bool root) {
    auto* frame = current.call;
    if (!frame) Fatal("escape outside native guest execution", pc);
    if (root) while (frame->previous) frame = frame->previous;
    frame->reason = reason; frame->pc = pc;
    current.call = frame; current.host = frame->saved_host;
    current.depth = frame->previous_depth + 1;
    longjmp(frame->jump, 1);
}

} // namespace

// Same argument/return contract as the working FEX bridge, with no syscall exit.
// x[] contains ARM integer registers; stack[] contains integer args9..16.
extern "C" void bb_aot_call_host(const void*, const uint64_t*, const uint64_t*, uint64_t*, const uint64_t*);
#if defined(__aarch64__)
asm(R"(
.text
.globl bb_aot_call_host
.hidden bb_aot_call_host
.type bb_aot_call_host,%function
bb_aot_call_host:
  stp x29, x30, [sp, #-32]!
  mov x29, sp
  str x19, [sp, #16]
  sub sp, sp, #64
  ldp x9, x10, [x4]
  stp x9, x10, [sp]
  ldp x9, x10, [x4, #16]
  stp x9, x10, [sp, #16]
  ldp x9, x10, [x4, #32]
  stp x9, x10, [sp, #32]
  ldp x9, x10, [x4, #48]
  stp x9, x10, [sp, #48]
  mov x16, x0
  mov x19, x3
  ldp d0, d1, [x2]
  ldp d2, d3, [x2, #16]
  ldp d4, d5, [x2, #32]
  ldp d6, d7, [x2, #48]
  mov x17, x1
  ldp x0, x1, [x17]
  ldp x2, x3, [x17, #16]
  ldp x4, x5, [x17, #32]
  ldp x6, x7, [x17, #48]
  blr x16
  stp x0, x1, [x19]
  stp d0, d1, [x19, #16]
  add sp, sp, #64
  ldr x19, [sp, #16]
  ldp x29, x30, [sp], #32
  ret
.size bb_aot_call_host,.-bb_aot_call_host
)");
#elif defined(__x86_64__)
// Host correctness tests exercise the same marshalling, including stack args
// and integer/floating return registers, through a native SysV call.
asm(R"(
.text
.globl bb_aot_call_host
.hidden bb_aot_call_host
.type bb_aot_call_host,@function
bb_aot_call_host:
  push %rbp
  mov %rsp, %rbp
  push %r12
  sub $88, %rsp
  mov %rdi, %r11
  mov %rcx, %r12
  mov %rsi, %r10
  mov 48(%r10), %rax
  mov %rax, 0(%rsp)
  mov 56(%r10), %rax
  mov %rax, 8(%rsp)
  mov 0(%r8), %rax
  mov %rax, 16(%rsp)
  mov 8(%r8), %rax
  mov %rax, 24(%rsp)
  mov 16(%r8), %rax
  mov %rax, 32(%rsp)
  mov 24(%r8), %rax
  mov %rax, 40(%rsp)
  mov 32(%r8), %rax
  mov %rax, 48(%rsp)
  mov 40(%r8), %rax
  mov %rax, 56(%rsp)
  mov 48(%r8), %rax
  mov %rax, 64(%rsp)
  mov 56(%r8), %rax
  mov %rax, 72(%rsp)
  movq 0(%rdx), %xmm0
  movq 8(%rdx), %xmm1
  movq 16(%rdx), %xmm2
  movq 24(%rdx), %xmm3
  movq 32(%rdx), %xmm4
  movq 40(%rdx), %xmm5
  movq 48(%rdx), %xmm6
  movq 56(%rdx), %xmm7
  mov 0(%r10), %rdi
  mov 8(%r10), %rsi
  mov 16(%r10), %rdx
  mov 24(%r10), %rcx
  mov 32(%r10), %r8
  mov 40(%r10), %r9
  mov $8, %eax
  call *%r11
  mov %rax, 0(%r12)
  mov %rdx, 8(%r12)
  movq %xmm0, 16(%r12)
  movq %xmm1, 24(%r12)
  add $88, %rsp
  pop %r12
  pop %rbp
  ret
.size bb_aot_call_host,.-bb_aot_call_host
.section .note.GNU-stack,"",@progbits
.text
)");
#else
#error Unsupported native host for the AOT bridge
#endif

namespace {
Memory* InvokeHost(State* state, uint64_t pc, Memory* memory) {
    bool is_return = false;
    const Host* host = FindHost(pc, &is_return);
    if (!host || is_return) ps4rt_escape(UnresolvedCall, pc);
    const uint64_t sp = Reg(state, GUEST_RSP);
    uint64_t x[8]{}, d[8]{}, out[4]{}, stack[8]{};
    if (host->trap) {
        x[0] = host->import_id; x[1] = Reg(state, GUEST_RDI);
    } else if (host->abi == GUEST_ABI_MS) {
        x[0] = Reg(state, GUEST_RCX); x[1] = Reg(state, GUEST_RDX);
        x[2] = Reg(state, GUEST_R8); x[3] = Reg(state, GUEST_R9);
        std::memcpy(x + 4, reinterpret_cast<const void*>(sp + 40), 32);
        std::memcpy(stack, reinterpret_cast<const void*>(sp + 72), 64);
    } else {
        static constexpr unsigned args[6] = {GUEST_RDI,GUEST_RSI,GUEST_RDX,GUEST_RCX,GUEST_R8,GUEST_R9};
        for (unsigned i = 0; i < 6; ++i) x[i] = Reg(state, args[i]);
        std::memcpy(x + 6, reinterpret_cast<const void*>(sp + 8), 16);
        std::memcpy(stack, reinterpret_cast<const void*>(sp + 24), 64);
    }
    for (unsigned i = 0; i < 8; ++i) d[i] = Read<uint64_t>(state, state_layout.xmm[i]);
    HostFrame frame{host, static_cast<uintptr_t>(pc), false, current.host};
    current.host = &frame;
    bb_aot_call_host(host->function, x, d, out, stack);
    current.host = frame.previous;
    if (frame.replaced) Jump(Resume, Read<uint64_t>(state, state_layout.rip), true);
    Reg(state, GUEST_RAX, out[0]); Reg(state, GUEST_RDX, out[1]);
    Write(state, state_layout.xmm[0], out[2]); Write(state, state_layout.xmm[1], out[3]);
    Write(state, state_layout.rip, Load64(sp)); Reg(state, GUEST_RSP, sp + 8);
    return memory;
}
uintptr_t RegisterHost(const void* function, const char* name, GuestAbi abi, bool trap, uint32_t import_id) {
    if (!function) return 0;
    if (guest_cpu_init()) return 0;
    std::scoped_lock lock{registration_mutex};
    for (size_t i = 0; i < host_owners.size(); ++i) {
        const auto& h = *host_owners[i];
        if (h.function == function && h.abi == abi && h.trap == trap && (!trap || h.import_id == import_id))
            return tokens.load(std::memory_order_relaxed) + i * TokenStride;
    }
    if (host_owners.size() == MaxHosts) { Error("native host token table is full"); return 0; }
    auto host = std::make_unique<Host>(Host{function, name ? name : "?", abi, import_id, trap});
    const auto id = host_owners.size(); const auto* pointer = host.get();
    host_owners.push_back(std::move(host));
    hosts[id].store(pointer, std::memory_order_release);
    host_count.store(id + 1, std::memory_order_release);
    return tokens.load(std::memory_order_relaxed) + id * TokenStride;
}
uint64_t ResumePC(State* state, uint64_t pc) {
    bool is_return = false;
    if (FindHost(pc, &is_return) && is_return) {
        const uint64_t sp = Reg(state, GUEST_RSP);
        pc = Load64(sp); Reg(state, GUEST_RSP, sp + 8);
        Write(state, state_layout.rip, pc);
    }
    return pc;
}
} // namespace

extern "C" {
int guest_cpu_init(void) {
    if (tokens.load(std::memory_order_acquire)) return 0;
    std::scoped_lock lock{registration_mutex};
    if (tokens.load(std::memory_order_relaxed)) return 0;
    void* map = mmap(nullptr, MaxHosts * TokenStride, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) return Error("cannot reserve non-executable host tokens");
    tokens.store(reinterpret_cast<uintptr_t>(map), std::memory_order_release);
    std::printf("Guest CPU: native AOT, strict/no-TSO; no FEX fallback\n");
    return 0;
}
const char* guest_aot_last_error(void) { return error_text; }
uint64_t guest_aot_trace_count(void) {
    const auto* table = published_traces.load(std::memory_order_acquire);
    return table ? table->count : 0;
}
int guest_aot_has_entry(uint64_t address) { return FindTrace(address) || FindHost(address); }

int guest_aot_register_module(const GuestAotModule* module, const char* name, const char* sha,
                              uint64_t base, uint64_t size) {
    if (!module || !name || !HashValid(sha) || !size || base > UINT64_MAX - size)
        return Error("invalid expected AOT module identity");
    if (module->abi_version != GUEST_AOT_ABI_VERSION || module->struct_size != sizeof(*module) ||
        module->flags != (GUEST_AOT_NO_TSO | GUEST_AOT_STRICT) || module->reserved ||
        !module->name || std::strcmp(module->name, name) || !HashValid(module->image_sha256) ||
        std::strcmp(module->image_sha256, sha) || module->guest_base != base || module->guest_size != size)
        return Error("AOT module identity, range, flags or ABI mismatch");
    if (!module->state_layout || !ValidateLayout(*module->state_layout) ||
        !module->traces || !module->trace_count || module->trace_count > size ||
        module->trace_count > (1u << 24)) return Error("invalid AOT state layout or trace table");
    try {
        std::scoped_lock lock{registration_mutex};
        if (layout_ready.load(std::memory_order_relaxed) &&
            std::memcmp(&state_layout, module->state_layout, sizeof(state_layout)))
            return Error("AOT modules have incompatible State layouts");
        const auto* previous = published_traces.load(std::memory_order_relaxed);
        const size_t old_count = previous ? previous->count : 0;
        const size_t count = old_count + static_cast<size_t>(module->trace_count);
        if (count > (1u << 25)) return Error("AOT trace capacity exceeded");
        size_t capacity = 16;
        while (capacity < 2 * count) capacity *= 2;
        auto next = std::make_unique<TraceTable>(capacity);
        if (previous) for (const auto& trace : previous->slots)
            if (trace.address) next->Insert(trace);
        for (uint64_t i = 0; i < module->trace_count; ++i) {
            const auto trace = module->traces[i];
            if (!trace.function || !trace.address || trace.address < base || trace.address - base >= size ||
                !next->Insert(trace)) return Error("AOT trace is missing, duplicate or outside its image");
        }
        const auto* publish = next.get();
        trace_tables.push_back(std::move(next));
        if (!layout_ready.load(std::memory_order_relaxed)) {
            state_layout = *module->state_layout;
            layout_ready.store(true, std::memory_order_release);
        }
        published_traces.store(publish, std::memory_order_release);
        error_text[0] = '\0';
        return 0;
    } catch (const std::bad_alloc&) { return Error("cannot allocate AOT dispatch table"); }
}
int guest_aot_load_module(const char* path, const char* name, const char* sha, uint64_t base, uint64_t size) {
    if (!path) return Error("AOT module path is missing");
    void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) { std::snprintf(error_text, sizeof(error_text), "AOT module load: %s", dlerror()); return -1; }
    auto getter = reinterpret_cast<GuestAotModuleGetter>(dlsym(handle, "guest_aot_module_v1"));
    if (!getter) { dlclose(handle); return Error("native module has no guest_aot_module_v1 descriptor"); }
    const int result = guest_aot_register_module(getter(), name, sha, base, size);
    if (result) { dlclose(handle); return result; }
    // Registered function pointers must never outlive their loaded DSO.
    // Intentionally retain dlopen's reference. No dlclose is issued after a
    // successful publication (including during process static destruction).
    return 0;
}
uintptr_t guest_host_function(const void* function, const char* name, GuestAbi abi) {
    return RegisterHost(function, name, abi, false, 0);
}
uintptr_t guest_aot_import_trap(uint32_t id, const void* handler, const char* name) {
    return RegisterHost(handler, name, GUEST_ABI_SYSV, true, id);
}
Memory* ps4rt_dispatch_call(State* state, uint64_t pc, Memory* memory) {
    if (const auto trace = FindTrace(pc)) return trace(state, pc, memory);
    return InvokeHost(state, pc, memory);
}
Memory* ps4rt_dispatch_jump(State* state, uint64_t pc, Memory* memory) {
    const auto trace = FindTrace(pc);
    if (!trace) return InvokeHost(state, pc, memory);
#if defined(__clang__)
    [[clang::musttail]] return trace(state, pc, memory);
#else
    return trace(state, pc, memory);
#endif
}
Memory* ps4rt_dispatch_missing(State* state, uint64_t pc, Memory* memory) {
    const auto trace = FindTrace(pc);
    if (!trace) ps4rt_escape(MissingBlock, pc);
#if defined(__clang__)
    [[clang::musttail]] return trace(state, pc, memory);
#else
    return trace(state, pc, memory);
#endif
}
void ps4rt_escape(int kind, uint64_t pc) { Jump(kind ? kind : InvalidState, pc, false); }

GuestAotCallResult guest_aot_call_checked(uintptr_t entry, const uint64_t* args, unsigned count, void* top) {
    GuestAotCallResult result{};
    error_text[0] = '\0';
    if (!entry || count > 8 || (count && !args)) {
        Error("invalid native guest call arguments");
        result.status = InvalidState; result.escape_pc = entry; return result;
    }
    if (guest_cpu_init() || !EnsureThread()) {
        result.status = InvalidState; result.escape_pc = entry; return result;
    }
    Thread& t = current;
    State* const state = t.state;
    const unsigned old_depth = t.depth;
    uint8_t* saved = nullptr;
    if (old_depth) {
        while (t.snapshots.size() < old_depth) t.snapshots.push_back(std::make_unique<std::vector<uint8_t>>());
        auto& snapshot = *t.snapshots[old_depth - 1];
        snapshot.resize(state_layout.state_size); saved = snapshot.data();
        std::memcpy(saved, state, state_layout.state_size);
    }
    uint64_t stack = top ? reinterpret_cast<uint64_t>(top) : old_depth ? Reg(state, GUEST_RSP) - 256 :
                         reinterpret_cast<uint64_t>(t.stack_top) - StackHeadroom;
    stack &= ~uint64_t(15);
    if (count > 6) stack -= 16;
    for (unsigned i = 6; i < count; ++i) Store64(stack + 8 * (i - 6), args[i]);
    stack -= 8; Store64(stack, StopAddress); Reg(state, GUEST_RSP, stack);
    static constexpr unsigned registers[] = {GUEST_RDI,GUEST_RSI,GUEST_RDX,GUEST_RCX,GUEST_R8,GUEST_R9};
    for (unsigned i = 0; i < std::min(count, 6u); ++i) Reg(state, registers[i], args[i]);
    Write(state, state_layout.rip, static_cast<uint64_t>(entry));
    // The guest's controls belong to State. Preserve the native caller's full
    // environment separately, including on nested calls and longjmp escapes.
    // Copying the host environment back into State would mix x86/ARM layouts
    // and could import controls changed by a host callback into the guest.
    fenv_t caller_fpu;
    std::fegetenv(&caller_fpu);
    ApplyFpuControls(state);
    CallFrame frame{}; frame.previous = t.call; frame.saved_host = t.host; frame.previous_depth = old_depth;
    t.call = &frame; t.depth = old_depth + 1; t.host = nullptr;
    const int jumped = setjmp(frame.jump);
    if (!jumped || frame.reason == Resume) {
        for (;;) {
            const uint64_t pc = ResumePC(state, Read<uint64_t>(state, state_layout.rip));
            if (pc == StopAddress) break;
            if (const auto trace = FindTrace(pc)) trace(state, pc, nullptr);
            else InvokeHost(state, pc, nullptr);
        }
    } else {
        result.status = frame.reason; result.escape_pc = frame.pc;
        std::snprintf(error_text, sizeof(error_text), "native guest escape %d at %#" PRIx64, frame.reason, frame.pc);
    }
    result.rax = Reg(state, GUEST_RAX);
    t.call = frame.previous; t.host = frame.saved_host; t.depth = old_depth;
    if (saved) std::memcpy(state, saved, state_layout.state_size);
    std::fesetenv(&caller_fpu);
    return result;
}
uint64_t guest_call(uintptr_t entry, const uint64_t* args, unsigned count) {
    const auto result = guest_aot_call_checked(entry, args, count, nullptr);
    if (result.status) Fatal(error_text, result.escape_pc);
    return result.rax;
}
uint64_t guest_call_on_stack(uintptr_t entry, const uint64_t* args, unsigned count, void* top) {
    if (!top) Fatal("missing guest stack", entry);
    guest_set_stack(top);
    const auto result = guest_aot_call_checked(entry, args, count, top);
    if (result.status) Fatal(error_text, result.escape_pc);
    return result.rax;
}
void guest_set_gs_base(uint64_t base) {
    current.gs = base;
    if (current.state) {
        Write(current.state, state_layout.fs_base, base); Write(current.state, state_layout.gs_base, base);
    }
}
void guest_set_stack(void* top) { current.stack_top = static_cast<uint8_t*>(top); }
int guest_context_get(GuestContext* out) {
    if (!out || !current.host || !current.state) return 0;
    for (unsigned i = 0; i < 16; ++i) out->gpr[i] = Reg(current.state, i);
    out->rip = current.host->token + ReturnOffset;
    out->mxcsr = Read<uint32_t>(current.state, state_layout.mxcsr);
    out->fcw = Read<uint16_t>(current.state, state_layout.fcw);
    return 1;
}
int guest_context_set(const GuestContext* in) {
    if (!in || !current.host || !current.state) return 0;
    for (unsigned i = 0; i < 16; ++i) Reg(current.state, i, in->gpr[i]);
    Write(current.state, state_layout.rip, in->rip);
    Write(current.state, state_layout.mxcsr, in->mxcsr); Write(current.state, state_layout.fcw, in->fcw);
    ApplyFpuControls(current.state);
    current.host->replaced = true;
    return 1;
}
int guest_cpu_signal(int, void*, void*) { return 0; } // leave protection/fault recovery to the existing owner
uint64_t guest_cpu_fault_rip(uintptr_t) {
    return current.state && current.depth && !current.host ? Read<uint64_t>(current.state, state_layout.rip) : 0;
}
uint64_t guest_cpu_guest_rsp(void) { return current.state ? Reg(current.state, GUEST_RSP) : 0; }
uint64_t guest_cpu_return_address(void) {
    return current.state && current.host ? Load64(Reg(current.state, GUEST_RSP)) : 0;
}
int guest_cpu_describe_thread(char* out, size_t size) {
    if (!out || !size || !current.state) return 0;
    return std::snprintf(out, size, "  AOT guest rip=%#" PRIx64 " rsp=%#" PRIx64 "%s%s\n",
        Read<uint64_t>(current.state, state_layout.rip), Reg(current.state, GUEST_RSP),
        current.host ? " in host " : "", current.host ? current.host->host->name.c_str() : "");
}
int guest_cpu_describe_registers(char* out, size_t size) {
    if (!out || !size || !current.state) return 0;
    static const char* names[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                                 "r8","r9","r10","r11","r12","r13","r14","r15"};
    size_t used = 0;
    for (unsigned i = 0; i < 16 && used + 32 < size; ++i) {
        const int n = std::snprintf(out + used, size - used, "%s=%016" PRIx64 "%c", names[i],
                                  Reg(current.state, i), i % 4 == 3 ? '\n' : ' ');
        if (n > 0) used += static_cast<size_t>(n);
    }
    return static_cast<int>(used);
}
int guest_cpu_describe_stack(char*, size_t) { return 0; }
Memory* ps4rt_hypercall(State* state, Memory* memory, uint32_t id) {
    if (id == 0x103 || id == 0x104) {
        uint64_t tsc;
#if defined(__aarch64__)
        asm volatile("mrs %0,cntvct_el0" : "=r"(tsc));
#else
        uint32_t lo, hi; asm volatile("rdtsc" : "=a"(lo), "=d"(hi)); tsc = (uint64_t(hi) << 32) | lo;
#endif
        Reg(state, GUEST_RAX, uint32_t(tsc)); Reg(state, GUEST_RDX, tsc >> 32);
        if (id == 0x104) Reg(state, GUEST_RCX, 0);
        return memory;
    }
    if (id == 0x102) {
        const uint32_t leaf = static_cast<uint32_t>(Reg(state, GUEST_RAX));
        uint32_t a = 0, b = 0, c = 0, d = 0;
        if (leaf == 0) { a = 1; b = 0x68747541; d = 0x69746e65; c = 0x444d4163; }
        if (leaf == 1) { a = 0x00700f00; c = (1u<<0)|(1u<<9)|(1u<<19)|(1u<<20); d = (1u<<0)|(1u<<4)|(1u<<15)|(1u<<23)|(1u<<24)|(1u<<25)|(1u<<26); }
        if (leaf == 0x80000000) a = 0x80000001;
        if (leaf == 0x80000001) d = (1u<<29);
        Reg(state,GUEST_RAX,a); Reg(state,GUEST_RBX,b); Reg(state,GUEST_RCX,c); Reg(state,GUEST_RDX,d);
        return memory;
    }
    ps4rt_escape(5, id == 0x101 ? Read<uint64_t>(state,state_layout.rip) : id);
}
} // extern C
