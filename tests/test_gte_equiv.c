#include "gte_state.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Reference symbols from tests/test_gte_ref.c (upstream gte.c) */
extern PcGte ref_gte;
void ref_gte_reset(void);
uint32_t ref_gte_mfc2(uint32_t n);
void ref_gte_mtc2(uint32_t n, uint32_t value);
uint32_t ref_gte_cfc2(uint32_t n);
void ref_gte_ctc2(uint32_t n, uint32_t value);
void ref_gte_cmd(uint32_t word);
void ref_gte_get_regs(uint32_t out[64]);
void ref_gte_set_regs(const uint32_t in[64]);

/* DTCM Z-hint helpers from src/nds/gte_nds.c */
uint16_t nds_gte_lookup_z(int16_t sx, int16_t sy, int *found);
void nds_gte_reset_hints(void);

static uint64_t rng_state = 0x123456789ABCDEF0ULL;

static uint32_t next_u32(void) {
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rng_state >> 32);
}

void nds_gte_rtpt_sf1(void);
void nds_gte_rtps_sf1(void);
static void (*direct_fn)(void);
static int small_tr;

static void check_cmd(uint32_t cmd, int iter) {
    uint32_t init[64];
    uint32_t got[64], want[64];
    int i;

    for (i = 0; i < 64; i++) {
        init[i] = next_u32();
    }
    /* Keep ZSF3/ZSF4/H realistic as well as random values */
    if ((iter & 1) == 0) {
        init[32 + 24] = (uint32_t)(160 << 16);
        init[32 + 25] = (uint32_t)(120 << 16);
        init[32 + 26] = 200u + (next_u32() & 255u);
        init[32 + 29] = (uint32_t)(int32_t)(0x155);
        init[32 + 30] = (uint32_t)(int32_t)(0x100);
    }

    if (small_tr && (iter % 4) != 3) {
        for (i = 5; i < 8; i++) {
            init[32 + i] = (uint32_t)((int32_t)init[32 + i] >> (2 + (iter % 3) * 6));
        }
    }
    pc_gte_set_regs(init);
    ref_gte_set_regs(init);

    if (direct_fn) {
        direct_fn();
    } else {
        pc_gte_cmd(cmd);
    }
    ref_gte_cmd(cmd);

    pc_gte_get_regs(got);
    ref_gte_get_regs(want);

    for (i = 0; i < 64; i++) {
        if (got[i] != want[i]) {
            fprintf(stderr, "FAIL cmd=0x%08x iter=%d reg=%d got=0x%08x want=0x%08x\n",
                    (unsigned)cmd, iter, i, (unsigned)got[i], (unsigned)want[i]);
            exit(1);
        }
    }
}

int main(void) {
    static const uint32_t ops[] = {
        0x0180001u, /* RTPS sf=1 */
        0x0080001u, /* RTPS sf=0 */
        0x0180030u, /* RTPT sf=1 */
        0x0000406u, /* NCLIP */
        0x018000Cu, /* OP sf=1 */
        0x0000010u, /* DPCS */
        0x0180412u, /* MVMVA sf=1 lm=1 */
        0x0180413u, /* NCDS */
        0x0180414u, /* CDP */
        0x0180416u, /* NCDT */
        0x018041Bu, /* NCCS */
        0x018041Cu, /* CC */
        0x018041Eu, /* NCS */
        0x0180420u, /* NCT */
        0x0180028u, /* SQR */
        0x0000029u, /* DCPL */
        0x000002Au, /* DPCT */
        0x000002Du, /* AVSZ3 */
        0x000002Eu, /* AVSZ4 */
        0x018043Du, /* GPF */
        0x018043Eu, /* GPL */
        0x018043Fu, /* NCCT */
    };
    size_t op_i;
    int iter;
    int found = 0;
    uint16_t z;
    int16_t sx, sy;

    for (op_i = 0; op_i < sizeof(ops) / sizeof(ops[0]); op_i++) {
        for (iter = 0; iter < 64; iter++) {
            uint32_t cmd = ops[op_i] ^ ((uint32_t)(iter & 3) << 15) ^ ((uint32_t)((iter >> 2) & 3) << 17);
            /* Preserve exact opcode in low 6 bits */
            cmd = (cmd & ~0x3Fu) | (ops[op_i] & 0x3Fu);
            check_cmd(cmd, iter);
        }
    }

    /* direct sf=1 lm=0 entry points used by the game build, small and large TR */
    small_tr = 1;
    for (iter = 0; iter < 200000; iter++) {
        direct_fn = (iter & 1) ? nds_gte_rtps_sf1 : nds_gte_rtpt_sf1;
        check_cmd((iter & 1) ? 0x0180001u : 0x0180030u, iter);
    }
    direct_fn = 0;
    small_tr = 0;

    /* Verify DTCM Z-hint recording during RTPS */
    pc_gte_reset();
    nds_gte_reset_hints();
    pc_gte_ctc2(0, 0x1000u);
    pc_gte_ctc2(2, 0x1000u);
    pc_gte_ctc2(4, 0x1000u);
    pc_gte_ctc2(7, 100u);
    pc_gte_ctc2(24, 160u << 16);
    pc_gte_ctc2(25, 120u << 16);
    pc_gte_ctc2(26, 200u);
    pc_gte_mtc2(0, ((uint32_t)(uint16_t)(int16_t)-20 << 16) | 10u);
    pc_gte_mtc2(1, 100u);
    pc_gte_cmd(0x0180001u);
    sx = (int16_t)(uint16_t)(pc_gte_mfc2(14) & 0xFFFFu);
    sy = (int16_t)(uint16_t)(pc_gte_mfc2(14) >> 16);
    z = nds_gte_lookup_z(sx, sy, &found);
    if (sx != 170 || sy != 100 || !found || z != 200u) {
        fprintf(stderr, "FAIL Z-hint test: sx=%d sy=%d found=%d z=%u\n", sx, sy, found, (unsigned)z);
        return 1;
    }

    printf("PASS test_gte_equiv: %u ops x 64 random vectors + DTCM Z-hint exact\n",
           (unsigned)(sizeof(ops) / sizeof(ops[0])));
    return 0;
}
