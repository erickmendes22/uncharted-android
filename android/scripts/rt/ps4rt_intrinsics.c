// ps4rt: Remill intrinsics for aarch64. Compiled to bitcode and linked with every piece
// of lifted code before opt (everything gets inlined). Memory: guest address == host address (1:1).
// TSO emulation by default (LDAPR/STLR): without it lifted multithreaded x86 code breaks
// (notes/findings.md, 2026-10-18, t_mt on the G2). -DPS4RT_NO_TSO: plain ordinary
// ld/st. Explicit atomics and fences retain their synchronization semantics.
#include <stdbool.h>
#include <stdint.h>
#include <fenv.h>

#define INL __attribute__((always_inline))
typedef struct Memory Memory;
typedef struct State State;

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
__attribute__((noreturn)) void ps4rt_escape(int kind, uint64_t pc);

#ifdef PS4RT_NO_TSO
#define RD(N, T, U) INL T __remill_read_memory_##N(Memory *m, uint64_t a) { (void)m; T v; __builtin_memcpy(&v, (const void *)(uintptr_t)a, sizeof v); return v; }
#define WR(N, T, U) INL Memory *__remill_write_memory_##N(Memory *m, uint64_t a, T v) { __builtin_memcpy((void *)(uintptr_t)a, &v, sizeof v); return m; }
#else
// LDAPR/STLR need alignment (with LSE2: within 16 bytes), while x86 code reads unaligned
// all the time (memcpy, string parsing): libc_diff on qemu got SIGBUS and wrong values. An unaligned
// access is a plain ld/st with a barrier: dmb ishld (acquire) after a load, dmb ish before a store.
// The slow path is inline: moving it into a cold function came out bigger in code (eboot: 4126 ->
// 4611 KiB for 1500 functions) because of the call setup and saving registers.
#define ALIGNED(a, U) __builtin_expect(((a) & (sizeof(U) - 1)) == 0, 1)
#define RD(N, T, U) INL T __remill_read_memory_##N(Memory *m, uint64_t a) { \
    (void)m; U u; \
    if (sizeof(U) == 1 || ALIGNED(a, U)) u = __atomic_load_n((U *)(uintptr_t)a, __ATOMIC_ACQUIRE); \
    else { __builtin_memcpy(&u, (void *)(uintptr_t)a, sizeof u); __atomic_thread_fence(__ATOMIC_ACQUIRE); } \
    T t; __builtin_memcpy(&t, &u, sizeof t); return t; }
#define WR(N, T, U) INL Memory *__remill_write_memory_##N(Memory *m, uint64_t a, T v) { \
    U u; __builtin_memcpy(&u, &v, sizeof u); \
    if (sizeof(U) == 1 || ALIGNED(a, U)) __atomic_store_n((U *)(uintptr_t)a, u, __ATOMIC_RELEASE); \
    else { __atomic_thread_fence(__ATOMIC_RELEASE); __builtin_memcpy((void *)(uintptr_t)a, &u, sizeof u); } \
    return m; }
#endif

// Thread-local accesses (stack: address = RSP + constant; ps4lift -> __ps4_*_stack_*):
// no TSO ordering and no alignment check.
#define SRD(N, T) INL T __ps4_read_stack_##N(Memory *m, uint64_t a) { (void)m; T t; __builtin_memcpy(&t, (void *)(uintptr_t)a, sizeof t); return t; }
#define SWR(N, T) INL Memory *__ps4_write_stack_##N(Memory *m, uint64_t a, T v) { __builtin_memcpy((void *)(uintptr_t)a, &v, sizeof v); return m; }
SRD(8, uint8_t) SRD(16, uint16_t) SRD(32, uint32_t) SRD(64, uint64_t) SRD(f32, float) SRD(f64, double)
SWR(8, uint8_t) SWR(16, uint16_t) SWR(32, uint32_t) SWR(64, uint64_t) SWR(f32, float) SWR(f64, double)
RD(8, uint8_t, u8) RD(16, uint16_t, u16) RD(32, uint32_t, u32) RD(64, uint64_t, u64)
RD(f32, float, u32) RD(f64, double, u64)
WR(8, uint8_t, u8) WR(16, uint16_t, u16) WR(32, uint32_t, u32) WR(64, uint64_t, u64)
WR(f32, float, u32) WR(f64, double, u64)

// The pinned Remill memory ABI passes x87 extended values as raw 10-byte objects.
typedef struct { uint8_t b[10]; } f80_bytes;
INL Memory *__remill_read_memory_f80(Memory *m, uint64_t a, f80_bytes *out) {
    __builtin_memcpy(out, (void *)(uintptr_t)a, 10); return m;
}
INL Memory *__remill_write_memory_f80(Memory *m, uint64_t a, const f80_bytes *in) {
    __builtin_memcpy((void *)(uintptr_t)a, in, 10); return m;
}
// Remill's pinned float128_t is an 8-byte double. This intrinsic name is not
// the IEEE-quad type used separately by the x87 arithmetic lowering below.
RD(f128, double, u64)
WR(f128, double, u64)

// ARM atomics require alignment. Within an aligned 16-byte granule, a wider
// native CAS preserves neighbouring bytes and interoperates with overlapping
// naturally aligned atomic accesses. Do not turn an unaligned RMW into a
// memcpy under a private lock: aligned native RMWs would bypass that lock.
// A split-granule LOCK needs a separate global protocol; fail explicitly until
// it is implemented, instead of allowing an unnoticed torn update/SIGBUS.
static INL bool ps4rt_unaligned_compare_exchange(uint64_t a, void *expected,
                                                const void *desired, unsigned size) {
    const unsigned offset = (unsigned)(a & 15);
    if (size > 8 || offset + size > 16) ps4rt_escape(7, a);
    uint64_t want=0, put=0;
    __builtin_memcpy(&want, expected, size);
    __builtin_memcpy(&put, desired, size);
    if ((a & 7) + size <= 8) {
        uint64_t *p=(uint64_t *)(uintptr_t)(a & ~UINT64_C(7));
        const unsigned shift=(unsigned)(a & 7)*8;
        const uint64_t mask=(size==8 ? UINT64_MAX : (UINT64_C(1) << (size*8))-1) << shift;
        uint64_t old=__atomic_load_n(p,__ATOMIC_SEQ_CST);
        for (;;) {
            const uint64_t part=(old & mask) >> shift;
            if (part!=want) { __builtin_memcpy(expected,&part,size); return false; }
            const uint64_t next=(old & ~mask) | ((put << shift) & mask);
            if (__atomic_compare_exchange_n(p,&old,next,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)) return true;
        }
    }
    typedef unsigned __int128 U128;
    U128 *p=(U128 *)(uintptr_t)(a & ~UINT64_C(15));
    const unsigned shift=offset*8;
    const U128 mask=(((U128)1 << (size*8))-1) << shift;
    U128 old=__atomic_load_n(p,__ATOMIC_SEQ_CST);
    for (;;) {
        const uint64_t part=(uint64_t)((old & mask) >> shift);
        if (part!=want) { __builtin_memcpy(expected,&part,size); return false; }
        const U128 next=(old & ~mask) | (((U128)put << shift) & mask);
        if (__atomic_compare_exchange_n(p,&old,next,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)) return true;
    }
}

#define CMPXCHG(N, T) \
    INL Memory *__remill_compare_exchange_memory_##N(Memory *m, uint64_t a, T *expected, T desired) { \
        if (__builtin_expect((a & (sizeof(T)-1))==0,1)) \
            __atomic_compare_exchange_n((T *)(uintptr_t)a, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
        else ps4rt_unaligned_compare_exchange(a, expected, &desired, sizeof(T)); \
        return m; \
    }
CMPXCHG(8, uint8_t) CMPXCHG(16, uint16_t) CMPXCHG(32, uint32_t) CMPXCHG(64, uint64_t)
// Remill passes BOTH 128-bit operands by reference, unlike smaller variants.
INL Memory *__remill_compare_exchange_memory_128(Memory *m, uint64_t a,
        unsigned __int128 *expected, const unsigned __int128 *desired) {
    if (a & 15) ps4rt_escape(7, a);
    unsigned __int128 value;
    __builtin_memcpy(&value, desired, sizeof(value));
    __atomic_compare_exchange_n((unsigned __int128 *)(uintptr_t)a, expected,
                                 value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return m;
}

#define FETCH(OP, EXPR, N, T) \
    INL Memory *__remill_fetch_and_##OP##_##N(Memory *m, uint64_t a, T *v) { \
        if (__builtin_expect((a & (sizeof(T)-1))==0,1)) \
            *v = __atomic_fetch_##OP((T *)(uintptr_t)a, *v, __ATOMIC_SEQ_CST); \
        else { \
            T old, operand=*v; __builtin_memcpy(&old,(const void *)(uintptr_t)a,sizeof(T)); \
            for (;;) { T next=(T)(EXPR), seen=old; \
                if (ps4rt_unaligned_compare_exchange(a,&seen,&next,sizeof(T))) { *v=old; break; } \
                old=seen; } \
        } return m; \
    } \
    INL Memory *__remill_##OP##_and_fetch_##N(Memory *m, uint64_t a, T *v) { \
        const T operand=*v; __remill_fetch_and_##OP##_##N(m,a,v); const T old=*v; *v=(T)(EXPR); return m; \
    }
#define FETCH_ALL(OP, EXPR) FETCH(OP, EXPR, 8, uint8_t) FETCH(OP, EXPR, 16, uint16_t) FETCH(OP, EXPR, 32, uint32_t) FETCH(OP, EXPR, 64, uint64_t)
FETCH_ALL(add,old+operand) FETCH_ALL(sub,old-operand) FETCH_ALL(or,old|operand)
FETCH_ALL(and,old&operand) FETCH_ALL(xor,old^operand) FETCH_ALL(nand,~(old&operand))

#ifdef PS4RT_NO_TSO
// Strict ps4lift first proves/lowers every region into a native RMW or CAS retry.
// These fences supply ordering only; they never replace the atomic operation.
INL Memory *__remill_atomic_begin(Memory *m) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return m; }
INL Memory *__remill_atomic_end(Memory *m) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return m; }
#else
// RMW: LDADDAL/CASAL (RCsc), plain accesses: LDAPR/STLR: no barriers needed around them.
INL Memory *__remill_atomic_begin(Memory *m) { return m; }
INL Memory *__remill_atomic_end(Memory *m) { return m; }
#endif
INL Memory *__remill_barrier_load_load(Memory *m) { __atomic_thread_fence(__ATOMIC_ACQUIRE); return m; }
INL Memory *__remill_barrier_load_store(Memory *m) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return m; }
INL Memory *__remill_barrier_store_load(Memory *m) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return m; }
INL Memory *__remill_barrier_store_store(Memory *m) { __atomic_thread_fence(__ATOMIC_RELEASE); return m; }
INL Memory *__remill_delay_slot_begin(Memory *m) { return m; }
INL Memory *__remill_delay_slot_end(Memory *m) { return m; }

INL uint8_t __remill_undefined_8(void) { return 0; }
INL uint16_t __remill_undefined_16(void) { return 0; }
INL uint32_t __remill_undefined_32(void) { return 0; }
INL uint64_t __remill_undefined_64(void) { return 0; }
INL float __remill_undefined_f32(void) { return 0; }
INL double __remill_undefined_f64(void) { return 0; }
INL double __remill_undefined_f128(void) { return 0; }

INL bool __remill_flag_computation_zero(bool r, ...) { return r; }
INL bool __remill_flag_computation_sign(bool r, ...) { return r; }
INL bool __remill_flag_computation_overflow(bool r, ...) { return r; }
INL bool __remill_flag_computation_carry(bool r, ...) { return r; }
#define CMP(N) INL bool __remill_compare_##N(bool r) { return r; }
CMP(eq) CMP(neq) CMP(ult) CMP(ule) CMP(ugt) CMP(uge) CMP(slt) CMP(sle) CMP(sgt) CMP(sge)

// x87: ps4lift turns x86_fp80 into fp128 (LowerX87ToF128). Conversions through the 80-bit format:
// exact unpacking and packing with the fraction rounded 112 -> 63 bits to nearest even.
#if defined(__x86_64__)
typedef __float128 f128;
#else
typedef long double f128;  // aarch64 Linux/Android: IEEE quad
#endif
typedef union { f128 f; struct { uint64_t lo, hi; } u; } q128;

INL f128 __ps4_f80_to_f128(uint64_t m, uint16_t se) {
    q128 q;
    uint64_t sign = (uint64_t)(se >> 15) << 63;
    uint64_t e = se & 0x7fff;
    uint64_t frac = m & 0x7fffffffffffffffull;
    if (e == 0 && (m >> 63)) e = 1;  // pseudo-denormal
    q.u.hi = sign | (e << 48) | (frac >> 15);
    q.u.lo = frac << 49;
    return q.f;
}

static inline __attribute__((always_inline)) uint64_t f128_to_f80(f128 x, uint16_t *se) {
    q128 q;
    q.f = x;
    uint64_t sign = q.u.hi >> 63, e = (q.u.hi >> 48) & 0x7fff;
    uint64_t fhi = q.u.hi & 0xffffffffffffull;
    uint64_t frac = (fhi << 15) | (q.u.lo >> 49), rem = q.u.lo & ((1ull << 49) - 1), m;
    if (e == 0x7fff) {
        m = (1ull << 63) | frac;
        if ((fhi | q.u.lo) && !frac) m |= 1ull << 62;  // a NaN whose payload did not fit
    } else {
        m = (e ? (1ull << 63) : 0) | frac;
        const uint64_t half = 1ull << 48;
        if (rem > half || (rem == half && (m & 1))) {
            m++;
            if (m == 0) { m = 1ull << 63; e++; }
            else if (!e && (m >> 63)) e = 1;
        }
        if (e >= 0x7fff) { e = 0x7fff; m = 1ull << 63; }  // overflow -> inf
    }
    *se = (uint16_t)((sign << 15) | e);
    return m;
}
INL uint64_t __ps4_f128_to_f80_lo(f128 x) { uint16_t se; return f128_to_f80(x, &se); }
INL uint16_t __ps4_f128_to_f80_hi(f128 x) { uint16_t se; f128_to_f80(x, &se); return se; }

// Remill's x86 exception bits differ from ARM's FPSR layout.
INL int __remill_fpu_exception_test(int mask) {
#if defined(__aarch64__)
    uint64_t fpsr; __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    const int x86=(int)(fpsr&1) | (int)((fpsr>>6)&2) | (int)((fpsr&0x1e)<<1);
    return x86 & mask;
#else
    return fetestexcept(mask & FE_ALL_EXCEPT);
#endif
}
INL void __remill_fpu_exception_clear(int mask) {
#if defined(__aarch64__)
    const uint64_t arm=(uint64_t)(mask&1) | (uint64_t)((mask&2)<<6) | (uint64_t)((mask&0x3c)>>1);
    uint64_t fpsr; __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    fpsr &= ~arm; __asm__ volatile("msr fpsr, %0" : : "r"(fpsr));
#else
    (void)feclearexcept(mask & FE_ALL_EXCEPT);
#endif
}
INL void __remill_fpu_exception_raise(int mask) {
#if defined(__aarch64__)
    const uint64_t arm=(uint64_t)(mask&1) | (uint64_t)((mask&2)<<6) | (uint64_t)((mask&0x3c)>>1);
    uint64_t fpsr; __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    fpsr |= arm; __asm__ volatile("msr fpsr, %0" : : "r"(fpsr));
#else
    (void)feraiseexcept(mask & FE_ALL_EXCEPT);
#endif
}
INL int __remill_fpu_exception_test_and_clear(int read_mask, int clear_mask) {
    const int old=__remill_fpu_exception_test(read_mask);
    __remill_fpu_exception_clear(clear_mask); return old;
}

// The pinned Remill passes FPURoundingControl (0..3), not host FE_* values.
// Returning host constants here silently made STMXCSR fall back to nearest.
INL int __remill_fpu_get_rounding(void) {
    switch (fegetround()) {
    case FE_DOWNWARD: return 1;
    case FE_UPWARD: return 2;
    case FE_TOWARDZERO: return 3;
    default: return 0;
    }
}
INL void __remill_fpu_set_rounding(int mode) {
    int rounding;
    switch (mode) {
    case 1: rounding=FE_DOWNWARD; break;
    case 2: rounding=FE_UPWARD; break;
    case 3: rounding=FE_TOWARDZERO; break;
    default: rounding=FE_TONEAREST; break;
    }
    (void)fesetround(rounding);
}

__attribute__((noreturn)) void ps4rt_escape(int kind, uint64_t pc);
#define IO(N, T) \
    INL T __remill_read_io_port_##N(Memory *m, uint64_t port) { (void)m; ps4rt_escape(5, port); } \
    INL Memory *__remill_write_io_port_##N(Memory *m, uint64_t port, T v) { (void)m; (void)v; ps4rt_escape(5, port); }
IO(8, uint8_t) IO(16, uint16_t) IO(32, uint32_t)

INL Memory *__remill_function_return(State *s, uint64_t pc, Memory *m) { (void)s; (void)pc; return m; }
// The dispatcher (ps4rt.c). Not inlined, but it gets State: that is fine, State lives in memory
// at trace boundaries anyway.
Memory *ps4rt_dispatch_call(State *s, uint64_t pc, Memory *m);
Memory *ps4rt_dispatch_jump(State *s, uint64_t pc, Memory *m);
Memory *ps4rt_dispatch_missing(State *s, uint64_t pc, Memory *m);
Memory *ps4rt_hypercall(State *s, Memory *m, uint32_t id);
__attribute__((noreturn)) void ps4rt_escape(int kind, uint64_t pc);
INL Memory *__remill_function_call(State *s, uint64_t pc, Memory *m) { return ps4rt_dispatch_call(s, pc, m); }
INL Memory *__remill_jump(State *s, uint64_t pc, Memory *m) { return ps4rt_dispatch_jump(s, pc, m); }
INL Memory *__remill_missing_block(State *s, uint64_t pc, Memory *m) { return ps4rt_dispatch_missing(s, pc, m); }
INL Memory *__remill_error(State *s, uint64_t pc, Memory *m) { (void)s; (void)m; ps4rt_escape(4, pc); }
INL Memory *__remill_sync_hyper_call(State *s, Memory *m, uint32_t id) { return ps4rt_hypercall(s, m, id); }
INL Memory *__remill_async_hyper_call(State *s, uint64_t pc, Memory *m) { (void)s; (void)m; ps4rt_escape(6, pc); }
