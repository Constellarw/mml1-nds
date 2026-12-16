/* Force-included into the game sources (upstream/mml1/src/main, src/ovl) on the DS build only.
 * The decompiled draw code copies 8-byte vertex records with memcpy through u8 pointers; on ARMv5 (no unaligned
 * access) GCC turns that into a call to the byte-wise library copy. The records are word aligned in practice, so
 * copy them as two words when the run-time alignment allows and fall back to memcpy otherwise. Same result. */
#ifndef NDS_GAME_PRELUDE_H
#define NDS_GAME_PRELUDE_H
#include <string.h>
#include <stdint.h>
static inline __attribute__((always_inline)) void *nds_memcpy_small(void *d, const void *s, size_t n) {
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)d;
        const uint32_t *sw = (const uint32_t *)s;
        if (n == 8) { uint32_t a = sw[0], b = sw[1]; dw[0] = a; dw[1] = b; return d; }
        if (n == 4) { dw[0] = sw[0]; return d; }
        if (n == 12) { uint32_t a = sw[0], b = sw[1], c = sw[2]; dw[0] = a; dw[1] = b; dw[2] = c; return d; }
        if (n == 16) { uint32_t a = sw[0], b = sw[1], c = sw[2], e = sw[3]; dw[0] = a; dw[1] = b; dw[2] = c; dw[3] = e; return d; }
    }
    if ((((uintptr_t)d | (uintptr_t)s) & 1u) == 0u) {
        /* the mesh vertex tables are only halfword aligned */
        uint16_t *dh = (uint16_t *)d;
        const uint16_t *sh = (const uint16_t *)s;
        for (size_t k = 0; k < (n >> 1); k++) dh[k] = sh[k];
        return d;
    }
    return (memcpy)(d, s, n);
}
#define memcpy(d, s, n) (__builtin_constant_p(n) && ((n) == 4 || (n) == 8 || (n) == 12 || (n) == 16) ? \
    nds_memcpy_small((d), (s), (n)) : (memcpy)((d), (s), (n)))

/* GTE register transfers inline. The game issues ~20k of them per frame (every lwc2/swc2/mtc2/mfc2/ctc2/cfc2 of
 * include/gte.h's PC section is a call into gte_nds.c with a switch on the register number). The register number is a
 * compile-time constant at every site, so these inline copies of gte_nds.c's transfer rules fold to one or two
 * instructions; the rare registers with side effects (LZCS, IRGB/ORGB, FLAG) still go to the out-of-line functions. */
/* the register file of gte_nds.c (gte_state.h's PcGte; declared here with the game's u32 = unsigned int) */
typedef struct { unsigned int data[32]; unsigned int ctrl[32]; } NdsGteRegs;
extern NdsGteRegs pc_gte;
unsigned int nds_gte_mfc2_slow(unsigned int n);
void nds_gte_mtc2_slow(unsigned int n, unsigned int v);
void nds_gte_ctc2_slow(unsigned int n, unsigned int v);

static inline __attribute__((always_inline)) void nds_gte_mtc2_i(unsigned int n, unsigned int v) {
    n &= 31u;
    switch (n) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        pc_gte.data[n] = (unsigned int)(int32_t)(int16_t)(uint16_t)v;
        break;
    case 7: case 16: case 17: case 18: case 19:
        pc_gte.data[n] = v & 0xFFFFu;
        break;
    case 15:
        pc_gte.data[12] = pc_gte.data[13];
        pc_gte.data[13] = pc_gte.data[14];
        pc_gte.data[14] = v;
        break;
    case 28: case 30:
        nds_gte_mtc2_slow(n, v);
        break;
    case 29: case 31:
        break;
    default:
        pc_gte.data[n] = v;
        break;
    }
}
static inline __attribute__((always_inline)) unsigned int nds_gte_mfc2_i(unsigned int n) {
    n &= 31u;
    if (n == 15) return pc_gte.data[14];
    if (n == 28 || n == 29) return nds_gte_mfc2_slow(n);
    return pc_gte.data[n];
}
extern unsigned int nds_gte_cgen; /* bumped on every control write but FLAG: the native map matrix snapshot cache key */
static inline __attribute__((always_inline)) void nds_gte_ctc2_i(unsigned int n, unsigned int v) {
    n &= 31u;
    if (n != 31u) nds_gte_cgen++;
    switch (n) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        pc_gte.ctrl[n] = (unsigned int)(int32_t)(int16_t)(uint16_t)v;
        break;
    case 31:
        nds_gte_ctc2_slow(n, v);
        break;
    default:
        pc_gte.ctrl[n] = v;
        break;
    }
}
static inline __attribute__((always_inline)) unsigned int nds_gte_cfc2_i(unsigned int n) {
    return pc_gte.ctrl[n & 31u];
}
static inline __attribute__((always_inline)) void nds_gte_lwc2_i(unsigned int n, const void *addr) {
    unsigned int v;
    if (((uintptr_t)addr & 3u) == 0u) {
        v = *(const unsigned int *)addr;
    } else {
        const uint8_t *b = (const uint8_t *)addr;
        v = (unsigned int)b[0] | ((unsigned int)b[1] << 8) | ((unsigned int)b[2] << 16) | ((unsigned int)b[3] << 24);
    }
    nds_gte_mtc2_i(n, v);
}
static inline __attribute__((always_inline)) void nds_gte_swc2_i(unsigned int n, void *addr) {
    unsigned int v = nds_gte_mfc2_i(n);
    if (((uintptr_t)addr & 3u) == 0u) {
        *(unsigned int *)addr = v;
    } else {
        uint8_t *b = (uint8_t *)addr;
        b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
    }
}
#define pc_gte_mtc2 nds_gte_mtc2_i
#define pc_gte_mfc2 nds_gte_mfc2_i
#define pc_gte_ctc2 nds_gte_ctc2_i
#define pc_gte_cfc2 nds_gte_cfc2_i
#define pc_gte_lwc2 nds_gte_lwc2_i
#define pc_gte_swc2 nds_gte_swc2_i

/* GTE commands: a constant command word goes straight to its handler (no decode/switch) */
void pc_gte_cmd(unsigned int word);
void nds_gte_rtpt_sf1(void);
void nds_gte_rtps_sf1(void);
void nds_gte_nclip_d(unsigned int word);
void nds_gte_avsz_d(unsigned int word);
static inline __attribute__((always_inline)) void nds_gte_cmd_i(unsigned int w) {
    if (__builtin_constant_p(w)) {
        const unsigned int op = w & 0x3Fu, sf = (w >> 19) & 1u, lm = (w >> 10) & 1u;
        if (op == 0x30u && sf && !lm) { nds_gte_rtpt_sf1(); return; }
        if (op == 0x01u && sf && !lm) { nds_gte_rtps_sf1(); return; }
        if (op == 0x06u) { nds_gte_nclip_d(w); return; }
        if (op == 0x2Du || op == 0x2Eu) { nds_gte_avsz_d(w); return; }
    }
    pc_gte_cmd(w);
}
#define pc_gte_cmd nds_gte_cmd_i

/* PS1 address -> host pointer (ps1_to_host) inline for RAM and scratchpad; the empty asm launders the pointer so
 * the compiler cannot reason about which object it points into (the named PS1 globals overlap the RAM image, which
 * is why the translation was kept out of line). Anything else still goes through ps1_to_host itself. */
extern unsigned char ps1ram[];
extern unsigned char g_scratch[];
void *nds_ps1_to_host_slow(unsigned int addr);
static inline __attribute__((always_inline)) void *nds_ps1_to_host_i(unsigned int a) {
    unsigned char *p;
    if (a - 0x80000000u < 0x800000u) {
        p = ps1ram + (a & 0x1FFFFFu);
    } else if (a - 0x1F800000u < 0x2000u) {
        p = g_scratch + (a - 0x1F800000u);
    } else {
        return nds_ps1_to_host_slow(a);
    }
    __asm__("" : "+r"(p));
    return p;
}
#ifdef NDS_INLINE_PS1PTR
#define ps1_to_host nds_ps1_to_host_i
#endif
#endif
