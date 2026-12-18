#include "cd_drive.h"
#include "cd_exe.h"
#include "clock.h"
#include "coro.h"
#include "gpu_soft.h"
#include "gte_state.h"
#include "hooks.h"
#include "kernel.h"
#include "nds_ovl.h"
#include "nds_port.h"
#include "gpu_tex_nds.h"
#include "pad.h"
#include "ps1ptr.h"
#include "r4.h"
#include "runtime.h"
#include "snd.h"
#include "sound_clock.h"

#include "nds_sdk.h"
#ifdef MML1_AUTOPILOT
#include "pad_script.h"
#endif
#include <stdio.h>
#include <string.h>

#define US_EXE_SHA1 "ffc08fd2b6113e84dc0e75ba63a4feaca0eb1d46"

extern u8 g_arena[];
extern u8 g_arena_end[];
extern u8 pc_main_bss_start[];
extern u8 pc_main_bss_end[];
extern const Ps1FnTable pc_r4_main;
extern void Game_run_frame_loop(void);

/* Real time in vblanks from a free-running bus-clock timer pair (timers 2+3): 33,513,982 Hz / 59.8261 Hz = 560,190
 * ticks a frame. Accumulated in 64 bits so the 32-bit counter's 128 s wrap does not matter. */
#define NDS_TICKS_PER_VBLANK 560190u
static u32 s_virt_vb;
volatile u32 g_dbg_virt, g_dbg_real;
u32 g_dlg_dbg, g_aa_calls;
int nds_spu_cd_streaming(void);
static u32 s_last_ticks;
static uint64_t s_tick_acc;

static u32 s_rv_count, s_rv_rem;
static u32 real_vblanks(void) {
    /* incremental (was a 64-bit division per call, 1 % of the corridor profile in __udivmoddi4) */
    u32 t = cpuGetTiming();
    u32 d = (u32)(t - s_last_ticks);
    s_last_ticks = t;
    s_tick_acc += d;
    s_rv_rem += d;
    if (s_rv_rem >= NDS_TICKS_PER_VBLANK) {
        if (s_rv_rem >= 8u * NDS_TICKS_PER_VBLANK) { s_rv_count += s_rv_rem / NDS_TICKS_PER_VBLANK; s_rv_rem %= NDS_TICKS_PER_VBLANK; }
        else while (s_rv_rem >= NDS_TICKS_PER_VBLANK) { s_rv_rem -= NDS_TICKS_PER_VBLANK; s_rv_count++; }
    }
    return s_rv_count;
}
u32 nds_real_vblanks(void) { return real_vblanks(); }

#ifdef NDS_SD_DEBUG
#define NDS_SD_DEBUG_ON 1
#else
#define NDS_SD_DEBUG_ON 0
#endif
static u32 s_logic_ticks;
#ifdef MML1_AUTOPILOT
static u32 s_ap_pass, s_ap_cd, s_ap_since;
static int s_ap_presses = -1;
static PcMoment s_ap_support[8];
static u8 s_ap_support_done[8];
static int s_ap_nsupport;
#endif
static u32 s_idle_ticks;   /* bus-clock ticks spent waiting for the real clock */
static u32 s_cpu100;       /* busy CPU per presented frame, in 1/100 vblank */
static u32 s_fps10, s_lps10, s_spd;
static u32 s_rtps_f, s_mvm_f, s_ncl_f, s_xfer_f, s_cmd_f; /* per presented frame, last window */
extern uint32_t nds_gte_ops[64];
extern uint32_t nds_gte_xfers;

/* frame-time log extras (cumulative): virtual vblanks, idle wait in 1/16 vblank, logic ticks, VSync calls */
static u32 s_vsync_calls;
void nds_ft_extra(u32 *o) {
    o[0] = s_virt_vb;
    o[1] = (u32)(((u64)s_idle_ticks * 16u) / NDS_TICKS_PER_VBLANK);
    o[2] = s_logic_ticks;
    o[3] = s_vsync_calls;
}
/* the game's Pads_update runs once per pass of Game_run_frame_loop: count logic ticks there */
static void on_pads_update(void) {
    s_logic_ticks++;
    nds_pad_poll();
}

/* Real vblanks the virtual clock may lag before the lag is dropped (a long load), instead of being caught up. */
#ifndef NDS_VIRT_DEBT_MAX
#define NDS_VIRT_DEBT_MAX 30
#endif
extern u32 g_xa_starves;
#ifndef NDS_XA_LOAD_CATCHUP
#define NDS_XA_LOAD_CATCHUP 1
#endif
#ifndef NDS_XA_CATCHUP_CAP
#define NDS_XA_CATCHUP_CAP 4u   /* vblanks the clock may jump per call while CD audio streams (10 read 27-28 sectors in one dialogue frame; 4 halves that, no underruns) */
#endif
static int s_in_catchup;
static void on_game_vblank(u32 vblank) {
    static u32 s_vb_count = 0;
    static int s_prev_sel_b = 0;
    int sel_b;
    (void)vblank;
    nds_pad_poll();
    sel_b = (keysHeld() & (KEY_SELECT | KEY_B)) == (KEY_SELECT | KEY_B);
    if (sel_b && !s_prev_sel_b) {
        nds_console_set_active(!nds_console_is_active());
    }
    s_prev_sel_b = sel_b;

    /* Pace the virtual PS1 clock against real vblanks: wait only while the game is ahead of the hardware, so a slow
     * frame is caught up instead of adding a full real vblank per virtual one. Presenting happens on the game's own
     * display flip (GP1 05h, see gpu_nds.c), never here, so a vblank in the middle of a frame cannot show half of it. */
    s_virt_vb++;
    nds_prof_poll(s_virt_vb);
    {
        u32 real = real_vblanks();
        g_dbg_virt = s_virt_vb; g_dbg_real = real;
        if ((s32)(s_virt_vb - real) > 0) {
            u32 t0 = cpuGetTiming();
            while ((s32)(s_virt_vb - real_vblanks()) > 0) {
                swiWaitForVBlank();
            }
            s_idle_ticks += cpuGetTiming() - t0;
        } else if ((s32)(real - s_virt_vb) > NDS_VIRT_DEBT_MAX && !nds_spu_cd_streaming()) {
            s_virt_vb = real; /* too far behind (a long load): drop the debt rather than run fast later */
        }
#if NDS_XA_LOAD_CATCHUP
        else if (nds_spu_cd_streaming() && (s32)(real - s_virt_vb) > 3 && !s_in_catchup) {
            /* CD audio streams while the game loads without waiting on a frame (the clock then moves only by the PS1 cost
             * of the work, about half of real time on the DS): move it on to real time from here, so the drive keeps
             * delivering the stream's sectors (the 23-25 s underruns after the title) */
            u32 d = real - s_virt_vb - 1u;
            if (d > NDS_XA_CATCHUP_CAP) d = NDS_XA_CATCHUP_CAP;
            s_in_catchup = 1;
            pc_clock_advance(d * PC_CLOCK_VBLANK_TICKS);
            s_in_catchup = 0;
        }
#endif
    }

    {
        /* live rates over windows of >= 1 s of real time: presented frames, game logic ticks, virtual clock speed */
        static u32 w_rv, w_fr, w_lt, w_vb, w_rt, w_mv, w_nc, w_xf, w_cm, w_idle;
        u32 rv = real_vblanks();
        if (rv - w_rv >= 60u) {
            NdsGpuStats g;
            u32 d = rv - w_rv;
            nds_gpu_get_stats(&g);
            s_fps10 = (g.frame_count - w_fr) * 598u / d;
            s_lps10 = (s_logic_ticks - w_lt) * 598u / d;
            s_spd = (s_virt_vb - w_vb) * 100u / d;
            {
                u32 fr = g.frame_count - w_fr, rt = nds_gte_ops[0x01] + 3u * nds_gte_ops[0x30], cm = 0;
                for (int k = 0; k < 64; k++) cm += nds_gte_ops[k];
                if (fr == 0) fr = 1;
                s_rtps_f = (rt - w_rt) / fr;
                s_mvm_f = (nds_gte_ops[0x12] - w_mv) / fr;
                s_ncl_f = (nds_gte_ops[0x06] - w_nc) / fr;
                s_xfer_f = (nds_gte_xfers - w_xf) / fr;
                s_cmd_f = (cm - w_cm) / fr;
                {
                    /* busy = window - idle, in vblanks (560190 bus ticks each), per presented frame */
                    u32 idle_vb100 = (u32)(((u64)(s_idle_ticks - w_idle) * 100u) / 560190u);
                    u32 busy100 = d * 100u > idle_vb100 ? d * 100u - idle_vb100 : 0u;
                    s_cpu100 = busy100 / fr;
                    w_idle = s_idle_ticks;
                }
                w_rt = rt; w_mv = nds_gte_ops[0x12]; w_nc = nds_gte_ops[0x06]; w_xf = nds_gte_xfers; w_cm = cm;
            }
#if defined(MML1_DEBUG_HUD) && defined(MML1_AUTOPILOT)
            {
                /* perf log for headless runs: one line per window, written to fat:/mml1/perf.txt once at 340 s */
                static u16 pl[400][12];
                extern u32 g_acc_drop;
                static u32 pn, pdone;
                if (pn < 400u) {
                    pl[pn][0] = (u16)s_fps10; pl[pn][1] = (u16)s_cpu100; pl[pn][2] = (u16)g.last_frame_polys; pl[pn][3] = (u16)(rv / 60u);
                    { extern u32 g_acc_p4max,g_acc_p8max,g_acc_p4o,g_acc_p8o; pl[pn][4]=(u16)g_acc_p4max; pl[pn][5]=(u16)g_acc_p8max; pl[pn][6]=(u16)g_acc_p4o; pl[pn][7]=(u16)g_acc_p8o; { extern u32 g_acc_to,g_acc_smax; pl[pn][8]=(u16)g_acc_to; pl[pn][9]=(u16)g_acc_smax; g_acc_to=g_acc_smax=0; }
#ifdef NDS_SD_DEBUG
                    { extern u32 g_sd_ticks[2]; static u32 sd0[2]; pl[pn][8] = (u16)((u64)(g_sd_ticks[0] - sd0[0]) * 1000u / ((u64)d * 560190u)); pl[pn][9] = (u16)((u64)(g_sd_ticks[1] - sd0[1]) * 1000u / ((u64)d * 560190u)); sd0[0] = g_sd_ticks[0]; sd0[1] = g_sd_ticks[1]; }
#endif
#ifdef NDS_STALL_DEBUG
                    { extern u32 g_stall_ticks[4]; static u32 sp[4]; u32 q; pl[pn][8] = (u16)(((g_stall_ticks[0] - sp[0]) / 5602u) / d); pl[pn][9] = (u16)(((g_stall_ticks[1] - sp[1] + g_stall_ticks[2] - sp[2]) / 5602u) / d); pl[pn][7] = (u16)(((g_stall_ticks[3] - sp[3]) / 5602u) / d); for (q = 0; q < 4; q++) sp[q] = g_stall_ticks[q]; }
#endif
#ifdef NDS_DLG_DEBUG
                    { extern u32 g_dlg_dbg, g_aa_calls; pl[pn][8] = (u16)g_dlg_dbg; pl[pn][9] = (u16)(g_aa_calls > 65535u ? 65535u : g_aa_calls); g_dlg_dbg = 0; g_aa_calls = 0; }
#endif
 { extern u32 g_skipped_frames; static u32 sk0; if (g_skipped_frames != sk0 && !NDS_SD_DEBUG_ON) pl[pn][9] = (u16)(s_fps10 + (g_skipped_frames - sk0) * 598u / d); sk0 = g_skipped_frames; } pl[pn][10]=(u16)(g_acc_drop > 65535u ? 65535u : g_acc_drop); g_acc_drop=0; { static u32 xs0; pl[pn][11]=(u16)(g_xa_starves - xs0); xs0 = g_xa_starves; } g_acc_p4max=g_acc_p8max=g_acc_p4o=g_acc_p8o=0; }
                    pn++;
                }
                #ifndef MML1_PERF_DUMP_VB
#define MML1_PERF_DUMP_VB 20400u
#endif
                if ((!pdone && rv >= (u32)MML1_PERF_DUMP_VB) || pn >= 400u) {
                    if (!pdone) { extern void nds_spu_klog_dump(const char *); extern void nds_ft_dump(const char *); nds_spu_klog_dump("fat:/mml1/kon.txt"); nds_ft_dump("fat:/mml1/ft.txt"); }
                    { extern void nds_tex_odump(const char *); nds_tex_odump("fat:/mml1/odump.txt"); }
                    FILE *pf = fopen("fat:/mml1/perf.txt", pdone ? "a" : "w");
                    pdone = 1;
                    if (pf) {
                        for (u32 i = 0; i < pn; i++) fprintf(pf, "%u %u %u %u %u %u %u %u %u %u %u %u\n", pl[i][3], pl[i][0], pl[i][1], pl[i][2], pl[i][4], pl[i][5], pl[i][6], pl[i][7], pl[i][8], pl[i][9], pl[i][10], pl[i][11]);
                        fclose(pf);
                    }
                    pn = 0;
                }
            }
#endif
            w_rv = rv;
            w_fr = g.frame_count;
            w_lt = s_logic_ticks;
            w_vb = s_virt_vb;
        }
    }
    if ((s_vb_count++ % 30u) == 0u && nds_console_is_active()) {
        extern u32 g_nmtx_refused;
        NdsGpuStats gs;
        NdsTexStats ts;
        GpuSoftStats ss;
        u32 hp_f = 0;
        u32 snd_k = 0, snd_f = 0, snd_v = 0;
        nds_audio_stats(&snd_k, &snd_f, &snd_v);
        const Mml1OvlDesc *stg = nds_ovl_active(MML1_OVL_STAGE);
        const Mml1OvlDesc *shl = nds_ovl_active(MML1_OVL_SHL);
        const Mml1OvlDesc *sup = nds_ovl_active(MML1_OVL_SUPPORT);

        nds_gpu_get_stats(&gs);
        ntex_get_stats(&ts);
        gpu_soft_stats(&ss);
        nds_get_ram_stats(NULL, NULL, NULL, NULL, NULL, &hp_f);
        printf("\x1b[4;0HFPS:%2u.%u LOGIC:%2u.%u/s SPD:%3u%%\nVB:%-6u FR:%-5u RV:%-6u\nPoly:%-4u Tex:%-4u R:%-4u\nGP0:%-7u Heap:%uK \nOVL:%-6s/%-6s/%-7s\nRM:%08X D:%u\nT:%u/%u S:%u O:%u/%u W:%u\nSND:%uK XA:%uK V:%-2u U:%u\n",
               (unsigned)(s_fps10 / 10u), (unsigned)(s_fps10 % 10u),
               (unsigned)(s_lps10 / 10u), (unsigned)(s_lps10 % 10u), (unsigned)s_spd,
               (unsigned)s_vb_count,
               (unsigned)gs.frame_count,
               (unsigned)real_vblanks(),
               (unsigned)gs.last_frame_polys,
               (unsigned)ts.tex_uploads, (unsigned)g_nmtx_refused,
               (unsigned)ss.commands,
               (unsigned)(hp_f / 1024u),
               stg ? stg->id : "--",
               shl ? shl->id : "--",
               sup ? sup->id : "--", (unsigned)ts.region_mask, (unsigned)gs.last_frame_dropped,
               (unsigned)ts.tiles_alloc, (unsigned)ts.tiles_failed, (unsigned)ts.frame_slots_used,
               (unsigned)ts.frame_tex_overflow, (unsigned)ts.frame_pal_overflow, (unsigned)ts.swap_waits,
               (unsigned)snd_k, (unsigned)snd_f, (unsigned)snd_v, (unsigned)g_xa_starves);
        {
            extern u32 g_dbg_semi_last[8];
            const u32 *g_dbg_semi = g_dbg_semi_last;
            printf("U:%u/%u/%u s:%u/%u/%u/%u o%u t%u n%u\n", (unsigned)ts.frame_units[0], (unsigned)ts.frame_units[1], (unsigned)ts.frame_units[2],
                   (unsigned)g_dbg_semi[0], (unsigned)g_dbg_semi[1], (unsigned)g_dbg_semi[2], (unsigned)g_dbg_semi[3],
                   (unsigned)g_dbg_semi[4], (unsigned)g_dbg_semi[5], (unsigned)g_dbg_semi[6]);
        }
#ifdef MML1_DEBUG_HUD
        { extern u32 g_dbg_p4used,g_dbg_p8used,g_dbg_p4o,g_dbg_p8o; printf("P4:%u/%u P8:%u/%u   \n",(unsigned)g_dbg_p4used,(unsigned)g_dbg_p4o,(unsigned)g_dbg_p8used,(unsigned)g_dbg_p8o); }
#endif
        printf("G/f V:%-5u C:%-5u X:%-6u\nM:%-4u N:%-4u CPU:%u.%02uvb/f \n",
               (unsigned)s_rtps_f, (unsigned)s_cmd_f, (unsigned)s_xfer_f, (unsigned)s_mvm_f, (unsigned)s_ncl_f,
               (unsigned)(s_cpu100 / 100u), (unsigned)(s_cpu100 % 100u));
#ifdef MML1_DEBUG_HUD
        { extern u32 g_gx_prams, g_gx_vrams, g_gx_rdl, g_gx_underflows, g_gx_overflows; printf("GX p%-4u v%-4u rl%-2u uf%u ov%u \n", (unsigned)g_gx_prams, (unsigned)g_gx_vrams, (unsigned)g_gx_rdl, (unsigned)g_gx_underflows, (unsigned)g_gx_overflows); }
#endif
#ifdef MML1_AUTOPILOT
        {
            const u8 *gw = (const u8 *)ps1_to_host(0x800C1B60u);
            printf("AP:%d P:%-6u cd:%u+%-5u\nST:%02X %02X %02X %02X \n", s_ap_presses, (unsigned)s_ap_pass,
                   (unsigned)s_ap_cd, (unsigned)s_ap_since, gw[0], gw[1], gw[2], gw[3]);
        }
#endif
        fflush(stdout);
    }
}

/* ---- Built-in Flashcard / Emulator Self-Tests ----------------------------- */

static PcCoro *s_coro_main;
static PcCoro *s_coro_a;
static PcCoro *s_coro_b;
static volatile int s_coro_steps;

static void coro_worker_a(void) {
    for (;;) {
        s_coro_steps += 1;
        pc_coro_switch(s_coro_a, s_coro_b);
    }
}

static void coro_worker_b(void) {
    int rounds = 0;
    for (;;) {
        s_coro_steps += 10;
        rounds++;
        if (rounds >= 5) {
            pc_coro_switch(s_coro_b, s_coro_main);
        } else {
            pc_coro_switch(s_coro_b, s_coro_a);
        }
    }
}

int nds_run_coro_selftest(char *report, size_t report_size) {
    u32 before_used = 0, after_used = 0;

    nds_get_ram_stats(NULL, NULL, NULL, NULL, &before_used, NULL);
    s_coro_main = pc_coro_main();
    s_coro_steps = 0;
    s_coro_a = pc_coro_new(coro_worker_a, 8192u);
    s_coro_b = pc_coro_new(coro_worker_b, 8192u);

    pc_coro_switch(s_coro_main, s_coro_a);
    pc_coro_destroy(s_coro_a);
    pc_coro_destroy(s_coro_b);
    s_coro_a = NULL;
    s_coro_b = NULL;

    nds_get_ram_stats(NULL, NULL, NULL, NULL, &after_used, NULL);
    if (s_coro_steps != 55) {
        snprintf(report, report_size, "FAIL coro steps=%d (want 55)", (int)s_coro_steps);
        return -1;
    }
    snprintf(report, report_size, "PASS 10 ARM9 swaps (steps=55, heap d=%dB)",
             (int)(after_used - before_used));
    return 0;
}

int nds_run_gte_selftest(char *report, size_t report_size) {
    uint32_t sxy2;
    int16_t sx, sy;
    int found = 0;
    uint16_t z;

    pc_gte_reset();
    nds_gte_reset_hints();

    /* Identity rotation matrix (1.0 = 4096 = 0x1000), H = 200, OFX/Y = 160/120 */
    pc_gte_ctc2(0, 0x1000u);
    pc_gte_ctc2(2, 0x1000u);
    pc_gte_ctc2(4, 0x1000u);
    pc_gte_ctc2(7, 100u);        /* TRZ = 100 */
    pc_gte_ctc2(24, 160u << 16);
    pc_gte_ctc2(25, 120u << 16);
    pc_gte_ctc2(26, 200u);       /* H = 200 */

    /* V0 = (10, -20, 100) -> Z = 200, scale H/Z = 1.0 -> SXY = (170, 100) */
    pc_gte_mtc2(0, ((uint32_t)(uint16_t)(int16_t)-20 << 16) | 10u);
    pc_gte_mtc2(1, 100u);
    pc_gte_cmd(0x0180001u); /* RTPS (sf=1, lm=0) */

    sxy2 = pc_gte_mfc2(14);
    sx = (int16_t)(uint16_t)(sxy2 & 0xFFFFu);
    sy = (int16_t)(uint16_t)(sxy2 >> 16);
    z = nds_gte_lookup_z(sx, sy, &found);
    nds_gte_hints_off();

    if (sx != 170 || sy != 100 || !found || z != 200u) {
        snprintf(report, report_size, "FAIL GTE (%d,%d) f=%d z=%u", (int)sx, (int)sy, found, (unsigned)z);
        return -1;
    }
    snprintf(report, report_size, "PASS GTE RTPS (%d,%d) sz=%u DTCM hit", (int)sx, (int)sy, (unsigned)z);
    return 0;
}

int nds_run_overlay_selftest(char *report, size_t report_size) {
    u32 before_used = 0, mid_used = 0, after_used = 0;
    const Mml1OvlDesc *d;
    u32 fn_addr;
    void (*fn)(void);
    const char *nm;

    nds_get_ram_stats(NULL, NULL, NULL, NULL, &before_used, NULL);

    if (nds_ovl_load_by_id("st01") != 0) {
        snprintf(report, report_size, "FAIL load st01: %s", nds_ovl_last_error());
        return -1;
    }
    d = nds_ovl_active(MML1_OVL_STAGE);
    if (d == NULL || d->table == NULL || d->table->count == 0u) {
        snprintf(report, report_size, "FAIL st01 descriptor empty");
        nds_ovl_unload_slot(MML1_OVL_STAGE);
        return -1;
    }
    fn_addr = d->table->entries[0].addr;
    fn = pc_ps1_fn(fn_addr);
    nm = pc_r4_name(fn_addr);
    if (fn != d->table->entries[0].fn || nm == NULL) {
        snprintf(report, report_size, "FAIL st01 R4 dispatch mismatch");
        nds_ovl_unload_slot(MML1_OVL_STAGE);
        return -1;
    }
    nds_get_ram_stats(NULL, NULL, NULL, NULL, &mid_used, NULL);

    if (nds_ovl_load_by_id("st05") != 0) {
        snprintf(report, report_size, "FAIL swap st05: %s", nds_ovl_last_error());
        nds_ovl_unload_slot(MML1_OVL_STAGE);
        return -1;
    }
    d = nds_ovl_active(MML1_OVL_STAGE);
    if (d == NULL || strcmp(d->id, "st05") != 0) {
        snprintf(report, report_size, "FAIL st05 active check");
        nds_ovl_unload_slot(MML1_OVL_STAGE);
        return -1;
    }
    nds_ovl_unload_slot(MML1_OVL_STAGE);
    nds_get_ram_stats(NULL, NULL, NULL, NULL, &after_used, NULL);

    snprintf(report, report_size, "PASS st01(%uKiB)->st05(%u fn), leak=%dB",
             (unsigned)((mid_used - before_used) / 1024u), (unsigned)d->table->count,
             (int)(after_used - before_used));
    return 0;
}


#ifdef MML1_AUTOPILOT
/* Test builds only: replay a press script (upstream's pc_game --press-file grammar, moments pass:P / cd:N+K) from
 * fat:/mml1/autopilot.press, ORed into the DS keys, so long routes can be driven in an emulator. */
static void on_ap_pass(const PcPassEvent *ev) {
    int changed = 0;
    u16 mask;
    s_ap_pass = ev->pass;
    s_ap_cd = ev->cd;
    s_ap_since = ev->since;
    for (int k = 0; k < s_ap_nsupport; k++) {
        if (!s_ap_support_done[k] && pc_moment_met(&s_ap_support[k], ev)) {
            u8 *gw = (u8 *)ps1_to_host(0x800C1B10u);
            s_ap_support_done[k] = 1;
            if (gw[0] == 3) gw[0x81] = 1;   /* the stage objects' SUPPORT request (pc_game --support-at) */
        }
    }
    if (s_ap_presses <= 0) return;
    mask = pc_pad_script_step(ev, &changed);
    nds_pad_set_script_mask(mask);
}
static void nds_autopilot_init(void) {
    char err[160];
    {
        /* fat:/mml1/autopilot.cfg: "support MOMENT" lines, the SUPPORT screen request at that moment */
        FILE *c = fopen("fat:/mml1/autopilot.cfg", "r");
        char line[96], word[32], mom[48];
        while (c != NULL && fgets(line, sizeof(line), c) != NULL && s_ap_nsupport < 8) {
            if (sscanf(line, "%31s %47s", word, mom) == 2 && strcmp(word, "support") == 0 &&
                pc_moment_parse(mom, &s_ap_support[s_ap_nsupport], err, sizeof(err)) == 0) {
                s_ap_nsupport++;
            }
        }
        if (c != NULL) fclose(c);
    }
    FILE *f = fopen("fat:/mml1/autopilot.press", "r");
    if (f == NULL) return;
    fclose(f);
    s_ap_presses = pc_pad_script_add_file("fat:/mml1/autopilot.press", err, sizeof(err));
    if (s_ap_presses < 0) nocashMessage(err);
}
#endif

#ifndef MML1_DEBUG_HUD
#define MML1_DEBUG_HUD 0
#endif

/* The virtual clock (and with it the CD drive and its streamed XA audio) only moves while the game waits, by the
 * vblanks the game asks for. A 3D frame on the DS takes 4-6 real vblanks where the game waits for 2, so the clock ran at
 * a third of real time: CD audio starved (gaps of silence), and every vblank-timed thing ran slow. Before each frame
 * wait, move the clock over the real vblanks it lags (as the PS1's own vblank interrupt would have counted them), a
 * few at a time; VSync then returns at once with the real count, as on a PS1 that missed its frame. */
#ifndef NDS_XA_NOCAP
#define NDS_XA_NOCAP 1
#endif
#ifndef NDS_CATCHUP_MAX
#define NDS_CATCHUP_MAX 10
#endif
/* Map draw distance: Map_cell_cull drops map cells whose view depth / 4 is past the halfword at scratchpad 0x76
 * (0x0E00 in the ruins, about 28 cells). On the DS each cell costs a GTE transform and its tile draw, and the far cells
 * are in the dark anyway; clamp the limit (0, the default, keeps the game's own: 0x0A00 measured no gain in the ruins corridor). */
#ifndef NDS_MAP_FAR
#define NDS_MAP_FAR 0
#endif
extern u8 g_scratch[];
static void catch_up_clock(void) {
    if (NDS_MAP_FAR) {
        /* draw distance: Map_draw_tiles copies the far depth for Map_cell_cull from these two mode tables (s16) */
        s16 *t = (s16 *)ps1_to_host(0x80097C78u);
        for (u32 k = 0; k < 12u; k++) {
            if (t[k] > NDS_MAP_FAR) t[k] = NDS_MAP_FAR;
        }
    }
    if (pc_clock_vblank_enabled()) {
        /* up to one vblank short of real time: the wait itself takes the clock over the last one, so the frame does
         * not then sit idle until the next real vblank */
        s32 debt = (s32)(real_vblanks() - s_virt_vb) - 1;
        if (debt > 0) {
            /* CD audio plays in real time: while it streams, the clock (which delivers its sectors) keeps up fully */
            if (debt > NDS_CATCHUP_MAX && (NDS_XA_NOCAP == 0 || !nds_spu_cd_streaming())) debt = NDS_CATCHUP_MAX;
            pc_clock_advance((u32)debt * PC_CLOCK_VBLANK_TICKS);
        }
    }
}
s32 __real_VSync(s32 mode);
s32 __wrap_VSync(s32 mode) {
    s_vsync_calls++;
    if (mode != 1) catch_up_clock();
    return __real_VSync(mode);
}
/* the main loop's frame wait (game.c: spins on Frame_vsync_count through PC_HOOK(idle)) */
void __real_pc_hook_idle(int waiting);
void __wrap_pc_hook_idle(int waiting) {
    static int s_was_waiting;
    if (waiting && !s_was_waiting) catch_up_clock();   /* once per wait */
    s_was_waiting = waiting;
    __real_pc_hook_idle(waiting);
}

static int try_boot_game(char *err, size_t err_size) {
    PcExeLoad exe;
    u32 bss_start, bss_end;

    if (nds_cd_open_default(err, err_size) != 0) {
        return -1;
    }
    bss_start = ps1_from_host(pc_main_bss_start);
    bss_end = ps1_from_host(pc_main_bss_end);
    nocashMessage("MML1: loading ROCK_NEO.EXE");
    if (pc_exe_boot_load("ROCK_NEO.EXE", US_EXE_SHA1, bss_start, bss_end, &exe, err, err_size) != 0) {
        nocashMessage("MML1: ROCK_NEO.EXE load failed");
        return -1;
    }
    nocashMessage("MML1: ROCK_NEO.EXE loaded");
    cpuStartTiming(2);
    nds_audio_init();
    s_last_ticks = cpuGetTiming();
    s_tick_acc = 0;
    s_rv_count = 0;
    s_rv_rem = 0;
    s_virt_vb = 0;
    pc_clock_set_vblank_observer(on_game_vblank);
    pc_hooks_set_pads_update(on_pads_update);
#ifdef MML1_AUTOPILOT
    nds_autopilot_init();
    pc_hooks_set_input_observer(on_ap_pass);
#endif

    nds_console_init();
    consoleClear();
    printf("MML1-NDS booting %s...\nSrc: %s\nBSS: 0x%08X + 0x%X\n",
            "ROCK_NEO.EXE", nds_cd_source_path(), (unsigned)exe.bss.addr, (unsigned)exe.bss.size);
    fflush(stdout);
#if !MML1_DEBUG_HUD
    /* release builds keep the bottom screen dark; SELECT+B shows the statistics */
    nds_console_set_active(0);
#endif

    nocashMessage("MML1: entering Game_run_frame_loop");
    Game_run_frame_loop();
    return 0;
}

static void run_diagnostic_menu(int storage_flags, const char *boot_msg) {
    static const char *const items[5] = {
        "RAM Census (4MB Map)",
        "DSL Overlay Test (st01/st05)",
        "ARM9 Coroutine Switch Test",
        "GTE RTPS + DTCM Z-Hint Test",
        "Boot ROCK_NEO.EXE from Disc"
    };
    int cursor = 0;
    u32 prev_keys = 0;
    u32 frame = 0;
    char status[160];
    int needs_redraw = 1;

    snprintf(status, sizeof(status), "%s", (boot_msg && boot_msg[0]) ? boot_msg : "No disc image found; diagnostic mode.");
    nds_console_init();

    for (;;) {
        u32 keys, pressed;
        NdsGpuStats gs;
        GpuSoftStats ss;
        u32 ar_s, ar_e, hp_s, hp_e, hp_u, hp_f;

        nds_gpu_draw_test_scene(frame);
        nds_gpu_end_frame();
        swiWaitForVBlank();
        nds_gpu_begin_frame();

        nds_pad_poll();
        keys = keysHeld();
        pressed = keys & ~prev_keys;
        prev_keys = keys;

        if (pressed & KEY_UP) {
            cursor = (cursor + 4) % 5;
            needs_redraw = 1;
        }
        if (pressed & KEY_DOWN) {
            cursor = (cursor + 1) % 5;
            needs_redraw = 1;
        }
        if (pressed & KEY_B) {
            nds_console_set_active(!nds_console_is_active());
            needs_redraw = 1;
        }
        if ((pressed & KEY_A) || (pressed & KEY_START)) {
            int sel = (pressed & KEY_START) ? 4 : cursor;
            if (sel == 0) {
                nds_get_ram_stats(&ar_s, &ar_e, &hp_s, &hp_e, &hp_u, &hp_f);
                snprintf(status, sizeof(status),
                         "PS1:%uKiB Heap:%uKiB free:%uKiB",
                         (unsigned)((ar_e - ar_s) / 1024u),
                         (unsigned)(hp_u / 1024u),
                         (unsigned)(hp_f / 1024u));
            } else if (sel == 1) {
                (void)nds_run_overlay_selftest(status, sizeof(status));
            } else if (sel == 2) {
                (void)nds_run_coro_selftest(status, sizeof(status));
            } else if (sel == 3) {
                (void)nds_run_gte_selftest(status, sizeof(status));
            } else if (sel == 4) {
                if (try_boot_game(status, sizeof(status)) == 0) {
                    return;
                }
            }
            needs_redraw = 1;
        }

        if (needs_redraw || (frame % 15u) == 0u) {
            int i;
            nds_gpu_get_stats(&gs);
            gpu_soft_stats(&ss);
            nds_get_ram_stats(&ar_s, &ar_e, &hp_s, &hp_e, &hp_u, &hp_f);

            consoleClear();
            printf("== MML1-NDS (NTR 4MB Flashcard)==\n");
            printf("FAT:%s NitroFS:%s\n",
                    (storage_flags & 1) ? "OK" : "NO",
                    (storage_flags & 2) ? "OK" : "NO");
            printf("Disc: %s\n",
                    nds_cd_has_disc() ? nds_cd_source_path() : "none (fat:/mml1/mml1_ds.pak)");
            printf("OVLs: %u | Heap free: %u KiB\n",
                    (unsigned)g_mml1_ovl_manifest_count, (unsigned)(hp_f / 1024u));
            printf("GX: poly=%u vtx=%u gp0=%u\n\n",
                    (unsigned)gs.last_frame_polys, (unsigned)gs.vtx_submitted, (unsigned)ss.commands);

            for (i = 0; i < 5; i++) {
                printf("%c %s\n", (i == cursor) ? '>' : ' ', items[i]);
            }
            printf("\nTouch L/R = PS1 L2/R2 (%s/%s)\n",
                    nds_pad_l2_held() ? "L2" : "--",
                    nds_pad_r2_held() ? "R2" : "--");
            printf("B=Toggle LCD  A=Run  START=Boot\n\n");
            printf("Result:\n%s\n", status);
            fflush(stdout);
            needs_redraw = 0;
        }
        frame++;
    }
}

int main(int argc, char **argv) {
    int storage_flags;
    u32 held;
    char err[160] = {0};

    (void)argc;
    (void)argv;
    if (isDSiMode()) {
        setCpuClock(true);  /* DSi / 3DS: ARM9 at 134 MHz */
    }

    defaultExceptionHandler(); /* a crash shows its registers instead of freezing silently */
    nocashMessage("MML1: main start");
    /* Clear NOLOAD .ps1arena manually since crt0 only clears .bss */
    memset(g_arena, 0, (size_t)(g_arena_end - g_arena));

    nds_keep_dsl_exports();
    nds_gpu_init();
    nds_console_init();
    storage_flags = nds_cd_init_storage();
    nds_ovl_init();
    nds_pad_init();
    nds_card_init();

    pc_r4_install(&pc_r4_main);
    pc_kernel_init();
    pc_clock_reset();
    pc_sound_reset();
    gpu_soft_install();

    scanKeys();
    held = keysHeld();

    if (nds_cd_has_disc() && (held & KEY_SELECT) == 0u) {
        if (try_boot_game(err, sizeof(err)) == 0) {
            return 0;
        }
    } else if (held & KEY_SELECT) {
        snprintf(err, sizeof(err), "SELECT held at boot: diagnostic menu.");
    }

    run_diagnostic_menu(storage_flags, err);
    return 0;
}
