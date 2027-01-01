/* SPDX-License-Identifier: MPL-2.0 */
/* The runtime interface of recompiled game code (bloodborne-recomp's docs/RECOMPILATION.md): what the C written by
 * tools/recomp/bbrecomp.c includes, and what the program (the game, tools/recomp/replay.c) gives it.
 *
 * A recompiled function takes the guest CPU state at the function's entry (its return address on
 * top of the guest stack) and returns with cpu->rip at the address it returned to, as the guest
 * code does. Guest registers live in locals inside; the CPU flags are computed lazily (RcFlags):
 * clang drops what no instruction reads. */
#ifndef BB_RECOMP_RC_H
#define BB_RECOMP_RC_H
#include "../cpu/cpu_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BB_RECOMP_API_VERSION 4u
#define BB_RECOMP_INIT "bb_recomp_init"

typedef struct {
    uint32_t version;
    uint64_t image_base;
    /* Runs the guest instruction at cpu->rip (the interpreter); returns the next rip. */
    uint64_t (*step)(BbCpu *cpu);
    /* A call of guest `target` returning to `next` (nothing pushed yet); cpu->rip is `next` after. */
    void (*call)(BbCpu *cpu, uint64_t target, uint64_t next);
    /* A tail call of cpu->rip (the function's return address on top of the stack); cpu->rip is
     * where it returned to after. */
    void (*tail)(BbCpu *cpu);
    /* The rest of the function from cpu->rip in the translator (its return address at entry_rsp);
     * cpu->rip is where it returned to after. */
    void (*bail)(BbCpu *cpu, uint64_t entry_rsp);
    /* Code generated with BB_RECOMP_TRACE=1 calls this before each instruction (its image
     * offset, the guest registers): tools/recomp/replay.c --lockstep. NULL elsewhere. */
    void (*trace)(uint64_t offset, const uint64_t r[16], const BbCpu *cpu);
    const uint32_t *starts;
    uint64_t start_count;
    void (*thrown)(BbCpu *cpu, uint64_t next);
} RcApi;

#ifndef BB_CPU_TRACE_H
typedef void (*RcFn)(BbCpu *cpu);
#endif
/* A recompiled function: its image offset and size, and the hash of the code it was generated
 * from (bbcpu_recomp_hash): a function the game's patches changed is left to the translator.
 * `direct`: the slot the library's own calls of it go through, NULL until the program sets it to
 * `fn` (the functions it runs); empty, they go through RcApi.call. */
typedef struct { uint64_t offset, size, hash; RcFn fn; RcFn *direct; } RcFunction;
/* The library's entry point: keeps `api`, returns its functions. */
typedef const RcFunction *(*RcInit)(const RcApi *api, size_t *count);

/* ---- for generated code ---- */

/* Lazy flags: the last flag-setting operation and its operands, or FK_CPU (in cpu->flags). */
enum { FK_CPU, FK_ADD, FK_SUB, FK_LOGIC, FK_INC, FK_DEC };
static inline uint64_t rc_mask(int size) { return size >= 8 ? ~UINT64_C(0) : (UINT64_C(1) << (size * 8)) - 1; }

/* RFLAGS from the lazy state (as the interpreter computes them). */
static inline uint64_t rc_flags(int kind, uint64_t a, uint64_t b, uint64_t r, int size, int saved_cf,
                                uint64_t cpu_flags) {
    if (kind == FK_CPU) return cpu_flags;
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    a &= m; b &= m; r &= m;
    uint64_t f = cpu_flags & ~(uint64_t)F_ARITH;
    int cf = 0, of = 0, af = 0;
    switch (kind) {
    case FK_ADD: cf = r < a; of = ((a ^ r) & (b ^ r) & sign) != 0; af = ((a ^ b ^ r) & 0x10) != 0; break;
    case FK_SUB: cf = a < b; of = ((a ^ b) & (a ^ r) & sign) != 0; af = ((a ^ b ^ r) & 0x10) != 0; break;
    case FK_INC: cf = saved_cf; of = r == sign; af = ((a ^ 1 ^ r) & 0x10) != 0; break;
    case FK_DEC: cf = saved_cf; of = r == sign - 1; af = ((a ^ 1 ^ r) & 0x10) != 0; break;
    default: break; /* FK_LOGIC: CF, OF, AF clear */
    }
    if (cf) f |= F_CF;
    if (of) f |= F_OF;
    if (af) f |= F_AF;
    if (!r) f |= F_ZF;
    if (r & sign) f |= F_SF;
    if (!__builtin_parity((unsigned)(r & 0xff))) f |= F_PF;
    return f;
}

static inline __attribute__((always_inline)) int rc_cond(int cc, int kind, uint64_t a, uint64_t b, uint64_t r, int size, int saved_cf,
                          uint64_t cpu_flags) {
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    const int cpu = kind == FK_CPU, sub = kind == FK_SUB;
#define RC_ZF (cpu ? (cpu_flags & F_ZF) != 0 : (r & m) == 0)
#define RC_SF (cpu ? (cpu_flags & F_SF) != 0 : (r & sign) != 0)
#define RC_CF (cpu ? (cpu_flags & F_CF) != 0 : sub ? (a & m) < (b & m) : kind == FK_ADD ? (r & m) < (a & m) : kind == FK_LOGIC ? 0 : saved_cf)
#define RC_OF (cpu ? (cpu_flags & F_OF) != 0 : sub ? ((a ^ b) & (a ^ r) & sign) != 0 : kind == FK_ADD ? ((a ^ r) & (b ^ r) & sign) != 0 \
               : kind == FK_INC ? (r & m) == sign : kind == FK_DEC ? (r & m) == sign - 1 : 0)
    int v;
    switch (cc >> 1) {
    case 0: v = RC_OF; break;
    case 1: v = RC_CF; break;
    case 2: v = RC_ZF; break;
    case 3: v = RC_CF || RC_ZF; break;
    case 4: v = RC_SF; break;
    case 5: v = cpu ? (cpu_flags & F_PF) != 0 : !__builtin_parity((unsigned)(r & 0xff)); break;
    case 6: v = RC_SF != RC_OF; break;
    default: v = RC_ZF || RC_SF != RC_OF; break;
    }
#undef RC_ZF
#undef RC_SF
#undef RC_CF
#undef RC_OF
    return (cc & 1) ? !v : v;
}

/* Guest memory: x86 ordering between threads (bb_load/bb_store: acquire/release). The stack too:
 * other threads read and write structures on it (the game's jobs report into their creator's
 * stack), so plain accesses there let the compiler reorder or merge what another thread sees. */
#ifdef RC_MARK_PAGES
static inline void rc_mark(uint64_t address) { *(volatile uint8_t *)(address >> 12) = 1; }
#else
static inline void rc_mark(uint64_t address) { (void)address; }
#endif
#define RC_AT(offset, base) ((uint64_t)((const char *)(uintptr_t)(base) + (offset)))
static inline uint64_t rc_ld(uint64_t address, int size) { return bb_load(address, size); }
static inline void rc_st(uint64_t address, int size, uint64_t value) { bb_store(address, size, value); rc_mark(address); }
#ifdef RC_PLAIN_STACK
static inline uint64_t rc_lds(uint64_t address, int size) { uint64_t v = 0; memcpy(&v, (const void *)address, (size_t)size); return v; }
static inline void rc_sts(uint64_t address, int size, uint64_t value) { memcpy((void *)address, &value, (size_t)size); }
#else
static inline uint64_t rc_lds(uint64_t address, int size) { return bb_load(address, size); }
static inline void rc_sts(uint64_t address, int size, uint64_t value) { bb_store(address, size, value); }
#endif

__attribute__((weak)) int rc_split_lock;
static __attribute__((noinline)) int rc_cas_unaligned(uint64_t address, int size, uint64_t expected, uint64_t desired, uint64_t *seen) {
    while (__atomic_exchange_n(&rc_split_lock, 1, __ATOMIC_ACQUIRE)) {}
    const uint64_t found = bb_load(address, size);
    const int ok = found == (expected & rc_mask(size));
    if (ok) { bb_store(address, size, desired); rc_mark(address); }
    __atomic_store_n(&rc_split_lock, 0, __ATOMIC_RELEASE);
    *seen = found;
    return ok;
}

/* One atomic compare-and-exchange (lock prefixes; the interpreter's atomic_cas): *seen gets the
 * value the operation found. */
static inline int rc_cas(uint64_t address, int size, uint64_t expected, uint64_t desired, uint64_t *seen) {
    int ok;
    if (__builtin_expect((address & (uint64_t)(size - 1)) != 0, 0)) return rc_cas_unaligned(address, size, expected, desired, seen);
    switch (size) {
    case 1: { uint8_t e = (uint8_t)expected; ok = __atomic_compare_exchange_n((uint8_t *)address, &e, (uint8_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    case 2: { uint16_t e = (uint16_t)expected; ok = __atomic_compare_exchange_n((uint16_t *)address, &e, (uint16_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    case 4: { uint32_t e = (uint32_t)expected; ok = __atomic_compare_exchange_n((uint32_t *)address, &e, (uint32_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    default: { uint64_t e = expected; ok = __atomic_compare_exchange_n((uint64_t *)address, &e, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    }
    if (ok) rc_mark(address);
    return ok;
}

static inline uint64_t rc_xchg_at(uint64_t address, int size, uint64_t value) {
    if (!(address & (uint64_t)(size - 1))) {
        switch (size) {
        case 1: return __atomic_exchange_n((uint8_t *)address, (uint8_t)value, __ATOMIC_SEQ_CST);
        case 2: return __atomic_exchange_n((uint16_t *)address, (uint16_t)value, __ATOMIC_SEQ_CST);
        case 4: return __atomic_exchange_n((uint32_t *)address, (uint32_t)value, __ATOMIC_SEQ_CST);
        default: return __atomic_exchange_n((uint64_t *)address, value, __ATOMIC_SEQ_CST);
        }
    }
    uint64_t old = bb_load(address, size);
    while (!rc_cas_unaligned(address, size, old, value, &old)) {}
    return old;
}
static inline uint64_t rc_xchg(uint64_t address, int size, uint64_t value) {
    const uint64_t old = rc_xchg_at(address, size, value);
    rc_mark(address);
    return old;
}

/* SZP of a result into flags f (the interpreter's set_szp). */
static inline uint64_t rc_szp(uint64_t f, uint64_t r, int size) {
    r &= rc_mask(size);
    f &= ~(uint64_t)(F_ZF | F_SF | F_PF);
    if (!r) f |= F_ZF;
    if (r & (UINT64_C(1) << (size * 8 - 1))) f |= F_SF;
    if (!__builtin_parity((unsigned)(r & 0xff))) f |= F_PF;
    return f;
}

/* Flags after adc (sub = 0) or sbb (sub = 1) of a and b with carry giving r (the interpreter's). */
static inline uint64_t rc_carry_flags(uint64_t f, int sub, uint64_t a, uint64_t b, uint64_t carry, uint64_t r, int size) {
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    a &= m; b &= m; r &= m;
    f &= ~(uint64_t)F_ARITH;
    if (sub ? (carry ? a <= b : a < b) : (carry ? r <= a : r < a)) f |= F_CF;
    if (sub ? ((a ^ b) & (a ^ r) & sign) : ((a ^ r) & (b ^ r) & sign)) f |= F_OF;
    if ((a ^ b ^ r) & 0x10) f |= F_AF;
    return rc_szp(f, r, size);
}

/* Float to integer conversions (the interpreter's cvt_f2i32/64): out of range, the "integer
 * indefinite"; rounding from mxcsr unless truncating. */
static inline double rc_round_mxcsr(double x, uint32_t mxcsr) {
    switch ((mxcsr >> 13) & 3) {
    case 0: return __builtin_nearbyint(x);
    case 1: return __builtin_floor(x);
    case 2: return __builtin_ceil(x);
    default: return x;
    }
}
static inline int32_t rc_f2i32(double x, int truncate, uint32_t mxcsr) {
    if (x != x || x >= 2147483648.0 || x < -2147483648.0) return INT32_MIN;
    return (int32_t)(truncate ? x : rc_round_mxcsr(x, mxcsr));
}
static inline int64_t rc_f2i64(double x, int truncate, uint32_t mxcsr) {
    if (x != x || x >= 9223372036854775808.0 || x < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)(truncate ? x : rc_round_mxcsr(x, mxcsr));
}

/* Flags after shl/shr/sar of `a` by `count` (masked, non-zero) giving `r` (the interpreter's). */
static inline uint64_t rc_shift_flags(uint64_t f, int kind, uint64_t a, unsigned count, uint64_t r, int size) {
    const int bits = size * 8;
    const uint64_t sign = UINT64_C(1) << (bits - 1);
    int cf;
    f &= ~(uint64_t)(F_CF | F_OF);
    if (kind == 0) { /* shl */
        cf = count <= (unsigned)bits && ((a >> (bits - count)) & 1);
        if (((r & sign) != 0) != cf) f |= F_OF;
    } else if (kind == 1) { /* shr */
        cf = (int)((a >> (count - 1)) & 1);
        if (a & sign) f |= F_OF;
    } else { /* sar: a sign-extended */
        cf = (int)(((int64_t)a >> (count - 1)) & 1);
    }
    if (cf) f |= F_CF;
    return rc_szp(f, r, size);
}

/* Vector operands (the interpreter's vread/vwrite): memory loads and stores with x86 ordering;
 * a register destination gets `bytes`, VEX forms zeros above them. */
typedef uint64_t BbHalf __attribute__((vector_size(16)));
typedef volatile uint64_t BbV128 __attribute__((vector_size(16), aligned(1), may_alias));
static inline void rc_half_in(uint8_t *to, uint64_t address) { const BbHalf h = *(const BbV128 *)address; memcpy(to, &h, 16); }
static inline void rc_half_out(uint64_t address, const uint8_t *from) { BbHalf h; memcpy(&h, from, 16); *(BbV128 *)address = h; }
static inline BbVec rc_vld(uint64_t address, int size) {
    BbVec v;
    memset(&v, 0, sizeof(v));
    switch (size) {
    case 4: v.d[0] = *(const BbV32 *)address; break;
    case 8: v.q[0] = *(const BbV64 *)address; break;
    case 16: rc_half_in(v.b, address); break;
    case 32: rc_half_in(v.b, address); rc_half_in(v.b + 16, address + 16); break;
    default: for (int i = 0; i < size; ++i) v.b[i] = ((const volatile uint8_t *)address)[i];
    }
    bb_fence_load();
    return v;
}
static inline void rc_vst(uint64_t address, int size, BbVec v) {
    bb_fence_store();
    switch (size) {
    case 4: *(BbV32 *)address = v.d[0]; break;
    case 8: *(BbV64 *)address = v.q[0]; break;
    case 16: rc_half_out(address, v.b); break;
    case 32: rc_half_out(address, v.b); rc_half_out(address + 16, v.b + 16); break;
    default: for (int i = 0; i < size; ++i) ((volatile uint8_t *)address)[i] = v.b[i];
    }
    rc_mark(address);
}
static inline void rc_vset(BbVec *d, BbVec v, int bytes, int vex) {
    memcpy(d->b, v.b, (size_t)bytes);
    if (vex && bytes < 32) memset(d->b + bytes, 0, (size_t)(32 - bytes));
}
static inline BbVec rc_vgpr(uint64_t value) {
    BbVec v;
    memset(&v, 0, sizeof(v));
    v.q[0] = value;
    return v;
}

/* cmpps predicates (the interpreter's fcompare). */
static inline int rc_fcompare(double a, double b, int predicate) {
    const int unordered = a != a || b != b;
    int r;
    switch (predicate & 7) {
    case 0: r = !unordered && a == b; break;
    case 1: r = !unordered && a < b; break;
    case 2: r = !unordered && a <= b; break;
    case 3: r = unordered; break;
    case 4: r = unordered || a != b; break;
    case 5: r = unordered || !(a < b); break;
    case 6: r = unordered || !(a <= b); break;
    default: r = !unordered; break;
    }
    if (predicate & 8) {
        switch (predicate & 7) {
        case 0: r = unordered || a == b; break;
        case 1: r = unordered || !(a >= b); break;
        case 2: r = unordered || !(a > b); break;
        case 3: r = 0; break;
        case 4: r = !unordered && a != b; break;
        case 5: r = !unordered && a >= b; break;
        case 6: r = !unordered && a > b; break;
        default: r = 1; break;
        }
    }
    return r;
}

/* roundss/roundps (the interpreter's round_mode): the mode from imm, or mxcsr with imm bit 2. */
static inline double rc_round_mode(double x, int imm, uint32_t mxcsr) {
    switch ((imm & 4) ? (int)((mxcsr >> 13) & 3) : imm & 3) {
    case 0: return __builtin_nearbyint(x);
    case 1: return __builtin_floor(x);
    case 2: return __builtin_ceil(x);
    default: return __builtin_trunc(x);
    }
}

/* Saturations of the pack and saturating add/sub instructions (the interpreter's). */
static inline int16_t rc_sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint16_t rc_usat16(int32_t v) { return v > 65535 ? 65535 : v < 0 ? 0 : (uint16_t)v; }
static inline int8_t rc_sat8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static inline uint8_t rc_usat8(int32_t v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }

/* rdtsc: the guest's 1.6 GHz counter, as bbcpu_tsc computes it (interp.c). */
#if defined(__aarch64__)
static inline uint64_t rc_tsc(void) {
    static uint64_t num, den;
    if (!__atomic_load_n(&den, __ATOMIC_ACQUIRE)) {
        uint64_t hz;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
        uint64_t x = BBCPU_TSC_HZ, y = hz ? hz : 24000000;
        while (y) { const uint64_t r = x % y; x = y; y = r; }
        num = BBCPU_TSC_HZ / x;
        __atomic_store_n(&den, (hz ? hz : 24000000) / x, __ATOMIC_RELEASE);
    }
    uint64_t counter;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(counter));
    return counter * num / __atomic_load_n(&den, __ATOMIC_ACQUIRE);
}
#else
#include <time.h>
static inline uint64_t rc_tsc(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ((uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec) * 8 / 5;
}
#endif

/* comiss/ucomiss flags (the interpreter's comis). */
static inline uint64_t rc_comis(uint64_t f, double a, double b) {
    f &= ~(uint64_t)F_ARITH;
    if (a != a || b != b) f |= F_ZF | F_PF | F_CF;
    else if (a < b) f |= F_CF;
    else if (a == b) f |= F_ZF;
    return f;
}

static inline void rc_icall(const RcApi *rc, BbCpu *c, uint64_t rsp, uint64_t target, uint64_t next) {
    const uint64_t at = target - rc->image_base, slot = at >> 4 | at << 60;
    const uint32_t fn = slot < rc->start_count ? rc->starts[slot] : 0;
    if (!fn) { rc->call(c, target, next); return; }
    c->r[RSP] = rsp - 8;
    rc_sts(rsp - 8, 8, next);
    ((RcFn)(uintptr_t)fn)(c);
}

#ifdef __cplusplus
}
#endif
#endif
