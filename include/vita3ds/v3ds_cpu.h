/* SPDX-License-Identifier: MIT */
#ifndef VITA3DS_V3DS_CPU_H
#define VITA3DS_V3DS_CPU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 3DS Virtual Address Space constants (all user-mode VAs live in 0x00000000..0x1FFFFFFF = 512 MiB) */
#define V3DS_PAGE_SHIFT       12u
#define V3DS_PAGE_SIZE        (1u << V3DS_PAGE_SHIFT)
#define V3DS_PAGE_COUNT       (0x20000000u >> V3DS_PAGE_SHIFT) /* 131,072 entries = 512 KiB on 32-bit */

#define V3DS_VA_CODE          0x00100000u
#define V3DS_VA_HEAP          0x08000000u
#define V3DS_VA_STACK_TOP     0x10000000u
#define V3DS_VA_SHARED_MEM    0x10000000u
#define V3DS_VA_LINEAR        0x14000000u
#define V3DS_VA_VRAM          0x1F000000u
#define V3DS_VA_SHARED_PAGE   0x1FF80000u
#define V3DS_VA_TLS_BASE      0x1FF82000u

/* Physical address bases matching 3DS O3DS layout */
#define V3DS_PA_VRAM          0x18000000u
#define V3DS_PA_VRAM_SIZE     0x00600000u
#define V3DS_PA_LINEAR        0x30000000u

typedef struct V3dsCpu V3dsCpu;
typedef void (*V3dsFn)(V3dsCpu *cpu);

struct V3dsCpu {
    uint32_t r[16];
    uint8_t  nf;   /* Negative flag */
    uint8_t  zf;   /* Zero flag */
    uint8_t  cf;   /* Carry flag */
    uint8_t  vf;   /* Overflow flag */
    uint8_t  qf;   /* Saturation flag */
    uint8_t  pad[3];
    union {
        float    s[32];
        double   d[16];
        uint32_t u32[32];
        uint64_t u64[16];
    } vfp;
    uint32_t fpscr;
    uint32_t tls_va;
    uint32_t tid;
    uint32_t excl_va;
    uint32_t excl_val;
    bool     running;
};

/* Global branchless page-offset table: host_ptr = g_v3ds_page_off[(va >> 12) & 0x1FFFF] + va */
extern uintptr_t g_v3ds_page_off[V3DS_PAGE_COUNT];

/* Global O(1) indirect call dispatch table */
extern V3dsFn   *g_v3ds_fn_table;
extern uint32_t  g_v3ds_text_base;
extern uint32_t  g_v3ds_text_size;

/* Optional fallback callback when an indirect call targets an unmapped address */
void v3ds_dispatch_indirect(V3dsCpu *cpu, uint32_t target_va);
void v3ds_svc_call(V3dsCpu *cpu, uint32_t svc_num);

/* Fast inline memory accessors (3 ARMv7 instructions, zero branches, zero endian swap) */
static inline void *v3ds_va_to_host(uint32_t va) {
    uintptr_t off = g_v3ds_page_off[(va >> V3DS_PAGE_SHIFT) & (V3DS_PAGE_COUNT - 1u)];
    return (void *)(off + (uintptr_t)va);
}

static inline uint8_t v3ds_ld8(uint32_t va) {
    return *(const uint8_t *)v3ds_va_to_host(va);
}
static inline int8_t v3ds_lds8(uint32_t va) {
    return *(const int8_t *)v3ds_va_to_host(va);
}
static inline uint16_t v3ds_ld16(uint32_t va) {
    uint16_t v;
    memcpy(&v, v3ds_va_to_host(va), 2u);
    return v;
}
static inline int16_t v3ds_lds16(uint32_t va) {
    int16_t v;
    memcpy(&v, v3ds_va_to_host(va), 2u);
    return v;
}
static inline uint32_t v3ds_ld32(uint32_t va) {
    uint32_t v;
    memcpy(&v, v3ds_va_to_host(va), 4u);
    return v;
}
static inline uint64_t v3ds_ld64(uint32_t va) {
    uint64_t v;
    memcpy(&v, v3ds_va_to_host(va), 8u);
    return v;
}
static inline void v3ds_st8(uint32_t va, uint8_t v) {
    *(uint8_t *)v3ds_va_to_host(va) = v;
}
static inline void v3ds_st16(uint32_t va, uint16_t v) {
    memcpy(v3ds_va_to_host(va), &v, 2u);
}
static inline void v3ds_st32(uint32_t va, uint32_t v) {
    memcpy(v3ds_va_to_host(va), &v, 4u);
}
static inline void v3ds_st64(uint32_t va, uint64_t v) {
    memcpy(v3ds_va_to_host(va), &v, 8u);
}

/* True atomic ARMv6K/ARMv7 LDREX / STREX primitives for multithreaded locks & queues */
static inline uint32_t v3ds_ldrex32(V3dsCpu *c, uint32_t va) {
    uint32_t v = __atomic_load_n((const uint32_t *)v3ds_va_to_host(va), __ATOMIC_SEQ_CST);
    c->excl_va = va;
    c->excl_val = v;
    return v;
}
static inline uint32_t v3ds_strex32(V3dsCpu *c, uint32_t va, uint32_t val) {
    if (c->excl_va != va) return 1u;
    uint32_t expected = c->excl_val;
    bool ok = __atomic_compare_exchange_n((uint32_t *)v3ds_va_to_host(va), &expected, val,
                                          false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    c->excl_va = 0u;
    return ok ? 0u : 1u;
}
static inline uint32_t v3ds_ldrex16(V3dsCpu *c, uint32_t va) {
    uint16_t v = __atomic_load_n((const uint16_t *)v3ds_va_to_host(va), __ATOMIC_SEQ_CST);
    c->excl_va = va;
    c->excl_val = v;
    return v;
}
static inline uint32_t v3ds_strex16(V3dsCpu *c, uint32_t va, uint16_t val) {
    if (c->excl_va != va) return 1u;
    uint16_t expected = (uint16_t)c->excl_val;
    bool ok = __atomic_compare_exchange_n((uint16_t *)v3ds_va_to_host(va), &expected, val,
                                          false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    c->excl_va = 0u;
    return ok ? 0u : 1u;
}
static inline uint32_t v3ds_ldrex8(V3dsCpu *c, uint32_t va) {
    uint8_t v = __atomic_load_n((const uint8_t *)v3ds_va_to_host(va), __ATOMIC_SEQ_CST);
    c->excl_va = va;
    c->excl_val = v;
    return v;
}
static inline uint32_t v3ds_strex8(V3dsCpu *c, uint32_t va, uint8_t val) {
    if (c->excl_va != va) return 1u;
    uint8_t expected = (uint8_t)c->excl_val;
    bool ok = __atomic_compare_exchange_n((uint8_t *)v3ds_va_to_host(va), &expected, val,
                                          false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    c->excl_va = 0u;
    return ok ? 0u : 1u;
}

/* Fast O(1) indirect call helper */
static inline void v3ds_call_indirect(V3dsCpu *cpu, uint32_t target_va) {
    uint32_t va = target_va & ~3u;
    uint32_t off = va - g_v3ds_text_base;
    if (__builtin_expect(off < g_v3ds_text_size && g_v3ds_fn_table != NULL, 1)) {
        V3dsFn fn = g_v3ds_fn_table[off >> 2];
        if (__builtin_expect(fn != NULL, 1)) {
            fn(cpu);
            return;
        }
    }
    v3ds_dispatch_indirect(cpu, va);
}

/* ARM condition code evaluator */
static inline bool v3ds_cond(const V3dsCpu *c, uint32_t cond) {
    switch (cond) {
    case 0x0: return c->zf != 0;
    case 0x1: return c->zf == 0;
    case 0x2: return c->cf != 0;
    case 0x3: return c->cf == 0;
    case 0x4: return c->nf != 0;
    case 0x5: return c->nf == 0;
    case 0x6: return c->vf != 0;
    case 0x7: return c->vf == 0;
    case 0x8: return c->cf != 0 && c->zf == 0;
    case 0x9: return c->cf == 0 || c->zf != 0;
    case 0xA: return c->nf == c->vf;
    case 0xB: return c->nf != c->vf;
    case 0xC: return c->zf == 0 && (c->nf == c->vf);
    case 0xD: return c->zf != 0 || (c->nf != c->vf);
    default:  return true;
    }
}

/* ARM APSR/CPSR helpers */
static inline void v3ds_set_nz(V3dsCpu *c, uint32_t res) {
    c->nf = (uint8_t)(res >> 31);
    c->zf = (uint8_t)(res == 0u);
}

static inline uint32_t v3ds_add_flags(V3dsCpu *c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t sum = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t res = (uint32_t)sum;
    c->nf = (uint8_t)(res >> 31);
    c->zf = (uint8_t)(res == 0u);
    c->cf = (uint8_t)(sum >> 32);
    c->vf = (uint8_t)((~(a ^ b) & (a ^ res)) >> 31);
    return res;
}

static inline uint32_t v3ds_sub_flags(V3dsCpu *c, uint32_t a, uint32_t b, uint32_t cin) {
    /* ARM SUB/SBC computes a + ~b + cin */
    return v3ds_add_flags(c, a, ~b, cin);
}

static inline uint32_t v3ds_ror32(uint32_t v, uint32_t n) {
    n &= 31u;
    return n ? ((v >> n) | (v << (32u - n))) : v;
}

static inline uint32_t v3ds_shift_imm(uint32_t val, uint32_t stype, uint32_t imm5,
                                      uint8_t c_in, uint8_t *c_out) {
    switch (stype) {
    case 0: /* LSL */
        if (imm5 == 0u) { *c_out = c_in; return val; }
        *c_out = (uint8_t)((val >> (32u - imm5)) & 1u);
        return val << imm5;
    case 1: /* LSR */
        if (imm5 == 0u) { *c_out = (uint8_t)(val >> 31); return 0u; }
        *c_out = (uint8_t)((val >> (imm5 - 1u)) & 1u);
        return val >> imm5;
    case 2: /* ASR */
        if (imm5 == 0u) { *c_out = (uint8_t)(val >> 31); return ((int32_t)val < 0) ? 0xFFFFFFFFu : 0u; }
        *c_out = (uint8_t)((val >> (imm5 - 1u)) & 1u);
        return (uint32_t)((int32_t)val >> imm5);
    case 3: /* ROR / RRX */
        if (imm5 == 0u) { /* RRX */
            *c_out = (uint8_t)(val & 1u);
            return ((uint32_t)c_in << 31) | (val >> 1);
        }
        *c_out = (uint8_t)((val >> (imm5 - 1u)) & 1u);
        return v3ds_ror32(val, imm5);
    default:
        *c_out = c_in;
        return val;
    }
}

static inline uint32_t v3ds_shift_reg(uint32_t val, uint32_t stype, uint32_t sreg,
                                      uint8_t c_in, uint8_t *c_out) {
    uint32_t s = sreg & 0xFFu;
    if (s == 0u) { *c_out = c_in; return val; }
    switch (stype) {
    case 0: /* LSL */
        if (s < 32u) { *c_out = (uint8_t)((val >> (32u - s)) & 1u); return val << s; }
        if (s == 32u) { *c_out = (uint8_t)(val & 1u); return 0u; }
        *c_out = 0u; return 0u;
    case 1: /* LSR */
        if (s < 32u) { *c_out = (uint8_t)((val >> (s - 1u)) & 1u); return val >> s; }
        if (s == 32u) { *c_out = (uint8_t)(val >> 31); return 0u; }
        *c_out = 0u; return 0u;
    case 2: /* ASR */
        if (s < 32u) { *c_out = (uint8_t)((val >> (s - 1u)) & 1u); return (uint32_t)((int32_t)val >> s); }
        *c_out = (uint8_t)(val >> 31);
        return ((int32_t)val < 0) ? 0xFFFFFFFFu : 0u;
    case 3: /* ROR */ {
        uint32_t m = s & 31u;
        if (m == 0u) { *c_out = (uint8_t)(val >> 31); return val; }
        *c_out = (uint8_t)((val >> (m - 1u)) & 1u);
        return v3ds_ror32(val, m);
    }
    default:
        *c_out = c_in;
        return val;
    }
}

static inline uint32_t v3ds_get_cpsr(const V3dsCpu *c) {
    return ((uint32_t)c->nf << 31) | ((uint32_t)c->zf << 30) |
           ((uint32_t)c->cf << 29) | ((uint32_t)c->vf << 28) |
           ((uint32_t)c->qf << 27) | 0x10u; /* USR mode */
}

static inline void v3ds_set_cpsr_nzcvq(V3dsCpu *c, uint32_t v) {
    c->nf = (uint8_t)((v >> 31) & 1u);
    c->zf = (uint8_t)((v >> 30) & 1u);
    c->cf = (uint8_t)((v >> 29) & 1u);
    c->vf = (uint8_t)((v >> 28) & 1u);
    c->qf = (uint8_t)((v >> 27) & 1u);
}

static inline uint32_t v3ds_clz32(uint32_t v) {
    return v ? (uint32_t)__builtin_clz(v) : 32u;
}

static inline int32_t v3ds_ssat(int32_t v, int bits, uint8_t *qf) {
    int32_t maxv = (1 << (bits - 1)) - 1;
    int32_t minv = -(1 << (bits - 1));
    if (v > maxv) { *qf = 1; return maxv; }
    if (v < minv) { *qf = 1; return minv; }
    return v;
}

static inline uint32_t v3ds_usat(int32_t v, int bits, uint8_t *qf) {
    int32_t maxv = (bits >= 31) ? 0x7FFFFFFF : ((1 << bits) - 1);
    if (v > maxv) { *qf = 1; return (uint32_t)maxv; }
    if (v < 0)    { *qf = 1; return 0u; }
    return (uint32_t)v;
}

static inline void v3ds_vfp_cmp_f32(V3dsCpu *c, float a, float b) {
    uint32_t flags;
    if (isnan(a) || isnan(b)) flags = 0x30000000u; /* C=1, V=1 */
    else if (a == b)          flags = 0x60000000u; /* Z=1, C=1 */
    else if (a < b)           flags = 0x80000000u; /* N=1 */
    else                      flags = 0x20000000u; /* C=1 */
    c->fpscr = (c->fpscr & 0x0FFFFFFFu) | flags;
}

static inline void v3ds_vfp_cmp_f64(V3dsCpu *c, double a, double b) {
    uint32_t flags;
    if (isnan(a) || isnan(b)) flags = 0x30000000u;
    else if (a == b)          flags = 0x60000000u;
    else if (a < b)           flags = 0x80000000u;
    else                      flags = 0x20000000u;
    c->fpscr = (c->fpscr & 0x0FFFFFFFu) | flags;
}

/* ARMv6 Parallel Add/Sub (S/Q/SH/U/UQ/UH x ADD16/ASX/SAX/SUB16/ADD8/SUB8) */
static inline uint32_t v3ds_paddsub(uint32_t rn, uint32_t rm, uint32_t prefix, uint32_t op) {
    bool is_u   = (prefix >= 5u);
    bool is_sat = (prefix == 2u || prefix == 6u);
    bool is_hlv = (prefix == 3u || prefix == 7u);
    if (op == 4u || op == 7u) { /* ADD8 / SUB8 */
        uint32_t res = 0u;
        bool is_sub = (op == 7u);
        for (int i = 0; i < 4; ++i) {
            int32_t a = is_u ? (int32_t)((rn >> (i * 8)) & 0xFFu) : (int32_t)(int8_t)((rn >> (i * 8)) & 0xFFu);
            int32_t b = is_u ? (int32_t)((rm >> (i * 8)) & 0xFFu) : (int32_t)(int8_t)((rm >> (i * 8)) & 0xFFu);
            int32_t v = is_sub ? (a - b) : (a + b);
            if (is_hlv) v >>= 1;
            else if (is_sat) {
                int32_t lo = is_u ? 0 : -128, hi = is_u ? 255 : 127;
                if (v < lo) v = lo; else if (v > hi) v = hi;
            }
            res |= ((uint32_t)(v & 0xFF) << (i * 8));
        }
        return res;
    }
    /* 16-bit lanes: ADD16(0), ASX(1), SAX(2), SUB16(3) */
    int32_t a0 = is_u ? (int32_t)(rn & 0xFFFFu) : (int32_t)(int16_t)(rn & 0xFFFFu);
    int32_t a1 = is_u ? (int32_t)(rn >> 16)     : (int32_t)(int16_t)(rn >> 16);
    int32_t b0 = is_u ? (int32_t)(rm & 0xFFFFu) : (int32_t)(int16_t)(rm & 0xFFFFu);
    int32_t b1 = is_u ? (int32_t)(rm >> 16)     : (int32_t)(int16_t)(rm >> 16);
    int32_t v0, v1;
    if (op == 0u)      { v0 = a0 + b0; v1 = a1 + b1; }
    else if (op == 1u) { v0 = a0 - b1; v1 = a1 + b0; }
    else if (op == 2u) { v0 = a0 + b1; v1 = a1 - b0; }
    else               { v0 = a0 - b0; v1 = a1 - b1; }
    if (is_hlv) { v0 >>= 1; v1 >>= 1; }
    else if (is_sat) {
        int32_t lo = is_u ? 0 : -32768, hi = is_u ? 65535 : 32767;
        if (v0 < lo) v0 = lo; else if (v0 > hi) v0 = hi;
        if (v1 < lo) v1 = lo; else if (v1 > hi) v1 = hi;
    }
    return ((uint32_t)(v0 & 0xFFFF)) | ((uint32_t)(v1 & 0xFFFF) << 16);
}

#ifdef __cplusplus
}
#endif

#endif /* VITA3DS_V3DS_CPU_H */
