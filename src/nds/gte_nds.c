#include <stdint.h>
#include <string.h>

#ifdef __NDS__
#include "nds_sdk.h"
#else
#ifndef DTCM_BSS
#define DTCM_BSS
#endif
#ifndef ITCM_CODE
#define ITCM_CODE
#endif
#endif

#include "gte_state.h"

/* Place the GTE register file and scratch state in ARM9 DTCM (zero wait-state). */
DTCM_BSS PcGte pc_gte;

#define DATA pc_gte.data
#define CTRL pc_gte.ctrl
extern unsigned int nds_gte_cgen;

enum {
    R_VXY0 = 0, R_VZ0 = 1, R_VZ1 = 3, R_VZ2 = 5, R_RGBC = 6, R_OTZ = 7, R_IR0 = 8, R_IR1 = 9, R_IR2 = 10, R_IR3 = 11,
    R_SXY0 = 12, R_SXY1 = 13, R_SXY2 = 14, R_SXYP = 15,
    R_SZ0 = 16, R_SZ1 = 17, R_SZ2 = 18, R_SZ3 = 19, R_RGB0 = 20, R_RGB1 = 21, R_RGB2 = 22, R_RES1 = 23,
    R_MAC0 = 24, R_MAC1 = 25, R_IRGB = 28, R_ORGB = 29, R_LZCS = 30, R_LZCR = 31
};

enum {
    C_RT = 0, C_TR = 5, C_LLM = 8, C_BK = 13, C_LCM = 16, C_FC = 21, C_OFX = 24, C_OFY = 25, C_H = 26, C_DQA = 27,
    C_DQB = 28, C_ZSF3 = 29, C_ZSF4 = 30, C_FLAG = 31
};

#define SIGN_BIT      (1u << 31)
#define FLAG_ERROR_MASK 0x7F87E000u
#define FLAG_WRITE_MASK 0x7FFFF000u
#define FLAG_IR0      (1u << 12)
#define FLAG_SY2      (1u << 13)
#define FLAG_SX2      (1u << 14)
#define FLAG_MAC0_NEG (1u << 15)
#define FLAG_MAC0_POS (1u << 16)
#define FLAG_DIV      (1u << 17)
#define FLAG_SZ3_OTZ  (1u << 18)

DTCM_BSS static uint32_t flag;
DTCM_BSS static unsigned sf_shift;
DTCM_BSS static unsigned lm_bit;
DTCM_BSS static uint32_t rtpt_count;
/* telemetry: GTE commands by opcode and register transfers since boot */
DTCM_BSS uint32_t nds_gte_ops[64];
DTCM_BSS uint32_t nds_gte_xfers;

/* Compact Z-depth hint hash table (128 slots = 1024 bytes in DTCM) recording recent
 * GTE projected (sx, sy) -> sz3 values for hardware 3D depth precision in gpu_nds.c. */
#define Z_HINT_SLOTS 128u
typedef struct {
    int16_t sx;
    int16_t sy;
    uint16_t sz;
    uint16_t gen;
} NdsZHint;

DTCM_BSS static NdsZHint z_hints[Z_HINT_SLOTS];
DTCM_BSS static uint16_t z_hint_gen;
/* recording costs a hash per vertex and only the self-tests read it: on from nds_gte_reset_hints until nds_gte_hints_off */
DTCM_BSS static int z_hints_on;

static inline unsigned z_hash(int16_t sx, int16_t sy) {
    uint32_t k = ((uint32_t)(uint16_t)sx * 2654435761u) ^ ((uint32_t)(uint16_t)sy * 2246822519u);
    return (k >> 25) & (Z_HINT_SLOTS - 1u);
}

static inline void record_z_hint(int16_t sx, int16_t sy, uint16_t sz) {
    unsigned idx = z_hash(sx, sy);
    if (z_hint_gen == 0u) {
        z_hint_gen = 1u;
    }
    z_hints[idx].sx = sx;
    z_hints[idx].sy = sy;
    z_hints[idx].sz = sz;
    z_hints[idx].gen = z_hint_gen;
}

uint16_t nds_gte_lookup_z(int16_t sx, int16_t sy, int *found) {
    unsigned idx = z_hash(sx, sy);
    const NdsZHint *h = &z_hints[idx];
    if (z_hint_gen != 0u && h->gen == z_hint_gen && h->sx == sx && h->sy == sy) {
        if (found) *found = 1;
        return h->sz;
    }
    if (found) *found = 0;
    return 0;
}

void nds_gte_hints_off(void) {
    z_hints_on = 0;
}

void nds_gte_reset_hints(void) {
    z_hints_on = 1;
    if (++z_hint_gen == 0u) {
        memset(z_hints, 0, sizeof(z_hints));
        z_hint_gen = 1u;
    }
}

static inline int16_t lo16(uint32_t w) { return (int16_t)(uint16_t)(w & 0xFFFFu); }
static inline int16_t hi16(uint32_t w) { return (int16_t)(uint16_t)(w >> 16); }
static inline uint32_t sext16(uint32_t w) { return (uint32_t)(int32_t)lo16(w); }
static inline int64_t wrap44(int64_t v) { return (int64_t)((uint64_t)v << 20) >> 20; }
static inline int64_t clamp64(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int64_t trunc32(int64_t v) { return (int32_t)(uint32_t)(uint64_t)v; }

static void check_mac(int i, int64_t total) {
    if (total > (int64_t)0x7FFFFFFFFFF) {
        flag |= 1u << (31 - i);
    } else if (total < -(int64_t)0x80000000000) {
        flag |= 1u << (28 - i);
    }
}

static int64_t acc44(int i, int64_t v) {
    check_mac(i, v);
    return wrap44(v);
}

static void check_mac0(int64_t total) {
    if (total > INT32_MAX) {
        flag |= FLAG_MAC0_POS;
    } else if (total < INT32_MIN) {
        flag |= FLAG_MAC0_NEG;
    }
}

static int64_t ir_sat(int i, int64_t v, unsigned lm) {
    int64_t lo = lm ? 0 : -0x8000;
    if (v < lo || v > 0x7FFF) {
        flag |= 1u << (25 - i);
    }
    return clamp64(v, lo, 0x7FFF);
}

static int64_t mac0_of(int64_t total) {
    check_mac0(total);
    return total;
}

static int64_t shifted(int64_t total) {
    return trunc32(wrap44(total) >> sf_shift);
}

static int64_t shift_mac(int i, int64_t total) {
    check_mac(i, total);
    return shifted(total);
}

static inline void store_mac(int i, int64_t v) { DATA[R_MAC0 + i] = (uint32_t)(uint64_t)v; }
static inline void store_ir(int i, int64_t v) { DATA[R_IR0 + i] = (uint32_t)(int32_t)ir_sat(i, v, lm_bit); }

static int64_t mac_ir(int i, int64_t total) {
    int64_t v = shift_mac(i, total);
    store_mac(i, v);
    store_ir(i, v);
    return v;
}

static void push_color(const int64_t v[3]) {
    uint32_t c[3];
    for (int ch = 0; ch < 3; ch++) {
        int64_t q = v[ch] >> 4;
        if (q < 0 || q > 0xFF) {
            flag |= 1u << (21 - ch);
        }
        c[ch] = (uint32_t)clamp64(q, 0, 0xFF);
    }
    DATA[R_RGB0] = DATA[R_RGB1];
    DATA[R_RGB1] = DATA[R_RGB2];
    DATA[R_RGB2] = (DATA[R_RGBC] & (0xFFu << 24)) | (c[2] << 16) | (c[1] << 8) | c[0];
}

static inline int ir_val(int i) { return (int16_t)DATA[R_IR0 + i]; }
static inline int32_t ctrl_s32(int n) { return (int32_t)CTRL[n]; }

static inline int mat_elem(unsigned base, unsigned r, unsigned c) {
    unsigned k = r * 3 + c;
    uint32_t w = CTRL[base + k / 2];
    return (k & 1) ? hi16(w) : lo16(w);
}

static uint32_t orgb(void) {
    uint32_t out = 0;
    for (int i = 0; i < 3; i++) {
        int32_t q = ir_val(1 + i) >> 7;
        out |= (uint32_t)clamp64(q, 0, 0x1F) << (5 * i);
    }
    return out;
}

static uint32_t lzcr_of(uint32_t s) {
    uint32_t v = (s & SIGN_BIT) ? ~s : s;
    return v == 0 ? 32u : (uint32_t)__builtin_clz(v);
}

static uint32_t flag_canonical(uint32_t v) {
    v &= FLAG_WRITE_MASK;
    return (v & FLAG_ERROR_MASK) ? v | SIGN_BIT : v;
}

void pc_gte_reset(void) {
    memset(&pc_gte, 0, sizeof(pc_gte));
    nds_gte_cgen++;
    nds_gte_reset_hints();
}

uint32_t pc_gte_mfc2(uint32_t n) {
    nds_gte_xfers++;
    switch (n & 31u) {
    case R_SXYP: return DATA[R_SXY2];
    case R_IRGB:
    case R_ORGB: return orgb();
    default: return DATA[n & 31u];
    }
}

void pc_gte_mtc2(uint32_t n, uint32_t v) {
    nds_gte_xfers++;
    n &= 31u;
    switch (n) {
    case R_VZ0: case R_VZ1: case R_VZ2:
    case R_IR0: case R_IR1: case R_IR2: case R_IR3:
        DATA[n] = sext16(v);
        break;
    case R_OTZ:
    case R_SZ0: case R_SZ1: case R_SZ2: case R_SZ3:
        DATA[n] = v & 0xFFFFu;
        break;
    case R_LZCS:
        DATA[R_LZCS] = v;
        DATA[R_LZCR] = lzcr_of(v);
        break;
    case R_SXYP:
        DATA[R_SXY0] = DATA[R_SXY1];
        DATA[R_SXY1] = DATA[R_SXY2];
        DATA[R_SXY2] = v;
        break;
    case R_IRGB:
        for (int i = 0; i < 3; i++) {
            DATA[R_IR1 + i] = ((v >> (5 * i)) & 0x1Fu) * 0x80u;
        }
        break;
    case R_ORGB: case R_LZCR:
        break;
    default:
        DATA[n] = v;
        break;
    }
}

uint32_t pc_gte_cfc2(uint32_t n) { return CTRL[n & 31u]; }

unsigned int nds_gte_cgen;

void pc_gte_ctc2(uint32_t n, uint32_t v) {
    n &= 31u;
    if (n != C_FLAG) nds_gte_cgen++;
    switch (n) {
    case 4: case 12: case 20:
    case C_H: case C_DQA: case C_ZSF3: case C_ZSF4:
        CTRL[n] = sext16(v);
        break;
    case C_FLAG:
        CTRL[n] = flag_canonical(v);
        break;
    default:
        CTRL[n] = v;
        break;
    }
}

void pc_gte_lwc2(uint32_t n, const void *addr) {
    nds_gte_xfers++;
    if (((uintptr_t)addr & 3u) == 0u) {
        pc_gte_mtc2(n, *(const uint32_t *)addr);
        return;
    }
    const unsigned char *b = (const unsigned char *)addr;
    uint32_t value = (uint32_t)b[0] | ((uint32_t)b[1] << 8);

    switch (n & 31u) {
    case R_VZ0: case R_VZ1: case R_VZ2:
    case R_IR0: case R_IR1: case R_IR2: case R_IR3:
    case R_OTZ: case R_SZ0: case R_SZ1: case R_SZ2: case R_SZ3:
        break;
    default:
        value |= ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        break;
    }
    pc_gte_mtc2(n, value);
}

void pc_gte_swc2(uint32_t n, void *addr) {
    nds_gte_xfers++;
    uint32_t v = pc_gte_mfc2(n);
    if (((uintptr_t)addr & 3u) == 0u) {
        *(uint32_t *)addr = v;
        return;
    }
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    memcpy(addr, b, 4);
}

void pc_gte_get_regs(uint32_t out[64]) {
    for (uint32_t n = 0; n < 32; n++) {
        out[n] = pc_gte_mfc2(n);
        out[32 + n] = pc_gte_cfc2(n);
    }
}

void pc_gte_set_regs(const uint32_t in[64]) {
    for (uint32_t n = 0; n < 32; n++) {
        if (n != R_SXYP && n != R_IRGB && n != R_ORGB && n != R_LZCR) {
            pc_gte_mtc2(n, in[n]);
        }
        pc_gte_ctc2(n, in[32 + n]);
    }
}

DTCM_BSS static uint8_t unr_table[257];
DTCM_BSS static int unr_ready;

const uint8_t *pc_gte_unr_table(void) {
    if (!unr_ready) {
        for (int i = 0; i <= 0x100; i++) {
            int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
            unr_table[i] = (uint8_t)(v < 0 ? 0 : v);
        }
        unr_ready = 1;
    }
    return unr_table;
}

ITCM_CODE uint32_t pc_gte_divide(uint32_t h, uint32_t sz3, int *overflow) {
    const uint8_t *unr = pc_gte_unr_table();
    if (h >= sz3 * 2u) {
        *overflow = 1;
        return 0x1FFFFu;
    }
    *overflow = 0;
    unsigned z = (unsigned)__builtin_clz(sz3) - 16u;
    uint64_t n = (uint64_t)h << z;
    uint32_t d = sz3 << z;
    uint32_t u = unr[(d - 0x7FC0u) >> 7] + 0x101u;
    d = (0x2000080u - d * u) >> 8;
    d = (0x0000080u + d * u) >> 8;
    n = (n * d + 0x8000u) >> 16;
    return n > 0x1FFFFu ? 0x1FFFFu : (uint32_t)n;
}

static int sel_matrix(unsigned mx, unsigned r, unsigned c) {
    static const unsigned base[3] = {C_RT, C_LLM, C_LCM};
    if (mx < 3) {
        return mat_elem(base[mx], r, c);
    }
    int red = (int)(DATA[R_RGBC] & 0xFFu) * 0x10;
    if (r == 0) {
        return c == 0 ? -red : (c == 1 ? red : ir_val(0));
    }
    return r == 1 ? mat_elem(C_RT, 0, 2) : mat_elem(C_RT, 1, 1);
}

ITCM_CODE static void mvmva_core(unsigned mx, unsigned v, unsigned cv, int64_t out[3]) {
    int64_t vec[3];
    /* Fast path for the real matrices (RT, LLM, LCM) with the TR or BK vector or none and |vector| < 2^30: the 44-bit
     * accumulator can neither overflow nor wrap (|t*4096| < 2^42, three s16*s16 products < 2^32), so the per-step
     * checks of the general path are the identity; only the IR saturation flags remain (store_ir). */
    if (mx < 3u && cv != 2u) {
        static const unsigned mbase[3] = {C_RT, C_LLM, C_LCM};
        int32_t t0 = 0, t1 = 0, t2 = 0;
        int ok = 1;
        if (cv < 2u) {
            unsigned tb = cv == 0u ? C_TR : C_BK;
            t0 = (int32_t)CTRL[tb]; t1 = (int32_t)CTRL[tb + 1]; t2 = (int32_t)CTRL[tb + 2];
            ok = (uint32_t)t0 + 0x40000000u < 0x80000000u && (uint32_t)t1 + 0x40000000u < 0x80000000u &&
                 (uint32_t)t2 + 0x40000000u < 0x80000000u;
        }
        if (ok) {
            int32_t vx, vy, vz;
            const unsigned b = mbase[mx];
            const uint32_t m0 = CTRL[b], m1 = CTRL[b + 1], m2 = CTRL[b + 2], m3 = CTRL[b + 3], m4 = CTRL[b + 4];
            const unsigned sh = sf_shift;
            int64_t a[3];
            if (v < 3) {
                vx = lo16(DATA[2 * v]); vy = hi16(DATA[2 * v]); vz = (int16_t)DATA[2 * v + 1];
            } else {
                vx = ir_val(1); vy = ir_val(2); vz = ir_val(3);
            }
            a[0] = ((int64_t)t0 << 12) + (int64_t)(lo16(m0) * vx) + (int64_t)(hi16(m0) * vy) + (int64_t)(lo16(m1) * vz);
            a[1] = ((int64_t)t1 << 12) + (int64_t)(hi16(m1) * vx) + (int64_t)(lo16(m2) * vy) + (int64_t)(hi16(m2) * vz);
            a[2] = ((int64_t)t2 << 12) + (int64_t)(lo16(m3) * vx) + (int64_t)(hi16(m3) * vy) + (int64_t)(lo16(m4) * vz);
            for (int i = 0; i < 3; i++) {
                int64_t q = (int32_t)(uint32_t)(uint64_t)(a[i] >> sh);
                store_mac(i + 1, q);
                store_ir(i + 1, q);
                out[i] = q;
            }
            return;
        }
    }
    if (v < 3) {
        vec[0] = lo16(DATA[2 * v]);
        vec[1] = hi16(DATA[2 * v]);
        vec[2] = (int16_t)DATA[2 * v + 1];
    } else {
        vec[0] = ir_val(1);
        vec[1] = ir_val(2);
        vec[2] = ir_val(3);
    }
    for (unsigned r = 0; r < 3; r++) {
        int64_t p[3], t = 0;
        for (unsigned c = 0; c < 3; c++) {
            p[c] = (int64_t)sel_matrix(mx, r, c) * vec[c];
        }
        if (cv < 3) {
            t = (int64_t)ctrl_s32((int)((cv == 0 ? C_TR : (cv == 1 ? C_BK : C_FC)) + r)) * 4096;
        }
        int64_t sum = acc44((int)r + 1, t);
        if (cv == 2) {
            int64_t s1 = acc44((int)r + 1, sum + p[0]);
            (void)ir_sat((int)r + 1, shifted(s1), 0);
            int64_t s2 = acc44((int)r + 1, p[1]);
            s2 = acc44((int)r + 1, s2 + p[2]);
            out[r] = mac_ir((int)r + 1, s2);
        } else {
            for (unsigned c = 0; c < 3; c++) {
                sum = acc44((int)r + 1, sum + p[c]);
            }
            out[r] = mac_ir((int)r + 1, sum);
        }
    }
}

static void interpolate(int64_t mac[3]) {
    for (int i = 0; i < 3; i++) {
        int64_t diff = (int64_t)ctrl_s32(C_FC + i) * 4096 - mac[i];
        int64_t ir = ir_sat(i + 1, shift_mac(i + 1, diff), 0);
        mac[i] = acc44(i + 1, ir * ir_val(0) + mac[i]);
    }
}

static void finish_color(const int64_t mac[3]) {
    int64_t v[3];
    for (int i = 0; i < 3; i++) {
        v[i] = shift_mac(i + 1, mac[i]);
        store_mac(i + 1, v[i]);
    }
    push_color(v);
    for (int i = 0; i < 3; i++) {
        store_ir(i + 1, v[i]);
    }
}

static void rgb_times_ir(int64_t mac[3]) {
    uint32_t rgbc = DATA[R_RGBC];
    for (int i = 0; i < 3; i++) {
        mac[i] = (int64_t)((rgbc >> (8 * i)) & 0xFFu) * ir_val(1 + i) * 16;
    }
}

static inline void push_sz(uint32_t sz) {
    DATA[R_SZ0] = DATA[R_SZ1];
    DATA[R_SZ1] = DATA[R_SZ2];
    DATA[R_SZ2] = DATA[R_SZ3];
    DATA[R_SZ3] = sz;
}

/* Fast RTPS: with |TR| < 2^30 the 44-bit accumulator can neither overflow nor wrap at any partial sum
 * (|TR*4096| < 2^42, |three products| < 2^32), so every acc44/check_mac step is the identity. Returns 0 when
 * the slow, fully checked path has to run. */
ITCM_CODE static int rtps_fast(unsigned vi, int64_t m[3], int64_t t44[3]) {
    const int32_t tx = (int32_t)CTRL[C_TR], ty = (int32_t)CTRL[C_TR + 1], tz = (int32_t)CTRL[C_TR + 2];
    if ((uint32_t)tx + 0x40000000u >= 0x80000000u || (uint32_t)ty + 0x40000000u >= 0x80000000u ||
        (uint32_t)tz + 0x40000000u >= 0x80000000u) {
        return 0;
    }
    const int32_t vx = lo16(DATA[2 * vi]), vy = hi16(DATA[2 * vi]), vz = (int16_t)DATA[2 * vi + 1];
    const uint32_t r0 = CTRL[0], r1 = CTRL[1], r2 = CTRL[2], r3 = CTRL[3], r4 = CTRL[4];
    const unsigned sh = sf_shift;
    int64_t a;
    a = ((int64_t)tx << 12) + (int64_t)(lo16(r0) * vx) + (int64_t)(hi16(r0) * vy) + (int64_t)(lo16(r1) * vz);
    t44[0] = a; m[0] = (int32_t)(uint32_t)(uint64_t)(a >> sh);
    a = ((int64_t)ty << 12) + (int64_t)(hi16(r1) * vx) + (int64_t)(lo16(r2) * vy) + (int64_t)(hi16(r2) * vz);
    t44[1] = a; m[1] = (int32_t)(uint32_t)(uint64_t)(a >> sh);
    a = ((int64_t)tz << 12) + (int64_t)(lo16(r3) * vx) + (int64_t)(hi16(r3) * vy) + (int64_t)(lo16(r4) * vz);
    t44[2] = a; m[2] = (int32_t)(uint32_t)(uint64_t)(a >> sh);
    DATA[R_MAC0 + 1] = (uint32_t)m[0];
    DATA[R_MAC0 + 2] = (uint32_t)m[1];
    DATA[R_MAC0 + 3] = (uint32_t)m[2];
    return 1;
}

ITCM_CODE static void rtps_vertex(unsigned vi, int last) {
    int64_t m[3], t44[3];
    if (!rtps_fast(vi, m, t44)) {
    int64_t vec[3] = {lo16(DATA[2 * vi]), hi16(DATA[2 * vi]), (int16_t)DATA[2 * vi + 1]};
    for (unsigned r = 0; r < 3; r++) {
        int64_t total = acc44((int)r + 1, (int64_t)ctrl_s32((int)(C_TR + r)) * 4096);
        for (unsigned c = 0; c < 3; c++) {
            total = acc44((int)r + 1, total + (int64_t)mat_elem(C_RT, r, c) * vec[c]);
        }
        m[r] = shift_mac((int)r + 1, total);
        store_mac((int)r + 1, m[r]);
        t44[r] = wrap44(total);
    }
    }
    store_ir(1, m[0]);
    store_ir(2, m[1]);
    int64_t z = t44[2] >> 12;
    if (z < -0x8000 || z > 0x7FFF) {
        flag |= 1u << 22;
    }
    DATA[R_IR1 + 2] = (uint32_t)(int32_t)clamp64(m[2], lm_bit ? 0 : -0x8000, 0x7FFF);
    if (z < 0 || z > 0xFFFF) {
        flag |= FLAG_SZ3_OTZ;
    }
    uint32_t sz3 = (uint32_t)clamp64(z, 0, 0xFFFF);
    push_sz(sz3);

    int ovf;
    int64_t n = pc_gte_divide(CTRL[C_H] & 0xFFFFu, DATA[R_SZ3], &ovf);
    if (ovf) {
        flag |= FLAG_DIV;
    }
    int64_t mac0 = mac0_of((int64_t)(int32_t)n * ir_val(1) + ctrl_s32(C_OFX));
    int64_t sx = clamp64(mac0 >> 16, -0x400, 0x3FF);
    if (sx != mac0 >> 16) {
        flag |= FLAG_SX2;
    }
    mac0 = mac0_of((int64_t)(int32_t)n * ir_val(2) + ctrl_s32(C_OFY));
    int64_t sy = clamp64(mac0 >> 16, -0x400, 0x3FF);
    if (sy != mac0 >> 16) {
        flag |= FLAG_SY2;
    }
    DATA[R_SXY0] = DATA[R_SXY1];
    DATA[R_SXY1] = DATA[R_SXY2];
    DATA[R_SXY2] = ((uint32_t)sy << 16) | ((uint32_t)sx & 0xFFFFu);
    if (z_hints_on) {
        record_z_hint((int16_t)sx, (int16_t)sy, (uint16_t)sz3);
    }

    if (!last) {
        return;
    }
    mac0 = mac0_of((int64_t)(int32_t)n * (int16_t)CTRL[C_DQA] + ctrl_s32(C_DQB));
    int64_t ir0 = clamp64(mac0 >> 12, 0, 0x1000);
    if (ir0 != mac0 >> 12) {
        flag |= FLAG_IR0;
    }
    DATA[R_MAC0] = (uint32_t)mac0;
    DATA[R_IR0] = (uint32_t)(int32_t)ir0;
}

/* RTPS/RTPT with sf=1, lm=0 and |TR| < 2^30 (every RTPS/RTPT the game issues): the whole per-vertex rule set of
 * rtps_vertex in 32-bit arithmetic plus one smlal per product. Same registers and flags (host test: tools/test_gte_fast.c). */
static inline __attribute__((always_inline)) void rtp_sf1(unsigned vi, int last, uint32_t *fl) {
    const uint32_t r0 = CTRL[0], r1 = CTRL[1], r2 = CTRL[2], r3 = CTRL[3], r4 = CTRL[4];
    const int32_t vx = lo16(DATA[2 * vi]), vy = hi16(DATA[2 * vi]), vz = (int16_t)DATA[2 * vi + 1];
    int64_t a;
    int32_t m0, m1, m2, ir;
    uint32_t f = *fl;
    a = ((int64_t)(int32_t)CTRL[C_TR] << 12) + (int64_t)lo16(r0) * vx + (int64_t)hi16(r0) * vy + (int64_t)lo16(r1) * vz;
    m0 = (int32_t)(a >> 12);
    a = ((int64_t)(int32_t)CTRL[C_TR + 1] << 12) + (int64_t)hi16(r1) * vx + (int64_t)lo16(r2) * vy + (int64_t)hi16(r2) * vz;
    m1 = (int32_t)(a >> 12);
    a = ((int64_t)(int32_t)CTRL[C_TR + 2] << 12) + (int64_t)lo16(r3) * vx + (int64_t)hi16(r3) * vy + (int64_t)lo16(r4) * vz;
    m2 = (int32_t)(a >> 12);
    DATA[R_MAC1] = (uint32_t)m0;
    DATA[R_MAC1 + 1] = (uint32_t)m1;
    DATA[R_MAC1 + 2] = (uint32_t)m2;
    ir = m0;
    if (ir < -0x8000) { ir = -0x8000; f |= 1u << 24; } else if (ir > 0x7FFF) { ir = 0x7FFF; f |= 1u << 24; }
    DATA[R_IR1] = (uint32_t)ir;
    const int32_t ir1 = ir;
    ir = m1;
    if (ir < -0x8000) { ir = -0x8000; f |= 1u << 23; } else if (ir > 0x7FFF) { ir = 0x7FFF; f |= 1u << 23; }
    DATA[R_IR2] = (uint32_t)ir;
    const int32_t ir2 = ir;
    ir = m2;
    if (ir < -0x8000) { ir = -0x8000; f |= 1u << 22; } else if (ir > 0x7FFF) { ir = 0x7FFF; f |= 1u << 22; }
    DATA[R_IR1 + 2] = (uint32_t)ir;
    uint32_t sz3;
    if (m2 < 0) { sz3 = 0; f |= FLAG_SZ3_OTZ; } else if (m2 > 0xFFFF) { sz3 = 0xFFFF; f |= FLAG_SZ3_OTZ; } else { sz3 = (uint32_t)m2; }
    DATA[R_SZ0] = DATA[R_SZ1];
    DATA[R_SZ1] = DATA[R_SZ2];
    DATA[R_SZ2] = DATA[R_SZ3];
    DATA[R_SZ3] = sz3;
    int ovf;
    int32_t n = (int32_t)pc_gte_divide(CTRL[C_H] & 0xFFFFu, sz3, &ovf);
    if (ovf) f |= FLAG_DIV;
    int64_t mac0 = (int64_t)n * ir1 + (int32_t)CTRL[C_OFX];
    if (mac0 > INT32_MAX) f |= FLAG_MAC0_POS; else if (mac0 < INT32_MIN) f |= FLAG_MAC0_NEG;
    int32_t sx = (int32_t)(mac0 >> 16);
    if (sx < -0x400) { sx = -0x400; f |= FLAG_SX2; } else if (sx > 0x3FF) { sx = 0x3FF; f |= FLAG_SX2; }
    mac0 = (int64_t)n * ir2 + (int32_t)CTRL[C_OFY];
    if (mac0 > INT32_MAX) f |= FLAG_MAC0_POS; else if (mac0 < INT32_MIN) f |= FLAG_MAC0_NEG;
    int32_t sy = (int32_t)(mac0 >> 16);
    if (sy < -0x400) { sy = -0x400; f |= FLAG_SY2; } else if (sy > 0x3FF) { sy = 0x3FF; f |= FLAG_SY2; }
    DATA[R_SXY0] = DATA[R_SXY1];
    DATA[R_SXY1] = DATA[R_SXY2];
    DATA[R_SXY2] = ((uint32_t)sy << 16) | ((uint32_t)sx & 0xFFFFu);
    if (z_hints_on) record_z_hint((int16_t)sx, (int16_t)sy, (uint16_t)sz3);
    if (last) {
        mac0 = (int64_t)n * (int16_t)CTRL[C_DQA] + (int32_t)CTRL[C_DQB];
        if (mac0 > INT32_MAX) f |= FLAG_MAC0_POS; else if (mac0 < INT32_MIN) f |= FLAG_MAC0_NEG;
        int32_t ir0 = (int32_t)(mac0 >> 12);
        if (ir0 < 0) { ir0 = 0; f |= FLAG_IR0; } else if (ir0 > 0x1000) { ir0 = 0x1000; f |= FLAG_IR0; }
        DATA[R_MAC0] = (uint32_t)mac0;
        DATA[R_IR0] = (uint32_t)ir0;
    }
    *fl = f;
}

static inline int tr_small(void) {
    return (CTRL[C_TR] + 0x40000000u) < 0x80000000u &&
           (CTRL[C_TR + 1] + 0x40000000u) < 0x80000000u &&
           (CTRL[C_TR + 2] + 0x40000000u) < 0x80000000u;
}

/* direct entry points for the game build (src/nds/include/nds_game_prelude.h): RTPT / RTPS sf=1 lm=0 */
ITCM_CODE void nds_gte_rtpt_sf1(void) {
    if (!tr_small()) { pc_gte_cmd(0x0180030u); return; }
    nds_gte_ops[0x30]++;
    sf_shift = 12;
    lm_bit = 0;
    uint32_t f = 0;
    rtpt_count++;
    rtp_sf1(0, 0, &f);
    rtp_sf1(1, 0, &f);
    rtp_sf1(2, 1, &f);
    flag = f;
    CTRL[C_FLAG] = flag_canonical(f);
}

ITCM_CODE void nds_gte_rtps_sf1(void) {
    if (!tr_small()) { pc_gte_cmd(0x0180001u); return; }
    nds_gte_ops[0x01]++;
    sf_shift = 12;
    lm_bit = 0;
    uint32_t f = 0;
    rtp_sf1(0, 1, &f);
    flag = f;
    CTRL[C_FLAG] = flag_canonical(f);
}

ITCM_CODE static void cmd_nclip(void) {
    int64_t sx0 = lo16(DATA[R_SXY0]), sy0 = hi16(DATA[R_SXY0]);
    int64_t sx1 = lo16(DATA[R_SXY1]), sy1 = hi16(DATA[R_SXY1]);
    int64_t sx2 = lo16(DATA[R_SXY2]), sy2 = hi16(DATA[R_SXY2]);
    int64_t t = sx0 * sy1 + sx1 * sy2 + sx2 * sy0 - sx0 * sy2 - sx1 * sy0 - sx2 * sy1;
    DATA[R_MAC0] = (uint32_t)mac0_of(t);
}

ITCM_CODE static void cmd_avsz(int four) {
    int64_t sum = (int64_t)(DATA[R_SZ1] & 0xFFFFu) + (DATA[R_SZ2] & 0xFFFFu) + (DATA[R_SZ3] & 0xFFFFu);
    int64_t zsf = (int16_t)CTRL[four ? C_ZSF4 : C_ZSF3];
    if (four) {
        sum += DATA[R_SZ0] & 0xFFFFu;
    }
    int64_t mac0 = mac0_of(zsf * sum);
    DATA[R_MAC0] = (uint32_t)mac0;
    int64_t otz = mac0 >> 12;
    if (otz < 0 || otz > 0xFFFF) {
        flag |= FLAG_SZ3_OTZ;
    }
    DATA[R_OTZ] = (uint32_t)clamp64(otz, 0, 0xFFFF);
}

static void cmd_op(void) {
    int64_t d1 = mat_elem(C_RT, 0, 0), d2 = mat_elem(C_RT, 1, 1), d3 = mat_elem(C_RT, 2, 2);
    int64_t i1 = ir_val(1), i2 = ir_val(2), i3 = ir_val(3);
    mac_ir(1, i3 * d2 - i2 * d3);
    mac_ir(2, i1 * d3 - i3 * d1);
    mac_ir(3, i2 * d1 - i1 * d2);
}

static void cmd_sqr(void) {
    int64_t i1 = ir_val(1), i2 = ir_val(2), i3 = ir_val(3);
    mac_ir(1, i1 * i1);
    mac_ir(2, i2 * i2);
    mac_ir(3, i3 * i3);
}

static void lit_vertex(unsigned vi, int mode) {
    int64_t m[3];
    mvmva_core(1, vi, 3, m);
    mvmva_core(2, 3, 1, m);
    if (mode == 0) {
        push_color(m);
        return;
    }
    rgb_times_ir(m);
    if (mode == 2) {
        interpolate(m);
    }
    finish_color(m);
}

static void color_only(int mode) {
    int64_t m[3];
    mvmva_core(2, 3, 1, m);
    rgb_times_ir(m);
    if (mode == 2) {
        interpolate(m);
    }
    finish_color(m);
}

static void depth_cue(int kind, int from_fifo) {
    int64_t m[3];
    uint32_t rgb = from_fifo ? DATA[R_RGB0] : DATA[R_RGBC];
    for (int i = 0; i < 3; i++) {
        int64_t c = (rgb >> (8 * i)) & 0xFFu;
        m[i] = kind == 0 ? c * ir_val(1 + i) * 16 : (kind == 3 ? (int64_t)ir_val(1 + i) * 4096 : c * 65536);
    }
    interpolate(m);
    finish_color(m);
}

static void cmd_gp(int with_base) {
    int64_t m[3];
    for (int i = 0; i < 3; i++) {
        int64_t base = with_base ? (int64_t)(int32_t)DATA[R_MAC1 + i] * (1 << sf_shift) : 0;
        m[i] = acc44(i + 1, (int64_t)ir_val(1 + i) * ir_val(0) + base);
    }
    finish_color(m);
}

PcGteCmd pc_gte_decode(uint32_t word) {
    PcGteCmd c;
    c.op = word & 0x3Fu;
    c.sf = (word >> 19) & 1u;
    c.mx = (word >> 17) & 3u;
    c.v = (word >> 15) & 3u;
    c.cv = (word >> 13) & 3u;
    c.lm = (word >> 10) & 1u;
    return c;
}

uint32_t pc_gte_rtpt_count(void) { return rtpt_count; }



ITCM_CODE void pc_gte_cmd(uint32_t word) {
    PcGteCmd c = pc_gte_decode(word);
    int64_t scratch[3];
    nds_gte_ops[c.op]++;
    switch (c.op) {
    case 0x01: case 0x06: case 0x0C: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x16: case 0x1B:
    case 0x1C: case 0x1E: case 0x20: case 0x28: case 0x29: case 0x2A: case 0x2D: case 0x2E: case 0x30: case 0x3D:
    case 0x3E: case 0x3F:
        break;
    default:
        return;
    }
    flag = 0;
    sf_shift = c.sf ? 12 : 0;
    lm_bit = c.lm;
    switch (c.op) {
    case 0x01: rtps_vertex(0, 1); break;
    case 0x30: rtpt_count++; rtps_vertex(0, 0); rtps_vertex(1, 0); rtps_vertex(2, 1); break;
    case 0x06: cmd_nclip(); break;
    case 0x0C: cmd_op(); break;
    case 0x10: depth_cue(1, 0); break;
    case 0x11: depth_cue(3, 0); break;
    case 0x12: mvmva_core(c.mx, c.v, c.cv, scratch); break;
    case 0x13: lit_vertex(0, 2); break;
    case 0x14: color_only(2); break;
    case 0x16: lit_vertex(0, 2); lit_vertex(1, 2); lit_vertex(2, 2); break;
    case 0x1B: lit_vertex(0, 1); break;
    case 0x1C: color_only(1); break;
    case 0x1E: lit_vertex(0, 0); break;
    case 0x20: lit_vertex(0, 0); lit_vertex(1, 0); lit_vertex(2, 0); break;
    case 0x28: cmd_sqr(); break;
    case 0x29: depth_cue(0, 0); break;
    case 0x2A: depth_cue(2, 1); depth_cue(2, 1); depth_cue(2, 1); break;
    case 0x2D: cmd_avsz(0); break;
    case 0x2E: cmd_avsz(1); break;
    case 0x3D: cmd_gp(0); break;
    case 0x3E: cmd_gp(1); break;
    case 0x3F: lit_vertex(0, 1); lit_vertex(1, 1); lit_vertex(2, 1); break;
    }
    CTRL[C_FLAG] = flag_canonical(flag);
}

/* direct entry points for NCLIP / AVSZ3 / AVSZ4 (no decode, no switch); same results as pc_gte_cmd */
ITCM_CODE void nds_gte_nclip_d(unsigned int word) {
    nds_gte_ops[0x06]++;
    flag = 0;
    sf_shift = (word & (1u << 19)) ? 12 : 0;
    lm_bit = (word >> 10) & 1u;
    cmd_nclip();
    CTRL[C_FLAG] = flag_canonical(flag);
}

ITCM_CODE void nds_gte_avsz_d(unsigned int word) {
    nds_gte_ops[word & 0x3Fu]++;
    flag = 0;
    sf_shift = (word & (1u << 19)) ? 12 : 0;
    lm_bit = (word >> 10) & 1u;
    cmd_avsz((word & 0x3Fu) == 0x2Eu);
    CTRL[C_FLAG] = flag_canonical(flag);
}

/* out-of-line entry points for the game's inline transfers (src/nds/include/nds_game_prelude.h) */
uint32_t nds_gte_mfc2_slow(uint32_t n) { return pc_gte_mfc2(n); }
void nds_gte_mtc2_slow(uint32_t n, uint32_t v) { pc_gte_mtc2(n, v); }
void nds_gte_ctc2_slow(uint32_t n, uint32_t v) { pc_gte_ctc2(n, v); }
