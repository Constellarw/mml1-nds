#include "gpu_soft.h"
#include "gpu_classic.h"
#include "nds_port.h"
#include "gpu_tex_nds.h"

#include "nds_sdk.h"
#include <stdint.h>
#include <string.h>

#ifdef NDS_GX_DRYRUN
/* measurement build: everything but the GX command writes */
#undef glBegin
#undef glEnd
#define glBegin(m) ((void)(m))
#define glEnd() ((void)0)
#define glVertex3v16(x, y, z) ((void)(x), (void)(y), (void)(z))
#define glColor3b(r, g, b) ((void)(r), (void)(g), (void)(b))
#define glTexCoord2t16(u, v) ((void)(u), (void)(v))
#define glPolyFmt(f) ((void)(f))
#endif

#ifndef NDS_GX_DRYRUN
/* GX command path. After the frame's SWAP_BUFFERS the geometry engine halts until the next vblank, so a CPU writing
 * the next frame's commands would stall on the full FIFO for up to a whole vblank. While that swap is pending
 * (GXSTAT bit 27) commands go to a RAM queue instead, drained into GXFIFO (one command id per header word) as soon
 * as the engine runs again. POLYGON_ATTR only latches at BEGIN_VTXS, so consecutive polygons with the same format and
 * primitive share one BEGIN (the DS needs no END); COLOR / TEXIMAGE_PARAM / PLTT_BASE are written only on change. */
#ifndef NDS_PACE_UP
#define NDS_PACE_UP 2u     /* late frames in 8 that step the cadence up */
#endif
#ifndef NDS_PACE_DOWN
#define NDS_PACE_DOWN 45u  /* early frames in a row that step it down */
#endif
#ifndef NDS_PACE_ADAPT
#define NDS_PACE_ADAPT 1   /* with NDS_PACE_IRQ: adapt the cadence between 2 and 4 vblanks (NDS_PACE_IRQ = start) */
#endif
#ifndef NDS_PACE_IRQ
#define NDS_PACE_IRQ 0   /* 0: direct glFlush(0) for full 20-29 fps and zero deferred-IRQ swap races on real hardware */
#endif
#if NDS_PACE_IRQ
#define GXQ_WORDS 6144u
#else
#define GXQ_WORDS 2048u
#endif
extern volatile int g_flush_deferred;
#if NDS_PACE_IRQ
extern void (*g_vblank_hook)(void);
static void pace_vblank(void);
#endif
#ifndef NDS_GXQ_DMA
#define NDS_GXQ_DMA 0
#endif
static u32 s_gxq[GXQ_WORDS] __attribute__((aligned(32)));
static u32 s_gxq_n;
static int s_gxq_on;
static u32 s_gx_fmt_pending, s_gx_fmt_cur = 0xFFFFFFFFu, s_gx_color_cur = 0xFFFFFFFFu;
static u32 s_gx_tex_cur = 0xFFFFFFFFu, s_gx_pal_cur = 0xFFFFFFFFu;
static int s_gx_prim_cur = -1;
u32 g_gxq_peak, g_gxq_overflows;

#ifdef NDS_STALL_DEBUG
u32 g_stall_ticks[4];
#define ST_BEGIN() u32 st0_ = cpuGetTiming()
#define ST_END(k) (g_stall_ticks[k] += cpuGetTiming() - st0_)
#else
#define ST_BEGIN()
#define ST_END(k)
#endif
static void gxq_drain(void) {
    ST_BEGIN();
    u32 i, n = s_gxq_n;
    if (n > g_gxq_peak) g_gxq_peak = n;
#if NDS_GXQ_DMA
    if (n >= 16u) {
        DC_FlushRange(s_gxq, n * 4u);
        dmaSetParams(3, s_gxq, (void *)&GFX_FIFO, DMA_FIFO | n);
        while (dmaBusy(3)) {
        }
    } else
#endif
    for (i = 0; i < n; i++) {
        GFX_FIFO = s_gxq[i];
    }
    s_gxq_n = 0;
    s_gxq_on = 0;
    ST_END(0);
}

static inline int gxq_queueing(u32 words) {
#ifdef NDS_NO_GXQ
    (void)words;
    return 0;
#endif
    if (!s_gxq_on) return 0;
    if (!g_flush_deferred && !(GFX_STATUS & (1u << 27))) {
        gxq_drain();
        return 0;
    }
    if (s_gxq_n + words > GXQ_WORDS) {
        g_gxq_overflows++;
        { ST_BEGIN();
        while (g_flush_deferred) {
        }
        while (GFX_STATUS & (1u << 27)) {
        }
        ST_END(2); }
        gxq_drain();
        return 0;
    }
    return 1;
}

static inline void gx_cmd1(u32 cmd, u32 p) {
    if (gxq_queueing(2u)) {
        s_gxq[s_gxq_n] = cmd;
        s_gxq[s_gxq_n + 1u] = p;
        s_gxq_n += 2u;
        return;
    }
    *(vu32 *)(0x04000400u + (cmd << 2)) = p;
}

static inline void gx_cmd2(u32 cmd, u32 p0, u32 p1) {
    if (gxq_queueing(3u)) {
        s_gxq[s_gxq_n] = cmd;
        s_gxq[s_gxq_n + 1u] = p0;
        s_gxq[s_gxq_n + 2u] = p1;
        s_gxq_n += 3u;
        return;
    }
    *(vu32 *)(0x04000400u + (cmd << 2)) = p0;
    *(vu32 *)(0x04000400u + (cmd << 2)) = p1;
}

/* the swap is about to be issued: nothing may stay queued behind it */
static void gxq_finish(void) {
    if (s_gxq_on) {
        ST_BEGIN();
        while (g_flush_deferred) {
        }
        while (GFX_STATUS & (1u << 27)) {
        }
        ST_END(1);
        gxq_drain();
    }
}

void nds_gx_tex_format(u32 v) {
    if (v != s_gx_tex_cur) {
        s_gx_tex_cur = v;
        gx_cmd1(0x2Au, v);
    }
}

void nds_gx_pal_format(u32 v) {
    if (v != s_gx_pal_cur) {
        s_gx_pal_cur = v;
        gx_cmd1(0x2Bu, v);
    }
}

static inline void gx_poly_fmt(u32 f) { s_gx_fmt_pending = f; }
static inline void gx_begin(int prim) {
    if (s_gx_fmt_pending != s_gx_fmt_cur) {
        gx_cmd1(0x29u, s_gx_fmt_pending);
        s_gx_fmt_cur = s_gx_fmt_pending;
        s_gx_prim_cur = -1;
    }
    if (prim != s_gx_prim_cur) {
        gx_cmd1(0x40u, (u32)prim);
        s_gx_prim_cur = prim;
    }
}
static inline void gx_color(u32 r, u32 g, u32 b) {
    u32 c = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10);
    if (c != s_gx_color_cur) {
        gx_cmd1(0x20u, c);
        s_gx_color_cur = c;
    }
}
static inline void gx_cache_reset(void) {
    s_gx_fmt_cur = 0xFFFFFFFFu;
    s_gx_color_cur = 0xFFFFFFFFu;
    s_gx_tex_cur = 0xFFFFFFFFu;
    s_gx_pal_cur = 0xFFFFFFFFu;
    s_gx_prim_cur = -1;
}
#undef glBegin
#undef glEnd
#undef glColor3b
#undef glPolyFmt
#undef glTexCoord2t16
#undef glVertex3v16
#define glBegin(m) gx_begin(m)
#define glEnd() ((void)0)
#define glColor3b(r, g, b) gx_color((r), (g), (b))
#define glPolyFmt(f) gx_poly_fmt(f)
#define glTexCoord2t16(u, v) gx_cmd1(0x22u, ((u32)(u16)(u)) | ((u32)(u16)(v) << 16))
#define glVertex3v16(x, y, z) gx_cmd2(0x23u, ((u32)(u16)(x)) | ((u32)(u16)(y) << 16), (u32)(u16)(z))
#else
static inline void gx_cache_reset(void) {}
static inline void gxq_finish(void) {}
static int s_gxq_on;
void nds_gx_tex_format(u32 v) { GFX_TEX_FORMAT = v; }
void nds_gx_pal_format(u32 v) { GFX_PAL_FORMAT = v; }
#endif

/* Hardware GX renderer + PS1 GP0/GP1 decoder for Nintendo DS (4 MB RAM):
 *   - Main display: MODE_0_3D (256x192 scaled from PS1 320x240 / 256x240)
 *   - Sub display:  MODE_0_2D on VRAM_H (leaves VRAM_A..D 100% free for 3D textures)
 *   - Texture cache: VRAM_A..D (512 KiB = 16 x 32 KiB PS1 TPage LRU slots)
 *   - CLUT cache:    VRAM_E (64 KiB = 128 x 512 B palettes) + VRAM_G (16 KiB raw CLUT staging)
 */

#define NDS_MAX_POLYS     1950u
#ifndef NDS_HUD_RESERVE
#define NDS_HUD_RESERVE   1
#endif
#if NDS_HUD_RESERVE
#define NDS_3D_MAX_POLYS  1750u
#define NDS_3D_MAX_VERTS  5200u
#else
#define NDS_3D_MAX_POLYS  NDS_MAX_POLYS
#define NDS_3D_MAX_VERTS  NDS_MAX_VERTS
#endif
#ifdef MML1_DEBUG_HUD
u32 g_gx_prams, g_gx_vrams, g_gx_rdl, g_gx_underflows, g_gx_overflows;
#endif
void ntex_set_prio(int prio);
#ifndef NDS_SPRITE_AA
#define NDS_SPRITE_AA 1
#endif
#ifdef MML1_DEBUG_HUD
u32 g_acc_drop;
#endif
#define NDS_MAX_VERTS     5800u

static int s_console_inited;
static int s_console_active;
static int s_gpu_inited;
static int s_in_frame;
static int s_frame_dirty;

static NdsGpuStats s_nds_stats;
static GpuSoftStats s_soft_stats;
static GpuSoftDisplay s_display;
static GpuSoftEnv s_env;
static GpuSoftTap s_tap;
static void *s_tap_user;


/* Active GP0 state */
static u16 s_tpage_word;
static s16 s_ofs_x, s_ofs_y;
static s16 s_clip_x0, s_clip_y0, s_clip_x1, s_clip_y1;
static u16 s_fb_w = 320, s_fb_h = 240;
static s16 s_fb_x, s_fb_y;
static u8 s_clear_r, s_clear_g, s_clear_b;


/* GP0(C0h) StoreImage readback (from the VRAM shadow) */
static int s_read_active;
static u32 s_read_words_left;
static u16 s_read_x, s_read_y, s_read_w, s_read_cx, s_read_cy;
static u32 s_gpuread_latch;

static inline s32 clamp_s32(s32 v, s32 lo, s32 hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline s16 sext11(u32 v) {
    v &= 0x7FFu;
    if (v & 0x400u) {
        v |= 0xFFFFF800u;
    }
    return (s16)(s32)v;
}

static inline u8 mod_color(u8 c, int is_textured, int raw_tex) {
    if (!is_textured) {
        return c;
    }
    if (raw_tex) {
        return 255u;
    }
    return c >= 128u ? 255u : (u8)(c << 1);
}

static inline s16 next_poly_z(void) {
    /* Map painter order [0 .. 1950] strictly monotonically from -15800 to -2150 */
    return (s16)(-15800 + (s32)s_nds_stats.poly_submitted * 7);
}

static inline void emit_gx_vtx(s16 sx, s16 sy, s16 z) {
    s32 px = clamp_s32((s32)sx + (s32)s_ofs_x - (s32)s_fb_x, -2047, 2047);
    s32 py = clamp_s32((s32)sy + (s32)s_ofs_y - (s32)s_fb_y, -2047, 2047);
    glVertex3v16((v16)(px << 4), (v16)(py << 4), (v16)z);
    s_nds_stats.vtx_submitted++;
}

#ifndef NDS_SIZE_RULE
#define NDS_SIZE_RULE 1
#endif

static inline int tri_size_ok(s16 x0, s16 y0, s16 x1, s16 y1, s16 x2, s16 y2) {
    s32 xmin = x0, xmax = x0, ymin = y0, ymax = y0;
    xmin = x1 < xmin ? x1 : xmin;
    xmax = x1 > xmax ? x1 : xmax;
    xmin = x2 < xmin ? x2 : xmin;
    xmax = x2 > xmax ? x2 : xmax;
    ymin = y1 < ymin ? y1 : ymin;
    ymax = y1 > ymax ? y1 : ymax;
    ymin = y2 < ymin ? y2 : ymin;
    ymax = y2 > ymax ? y2 : ymax;
    return !NDS_SIZE_RULE || (xmax - xmin <= 1023 && ymax - ymin <= 511);
}

/* the quad 0-1-3-2 (PS1 vertex order 0,1,2,3 = top-left, top-right, bottom-left, bottom-right) is strictly convex:
 * all four turns go the same way and none is degenerate */
static int quad_convex(const s16 *x, const s16 *y) {
    static const u8 o[4] = {0, 1, 3, 2};
    int pos = 0, neg = 0;
    u32 k;
    for (k = 0; k < 4u; k++) {
        u32 a = o[k], b = o[(k + 1u) & 3u], c = o[(k + 2u) & 3u];
        s32 cr = ((s32)x[b] - x[a]) * ((s32)y[c] - y[b]) - ((s32)y[b] - y[a]) * ((s32)x[c] - x[b]);
        if (cr > 0) pos++;
        else if (cr < 0) neg++;
        else return 0;
    }
    return pos == 4 || neg == 4;
}


/* ---- native map faces (see nds_native_entry_mode2 in game_800203A8.c) -------------------------------------------
 * The game side snapshots the GTE camera (RT, TR, H, OFX, OFY) into a ring and writes packets 0xF....... holding a
 * face's 16-bit world corners. Here each such face is drawn with the geometry engine: the position matrix maps a world
 * corner straight to the clip space of the orthographic projection the 2D primitives use (projection * matrix gives
 * the GTE's perspective: sx = OFX + H * x / z), with the depth column set so the whole face lands at the painter depth
 * of its place in the walk (next_poly_z), like every other primitive. Everything is scaled by 256 for precision. */
typedef struct { uint32_t data[32]; uint32_t ctrl[32]; } NdsGteRegsN;
extern NdsGteRegsN pc_gte;
#define NMTX_RING 256u
static s32 s_nmtx[NMTX_RING][14];   /* RT (9, 4.12), TR (3), H, OFX | OFY << 16 */
static u32 s_nmtx_last = 0xFFFFFFFFu;
static u32 s_nmtx_pending;           /* ring entries taken since the last OT walk */
u32 g_nmtx_refused;
const s32 *nds_native_mtx_cur;
static int s_native_mv;              /* the position matrix is not the identity */
static u32 s_loaded_mtx_key = 0xFFFFFFFFu;
static s16 s_loaded_zp;
static s32 s_nbase[4][4];
static u32 s_nbase_key = 0xFFFFFFFFu;
u32 g_native_faces;

extern unsigned int nds_gte_cgen;
static unsigned int s_nmtx_gen = 0xFFFFFFFFu;
static int s_nmtx_gen_res = -1;

static int native_mtx_snapshot_slow(void);
static inline int nmtx_same(const s32 *a, const s32 *b) {
    u32 d = 0;
    for (int k = 0; k < 14; k++) d |= (u32)(a[k] ^ b[k]);
    return d == 0;
}
int nds_native_mtx_snapshot(void) {
    /* the GTE control registers have not been written since the last snapshot: same answer */
    if (nds_gte_cgen == s_nmtx_gen) {
        if (s_nmtx_gen_res >= 0) nds_native_mtx_cur = s_nmtx[s_nmtx_gen_res];
        return s_nmtx_gen_res;
    }
    s_nmtx_gen = nds_gte_cgen;
    s_nmtx_gen_res = native_mtx_snapshot_slow();
    return s_nmtx_gen_res;
}

static int native_mtx_snapshot_slow(void) {
    s32 t[14];
    const uint32_t *c = pc_gte.ctrl;
    t[0] = (s16)c[0]; t[1] = (s16)(c[0] >> 16); t[2] = (s16)c[1];
    t[3] = (s16)(c[1] >> 16); t[4] = (s16)c[2]; t[5] = (s16)(c[2] >> 16);
    t[6] = (s16)c[3]; t[7] = (s16)(c[3] >> 16); t[8] = (s16)c[4];
    t[9] = (s32)c[5]; t[10] = (s32)c[6]; t[11] = (s32)c[7];
    t[12] = (s32)(c[26] & 0xFFFFu);
    t[13] = (s32)(((u32)(c[24] >> 16) & 0xFFFFu) | ((c[25] >> 16) << 16));
    for (int k = 0; k < 9; k++) {
        if (t[k] > 0x4000 || t[k] < -0x4000) return -1;
    }
    for (int k = 9; k < 12; k++) {
        if (t[k] > 0x100000 || t[k] < -0x100000) return -1;
    }
    if (s_nmtx_last != 0xFFFFFFFFu && nmtx_same(s_nmtx[s_nmtx_last], t)) {
        nds_native_mtx_cur = s_nmtx[s_nmtx_last];
        return (int)s_nmtx_last;
    }
    /* every packet built since the last walk still names its ring entry: never wrap over one of them */
    if (s_nmtx_pending >= NMTX_RING) {
        g_nmtx_refused++;
        return -1;
    }
    s_nmtx_pending++;
    s_nmtx_last = (s_nmtx_last + 1u) & (NMTX_RING - 1u);
    memcpy(s_nmtx[s_nmtx_last], t, sizeof(t));
    nds_native_mtx_cur = s_nmtx[s_nmtx_last];
    if (s_nbase_key >> 24 == s_nmtx_last) s_nbase_key = 0xFFFFFFFFu;
    return (int)s_nmtx_last;
}

static inline void native_restore(void) {
    if (s_native_mv) {
        s_native_mv = 0;
        s_loaded_mtx_key = 0xFFFFFFFFu;
        if (gxq_queueing(1u)) {
            s_gxq[s_gxq_n++] = 0x15u;
        } else {
            *(vu32 *)0x04000454u = 0;
        }
    }
}

static void native_load_matrix(const s32 *m16) {
    if (gxq_queueing(17u)) {
        s_gxq[s_gxq_n++] = 0x16u;
        for (int k = 0; k < 16; k++) s_gxq[s_gxq_n++] = (u32)m16[k];
        return;
    }
    for (int k = 0; k < 16; k++) *(vu32 *)0x04000458u = (u32)m16[k];
}

#ifndef NDS_FACE_SCALE
#define NDS_FACE_SCALE 0
#endif
#ifndef NDS_FACE_ALIGN
#define NDS_FACE_ALIGN 0
#endif
#if NDS_FACE_ALIGN
__attribute__((aligned(NDS_FACE_ALIGN)))
#endif
#ifndef NDS_FACE_ITCM
#define NDS_FACE_ITCM 1   /* in ITCM: +0.3 fps corridor / long route in the A/B (2026-12-17) */
#endif
#if NDS_FACE_ITCM
ITCM_CODE
#endif
static void nds_native_face_z(const u32 *w, s16 forced_zp, int use_forced_zp) {
    u32 w0 = w[0];
    u32 mi = ((w0 >> 22) & 63u) | (((w0 >> 19) & 3u) << 6);
    int is_semi = (int)((w0 >> 21) & 1u);
    u16 clut = (u16)(w[1] >> 16), tpage = (u16)w[1];
    u32 kind = (w0 >> 15) & 3u;
    int tri = kind == 2u || (kind == 3u && !((w0 >> 17) & 1u));
    u32 z2, z3;
    u8 u[4], v[4];
    s16 vx[4], vy[4], vz[4];
    u8 cr, cg, cb;
    u32 poly_alpha = is_semi ? POLY_ALPHA(16) : POLY_ALPHA(31);
    int tex_alpha = 0;
    s32 m16[16];
    s16 zp;
    u32 k;
    u32 key;
    int need_mtx;

    if (!s_in_frame) return;
    if (s_nds_stats.poly_submitted + 1u >= NDS_3D_MAX_POLYS || s_nds_stats.vtx_submitted + 6u >= NDS_3D_MAX_VERTS) {
        s_nds_stats.poly_dropped_limit++;
        return;
    }
    {
        key = (mi << 24) | (((u32)(s_ofs_x - s_fb_x) & 0xFFFu) << 12) | ((u32)(s_ofs_y - s_fb_y) & 0xFFFu);
        if (key != s_nbase_key) {
            const s32 *m = s_nmtx[mi];
            s32 hh = m[12];
            s32 cx = (s32)(s16)(m[13] & 0xFFFF) + s_ofs_x - s_fb_x;
            s32 cy = (s32)(s16)((u32)m[13] >> 16) + s_ofs_y - s_fb_y;
            for (int i = 0; i < 3; i++) {
                s_nbase[i][0] = hh * m[i] + cx * m[6 + i];
                s_nbase[i][1] = hh * m[3 + i] + cy * m[6 + i];
                s_nbase[i][3] = m[6 + i] << 8;
            }
            s_nbase[3][0] = hh * m[9] + cx * m[11];
            s_nbase[3][1] = hh * m[10] + cy * m[11];
            s_nbase[3][3] = m[11] << 8;
            s_nbase_key = key;
#if NDS_FACE_SCALE
            {
                /* the camera matrix with its depth column equal to w, kept in position stack slot 1; each face then
                 * restores it and scales depth by its painter z (6 FIFO words instead of a 17-word 4x4 load) */
                s32 b16[16];
                for (int i = 0; i < 4; i++) {
                    b16[i * 4 + 0] = s_nbase[i][0];
                    b16[i * 4 + 1] = s_nbase[i][1];
                    b16[i * 4 + 2] = s_nbase[i][3];
                    b16[i * 4 + 3] = s_nbase[i][3];
                }
                native_load_matrix(b16);
                gx_cmd1(0x13u, 1u);
            }
#endif
        }
    }
    zp = use_forced_zp ? forced_zp : next_poly_z();
    need_mtx = (!s_native_mv || key != s_loaded_mtx_key || zp != s_loaded_zp);
    (void)m16;
    if (kind == 0u) {
        /* map model face: uv words behind the colour-list pointer, corners as x, y, z halfwords */
        extern u8 g_arena[];
        const u32 *col = (const u32 *)(g_arena + (w[2] & 0xFFFFFFu));
        z2 = col[0]; z3 = col[1];
        vx[0] = (s16)w[3]; vy[0] = (s16)(w[3] >> 16); vz[0] = (s16)w[4];
        vx[1] = (s16)(w[4] >> 16); vy[1] = (s16)w[5]; vz[1] = (s16)(w[5] >> 16);
        vx[2] = (s16)w[6]; vy[2] = (s16)(w[6] >> 16); vz[2] = (s16)w[7];
        vx[3] = (s16)(w[7] >> 16); vy[3] = (s16)w[8]; vz[3] = (s16)(w[8] >> 16);
    } else if (kind == 3u) {
        /* jointed model block face (native_model_game.inc): uv halfwords of the record, the block's vertex table, the index word */
        extern u8 g_arena[];
        const s16 *vt;
        u32 idx;
        if ((w0 >> 18) & 1u) {
            /* player mesh record (native_mesh_game.inc): uv / CLUT / tpage words in place */
            vt = (const s16 *)(g_arena + (w[1] & 0xFFFFFCu));
            idx = w[3];
            clut = (u16)(w[2] >> 16);
            tpage = (u16)(w[4] >> 16);
            z2 = (w[2] & 0xFFFFu) | ((w[4] & 0xFFFFu) << 16);
            z3 = (w[6] & 0xFFFFu) | (tri ? 0u : ((w[8] & 0xFFFFu) << 16));
        } else {
            const u16 *uv = (const u16 *)(g_arena + (w[2] & 0xFFFFFCu));
            vt = (const s16 *)(g_arena + (w[3] & 0xFFFFFCu));
            idx = w[4];
            z2 = (u32)uv[0] | ((u32)uv[1] << 16);
            z3 = (u32)uv[2] | (tri ? 0u : ((u32)uv[3] << 16));
        }
        for (k = 0; k < (tri ? 3u : 4u); k++) {
            const s16 *e = vt + ((idx >> (8u * k)) & 0xFFu) * 4u;
            vx[k] = e[0]; vy[k] = e[1]; vz[k] = e[2];
        }
    } else {
        /* terrain tile face (1 quad, 2 triangle): uv words in place, corners as x, z halfwords and one y */
        z2 = w[2]; z3 = w[8];
        for (k = 0; k < 4u; k++) {
            vx[k] = (s16)w[3 + k];
            vz[k] = (s16)(w[3 + k] >> 16);
            vy[k] = (s16)w[7];
        }
    }
    u[0] = (u8)z2; v[0] = (u8)(z2 >> 8); u[1] = (u8)(z2 >> 16); v[1] = (u8)(z2 >> 24);
    u[2] = (u8)z3; v[2] = (u8)(z3 >> 8); u[3] = (u8)(z3 >> 16); v[3] = (u8)(z3 >> 24);
    s_tpage_word = tpage;
    s_env.e[0] = (0xE1u << 24) | ((u32)tpage & 0x9FFu);
    {
        u8 umax = 0, vmin = 255, vmax = 0;
        int voff = 0, semi = 1;
        for (k = 0; k < (tri ? 3u : 4u); k++) {
            if (u[k] > umax) umax = u[k];
            if (v[k] < vmin) vmin = v[k];
            if (v[k] > vmax) vmax = v[k];
        }
        if (!ntex_bind(tpage, clut, umax, vmin, vmax, is_semi && (((tpage >> 5) & 1u) != 0u), s_env.e[1], &voff, &semi)) {
            s_nds_stats.poly_dropped_limit++;
            return;
        }
        if (voff) {
            for (k = 0; k < 4u; k++) v[k] = (u8)(v[k] - voff);
        }
        if (is_semi && !semi) {
            is_semi = 0;
            poly_alpha = POLY_ALPHA(31);
        } else if (is_semi) {
            tex_alpha = semi == 2;
        }
    }
    {
        u32 r5 = w0 & 31u, g5 = (w0 >> 5) & 31u, b5 = (w0 >> 10) & 31u;
        cr = mod_color((u8)((r5 << 3) | (r5 >> 2)), 1, 0);
        cg = mod_color((u8)((g5 << 3) | (g5 >> 2)), 1, 0);
        cb = mod_color((u8)((b5 << 3) | (b5 >> 2)), 1, 0);
    }
    if (is_semi && tex_alpha) {
        poly_alpha = ((((u32)tpage >> 5) & 3u) == 3u) ? POLY_ALPHA(12) : POLY_ALPHA(31);
    } else if (is_semi) {
        u32 abr = ((u32)tpage >> 5) & 3u;
        if (abr == 1u) {
            poly_alpha = POLY_ALPHA(10);
        } else if (abr == 2u) {
            cr = cg = cb = 0;
            poly_alpha = POLY_ALPHA(10);
        } else if (abr == 3u) {
            poly_alpha = POLY_ALPHA(6);
        }
    }
#if NDS_FACE_SCALE
    gx_cmd1(0x14u, 1u);
    if (gxq_queueing(4u)) {
        s_gxq[s_gxq_n++] = 0x1Bu; s_gxq[s_gxq_n++] = 4096u; s_gxq[s_gxq_n++] = 4096u; s_gxq[s_gxq_n++] = (u32)(s32)zp;
    } else {
        *(vu32 *)0x0400046Cu = 4096u; *(vu32 *)0x0400046Cu = 4096u; *(vu32 *)0x0400046Cu = (u32)(s32)zp;
    }
#else
#ifdef NDS_DIAG_NOGX
    /* diagnostic only (draws no map faces): the cost of the GX writes */
    s_nds_stats.poly_submitted++; g_native_faces++; return;
#endif
#ifndef NDS_DIAG_NOMTX
    if (need_mtx) {
        s32 z0 = ((s_nbase[0][3] >> 8) * (s32)zp) >> 4;
        s32 z1 = ((s_nbase[1][3] >> 8) * (s32)zp) >> 4;
        s32 z2 = ((s_nbase[2][3] >> 8) * (s32)zp) >> 4;
        s32 z3 = (s32)(((s64)s_nbase[3][3] * (s32)zp) >> 12);
        if (gxq_queueing(17u)) {
            u32 *q = &s_gxq[s_gxq_n];
            q[0] = 0x16u;
            q[1] = (u32)s_nbase[0][0]; q[2] = (u32)s_nbase[0][1]; q[3] = (u32)z0; q[4] = (u32)s_nbase[0][3];
            q[5] = (u32)s_nbase[1][0]; q[6] = (u32)s_nbase[1][1]; q[7] = (u32)z1; q[8] = (u32)s_nbase[1][3];
            q[9] = (u32)s_nbase[2][0]; q[10] = (u32)s_nbase[2][1]; q[11] = (u32)z2; q[12] = (u32)s_nbase[2][3];
            q[13] = (u32)s_nbase[3][0]; q[14] = (u32)s_nbase[3][1]; q[15] = (u32)z3; q[16] = (u32)s_nbase[3][3];
            s_gxq_n += 17u;
        } else {
            vu32 *r = (vu32 *)0x04000458u;
            *r = (u32)s_nbase[0][0]; *r = (u32)s_nbase[0][1]; *r = (u32)z0; *r = (u32)s_nbase[0][3];
            *r = (u32)s_nbase[1][0]; *r = (u32)s_nbase[1][1]; *r = (u32)z1; *r = (u32)s_nbase[1][3];
            *r = (u32)s_nbase[2][0]; *r = (u32)s_nbase[2][1]; *r = (u32)z2; *r = (u32)s_nbase[2][3];
            *r = (u32)s_nbase[3][0]; *r = (u32)s_nbase[3][1]; *r = (u32)z3; *r = (u32)s_nbase[3][3];
        }
        s_loaded_mtx_key = key;
        s_loaded_zp = zp;
    }
#endif
#endif
    s_native_mv = 1;
    glPolyFmt(poly_alpha | POLY_CULL_NONE | POLY_ID(is_semi ? 1 : 0) | POLY_DEPTH_TEST_LESS | POLY_MODULATION);
    glBegin(tri ? GL_TRIANGLES : GL_QUADS);
    glColor3b(cr, cg, cb);
    {
        static const u8 order[4] = {0, 1, 3, 2};
        static const u8 order3[3] = {0, 1, 2};
        const u8 *ord = tri ? order3 : order;
        for (k = 0; k < (tri ? 3u : 4u); k++) {
            u32 vi = ord[k];
            glTexCoord2t16(inttot16(u[vi]), inttot16(v[vi]));
            glVertex3v16(vx[vi], vy[vi], vz[vi]);
        }
    }
    s_nds_stats.vtx_submitted += tri ? 3u : 4u;
    s_nds_stats.quads_count++;
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
    g_native_faces++;
}

void nds_native_face(const u32 *w) {
    nds_native_face_z(w, 0, 0);
}

u32 g_dbg_semi[8], g_dbg_semi_last[8];   /* debug: textured semi polygons this frame by blend mode (0-3), opaque-demoted (4), 15bpp (5), untextured semi (6) */

static void submit_polygon(const u32 *words, u32 cmd) {
    native_restore();
    int is_quad = ((cmd >> 3) & 1u) != 0u;
    int is_gouraud = ((cmd >> 4) & 1u) != 0u;
    int is_textured = ((cmd >> 2) & 1u) != 0u;
    int is_semi = ((cmd >> 1) & 1u) != 0u;
    int is_raw = (cmd & 1u) != 0u;
    u32 nverts = is_quad ? 4u : 3u;
    u32 idx = 0;
    s16 sx[4], sy[4];
    u8 r[4], g[4], b[4];
    u8 u[4], v[4];
    u16 clut = 0, tpage = s_tpage_word;
    s16 z;
    u32 k;
    u32 poly_alpha = is_semi ? POLY_ALPHA(16) : POLY_ALPHA(31);
    int tex_alpha = 0;

    for (k = 0; k < nverts; k++) {
        u32 cword = (k == 0u || is_gouraud) ? words[idx++] : words[0];
        u32 xy = words[idx++];
        r[k] = mod_color((u8)(cword & 0xFFu), is_textured, is_raw);
        g[k] = mod_color((u8)((cword >> 8) & 0xFFu), is_textured, is_raw);
        b[k] = mod_color((u8)((cword >> 16) & 0xFFu), is_textured, is_raw);
        sx[k] = sext11(xy);
        sy[k] = sext11(xy >> 16);
        if (is_textured) {
            u32 uvw = words[idx++];
            u[k] = (u8)(uvw & 0xFFu);
            v[k] = (u8)((uvw >> 8) & 0xFFu);
            if (k == 0u) {
                clut = (u16)(uvw >> 16);
            } else if (k == 1u) {
                tpage = (u16)(uvw >> 16);
                s_tpage_word = tpage;
                s_env.e[0] = (0xE1u << 24) | ((u32)tpage & 0x9FFu);
            }
        }
    }

    if (s_nds_stats.poly_submitted + 1u >= NDS_3D_MAX_POLYS || s_nds_stats.vtx_submitted + 6u >= NDS_3D_MAX_VERTS) {
        s_nds_stats.poly_dropped_limit++;
        return;
    }
    if (!s_in_frame) {
        return;
    }


    /* the PS1 GPU skips a triangle whose vertices are more than 1023 apart in x or 511 in y (a quad is two
     * triangles, 0-1-2 and 1-3-2); near-plane geometry the GTE projected to the clamp limits draws nothing there */
    {
        int ok_a = tri_size_ok(sx[0], sy[0], sx[1], sy[1], sx[2], sy[2]);
        int ok_b = is_quad ? tri_size_ok(sx[1], sy[1], sx[3], sy[3], sx[2], sy[2]) : 0;
        if (!ok_a && !ok_b) {
            s_nds_stats.poly_dropped_limit++;
            return;
        }
        if (is_quad && !(ok_a && ok_b)) {
            /* keep only the drawable half: as a triangle 0-1-2 or 1-3-2 */
            if (!ok_a) {
                sx[0] = sx[3]; sy[0] = sy[3]; r[0] = r[3]; g[0] = g[3]; b[0] = b[3]; u[0] = u[3]; v[0] = v[3];
            }
            is_quad = 0;
            nverts = 3u;
        }
    }

    z = next_poly_z();
    if (is_textured) {
        u8 umax = 0, vmin = 255, vmax = 0;
        int voff = 0, semi = 1;
        for (k = 0; k < nverts; k++) {
            if (u[k] > umax) umax = u[k];
            if (v[k] < vmin) vmin = v[k];
            if (v[k] > vmax) vmax = v[k];
        }
        if (!ntex_bind(tpage, clut, umax, vmin, vmax, is_semi && (((tpage >> 5) & 1u) != 0u), s_env.e[1], &voff, &semi)) {
            /* no texture slot left this frame: drop the polygon rather than draw it as a white block */
            s_nds_stats.poly_dropped_limit++;
            return;
        }
        if (voff) {
            for (k = 0; k < nverts; k++) v[k] = (u8)(v[k] - voff);
        }
        if (is_semi && !semi) {
            /* no texel of this texture has the PS1 semi-transparency bit: the primitive draws opaque */
            is_semi = 0;
            poly_alpha = POLY_ALPHA(31);
            g_dbg_semi[4]++;
        } else if (is_semi) {
            tex_alpha = semi == 2;
            g_dbg_semi[((u32)tpage >> 5) & 3u]++;
            if ((((u32)tpage >> 7) & 3u) >= 2u) g_dbg_semi[5]++;
        }
    } else {
        if (is_semi) g_dbg_semi[6]++;
        ntex_unbind();
    }

    if (is_semi && tex_alpha) {
        /* additive blend with per-texel alpha (A3I5): bright texels show, dark ones let the background through */
        poly_alpha = ((((u32)tpage >> 5) & 3u) == 3u) ? POLY_ALPHA(12) : POLY_ALPHA(31);
    } else if (is_semi) {
        /* the PS1 blend modes (tpage bits 5-6) as DS alpha: 0 = B/2 + F/2, 1 = B + F (additive: a lighter
         * overlay), 2 = B - F (subtractive: darken the background), 3 = B + F/4 */
        u32 abr = ((u32)tpage >> 5) & 3u;
        if (abr == 1u) {
            poly_alpha = POLY_ALPHA(10);
        } else if (abr == 2u) {
            for (k = 0; k < nverts; k++) { r[k] = 0; g[k] = 0; b[k] = 0; }
            poly_alpha = POLY_ALPHA(10);
        } else if (abr == 3u) {
            poly_alpha = POLY_ALPHA(6);
        }
    }
    glPolyFmt(poly_alpha | POLY_CULL_NONE | POLY_ID(is_semi ? 1 : 0) | POLY_DEPTH_TEST_LESS | POLY_MODULATION);
    if (is_quad && !quad_convex(sx, sy)) {
        /* the DS rasterizes a quad as one polygon, so a concave or self-crossing quad (near-camera geometry after
         * perspective) draws wrong or not at all; the PS1 draws every quad as the triangles 0-1-2 and 1-3-2 */
        static const u8 tri_order[6] = {0, 1, 2, 1, 3, 2};
        glBegin(GL_TRIANGLES);
        for (k = 0; k < 6u; k++) {
            u32 vi = tri_order[k];
            glColor3b(r[vi], g[vi], b[vi]);
            if (is_textured) glTexCoord2t16(inttot16(u[vi]), inttot16(v[vi]));
            emit_gx_vtx(sx[vi], sy[vi], z);
        }
        glEnd();
        s_nds_stats.tris_count += 2u;
        s_nds_stats.poly_submitted += 2u;
        s_frame_dirty = 1;
        return;
    }
    glBegin(is_quad ? GL_QUADS : GL_TRIANGLES);
    if (!is_quad) {
        for (k = 0; k < 3u; k++) {
            glColor3b(r[k], g[k], b[k]);
            if (is_textured) glTexCoord2t16(inttot16(u[k]), inttot16(v[k]));
            emit_gx_vtx(sx[k], sy[k], z);
        }
        s_nds_stats.tris_count++;
    } else {
        static const u8 order[4] = {0, 1, 3, 2};
        for (k = 0; k < 4u; k++) {
            u32 vi = order[k];
            glColor3b(r[vi], g[vi], b[vi]);
            if (is_textured) glTexCoord2t16(inttot16(u[vi]), inttot16(v[vi]));
            emit_gx_vtx(sx[vi], sy[vi], z);
        }
        s_nds_stats.quads_count++;
    }
    glEnd();
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
}

#if NDS_SPRITE_AA
/* Only glyphs drawn in a frame whose dialogue box (an untextured subtractive rect 64-255 x 16-127: the map box is about 37 x 32, and a full-screen darkening rect is not one) came before them get
 * the pass: on the HUD gauge and digits it cost 2 fps in the corridor (15.95 vs 18.02), though it added about one polygon
 * per frame there (an extra translucent quad or the depth step it shifted; the cause is not understood). */
#ifndef NDS_DLG_DTCM
#define NDS_DLG_DTCM 1
#endif
#if NDS_DLG_DTCM
/* in DTCM (uncached, zero-initialised): a new initialised variable in main RAM shifted .data/.bss by 4 bytes and cost
 * 2 fps in the corridor (data cache line layout of the hot arrays behind it) */
DTCM_BSS static u32 s_dlg_tag;   /* frame_count + 1 of the last frame with a dialogue box */
#define DLG_SET() (s_dlg_tag = s_nds_stats.frame_count + 1u)
#define DLG_NOW() (s_dlg_tag == s_nds_stats.frame_count + 1u)
#else
static u32 s_dlg_frame = 0xFFFFFFFFu;
#define DLG_SET() (s_dlg_frame = s_nds_stats.frame_count)
#define DLG_NOW() (s_dlg_frame == s_nds_stats.frame_count)
#endif
#ifdef NDS_DATA_PAD
__attribute__((used)) u32 g_data_pad[NDS_DATA_PAD] = {1u};   /* layout experiment */
#endif
/* the second pass of small opaque sprites, kept out of line: inlined into submit_rect it cost ~2 fps in the corridor
 * (code layout of the hot rect path), though it adds about one polygon per frame there */
/* in ITCM: 1.6 KB of code in main RAM here moved the hot submit_polygon / native face code after it and cost 2 fps in
 * the corridor (instruction cache sets), whatever the pass itself did */
#ifndef NDS_AA_ITCM
#define NDS_AA_ITCM 1
#endif
#if NDS_AA_ITCM
__attribute__((section(".zitcm_last"), noinline))
#else
__attribute__((noinline))
#endif
static void sprite_aa_pass(s16 x, s16 y, s16 z, s32 w, s32 h, u32 u0, u32 v0, u8 r, u8 g, u8 b) {
#ifdef NDS_AA_EXP_NOP
    if (NDS_AA_EXP_NOP == 2) return;
    if (NDS_AA_EXP_NOP == 1) { s_nds_stats.poly_submitted++; return; }
#endif
    if (s_nds_stats.poly_submitted + 2u < NDS_MAX_POLYS && s_nds_stats.vtx_submitted + 8u < NDS_MAX_VERTS) {

        /* small opaque sprites (dialogue glyphs, HUD digits): the 320 -> 256 downscale samples every 1.25th texel
         * column, so a 1-texel stroke in the skipped column vanishes ("t" crossbars, the counters of "e" and "a").
         * A second, half-transparent copy sampled half a texel to the right puts those columns back at 50%. Its own
         * polygon ID keeps it drawing over the translucent dialogue box (same-ID translucent pixels are skipped). */
        const t16 offs = 8;    /* half a texel in 1/16 */
#ifdef NDS_AA_EXP_FMT
        glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(2) | POLY_DEPTH_TEST_LESS | POLY_MODULATION);
#else
        glPolyFmt(POLY_ALPHA(15) | POLY_CULL_NONE | POLY_ID(5) | POLY_DEPTH_TEST_EQUAL | POLY_MODULATION);
#endif
        glBegin(GL_QUADS);
        glColor3b(r, g, b);
        glTexCoord2t16((t16)(inttot16(u0) + offs), inttot16(v0));
        emit_gx_vtx(x, y, z);
        glTexCoord2t16((t16)(inttot16(u0 + w) + offs), inttot16(v0));
        emit_gx_vtx((s16)(x + w), y, z);
        glTexCoord2t16((t16)(inttot16(u0 + w) + offs), inttot16(v0 + h));
        emit_gx_vtx((s16)(x + w), (s16)(y + h), z);
        glTexCoord2t16((t16)(inttot16(u0) + offs), inttot16(v0 + h));
        emit_gx_vtx(x, (s16)(y + h), z);
        glEnd();
#ifndef NDS_AA_NOCOUNT
        s_nds_stats.poly_submitted++;
#endif
    }
}
#endif

#ifdef NDS_ITCM_PAD
/* layout experiment: ITCM code of the given size that never runs */
ITCM_CODE __attribute__((noinline, used)) void nds_itcm_pad(void) {
    __asm__ volatile(".rept " LIBNDS_STRINGIFY(NDS_ITCM_PAD) "; nop; .endr");
}
void (*volatile g_itcm_pad_ref)(void) = nds_itcm_pad;
#endif
#ifdef NDS_LAYOUT_PAD
/* layout experiment: unused code of the size of the sprite AA pass */
__attribute__((noinline, used)) void nds_layout_pad(volatile u32 *p) {
    for (int i = 0; i < NDS_LAYOUT_PAD; i++) p[i] = p[i + 1] * 3u + (u32)i;
}
#endif
static void submit_rect(const u32 *words, u32 cmd) {
    native_restore();
    int is_textured = ((cmd >> 2) & 1u) != 0u;
    int is_semi = ((cmd >> 1) & 1u) != 0u;
    int is_raw = (cmd & 1u) != 0u;
    u32 sz_code = (cmd >> 3) & 3u;
    u32 cword = words[0];
    s16 x = sext11(words[1]);
    s16 y = sext11(words[1] >> 16);
    s16 w = 0, h = 0;
    u8 u0 = 0, v0 = 0;
    u16 clut = 0;
    u32 idx = 2u;
    u8 r = mod_color((u8)(cword & 0xFFu), is_textured, is_raw);
    u8 g = mod_color((u8)((cword >> 8) & 0xFFu), is_textured, is_raw);
    u8 b = mod_color((u8)((cword >> 16) & 0xFFu), is_textured, is_raw);
    s16 z;
    u32 poly_alpha;

    if (is_textured) {
        u32 uvw = words[idx++];
        u0 = (u8)(uvw & 0xFFu);
        v0 = (u8)((uvw >> 8) & 0xFFu);
        clut = (u16)(uvw >> 16);
    }
    if (sz_code == 0u) {
        u32 wh = words[idx++];
        w = (s16)(wh & 0x3FFu);
        h = (s16)((wh >> 16) & 0x1FFu);
    } else if (sz_code == 1u) {
        w = 1; h = 1;
    } else if (sz_code == 2u) {
        w = 8; h = 8;
    } else {
        w = 16; h = 16;
    }

    if (w <= 0 || h <= 0) {
        return;
    }
    {
        /* scissor against the PS1 drawing area: rectangles are axis-aligned, so clip them exactly */
        s32 ax0 = (s32)x + s_ofs_x, ay0 = (s32)y + s_ofs_y;
        s32 ax1 = ax0 + w, ay1 = ay0 + h;
        s32 d;
        if (ax0 < s_clip_x0) { d = s_clip_x0 - ax0; ax0 += d; x = (s16)(x + d); u0 = (u8)(u0 + d); }
        if (ay0 < s_clip_y0) { d = s_clip_y0 - ay0; ay0 += d; y = (s16)(y + d); v0 = (u8)(v0 + d); }
        if (ax1 > s_clip_x1 + 1) ax1 = s_clip_x1 + 1;
        if (ay1 > s_clip_y1 + 1) ay1 = s_clip_y1 + 1;
        if (ax1 <= ax0 || ay1 <= ay0) {
            return;
        }
        w = (s16)(ax1 - ax0);
        h = (s16)(ay1 - ay0);
    }
    if (s_nds_stats.poly_submitted >= NDS_MAX_POLYS || s_nds_stats.vtx_submitted + 4u >= NDS_MAX_VERTS) {
        s_nds_stats.poly_dropped_limit++;
        return;
    }
    if (!s_in_frame) {
        return;
    }

    poly_alpha = POLY_ALPHA(31);
    if (is_semi) {
        if (!is_textured) {
            u8 abr = (u8)((s_tpage_word >> 5) & 3u);
            u8 maxc = r;
            if (g > maxc) maxc = g;
            if (b > maxc) maxc = b;
            if (abr == 2u) {
                u32 a;
                if (maxc == 0u) {
                    return;
                }
                r = 0;
                g = 0;
                b = 0;
#if NDS_SPRITE_AA
                { if (w >= 64 && w < 256 && h >= 16 && h < 128) DLG_SET();
#ifdef NDS_DLG_DEBUG
                  { extern u32 g_dlg_dbg; g_dlg_dbg = ((u32)w << 8) | (u32)(h & 255); }
#endif
                }   /* the dialogue box */
#endif
                a = (u32)(maxc >> 3);
                if (a == 0u) a = 1u;
                if (a > 31u) a = 31u;
                poly_alpha = POLY_ALPHA(a);
            } else if (abr == 1u) {
                u32 a;
                if (maxc == 0u) {
                    return;
                }
                a = (u32)(maxc >> 3);
                if (a == 0u) a = 1u;
                if (a > 31u) a = 31u;
                poly_alpha = POLY_ALPHA(a);
            } else {
                poly_alpha = POLY_ALPHA(16);
            }
        } else {
            poly_alpha = POLY_ALPHA(16);
        }
    }

    z = next_poly_z();
    if (is_textured) {
        u32 um = (u32)u0 + (u32)w - 1u;
        u32 vm = (u32)v0 + (u32)h - 1u;
        int voff = 0, semi = 1;
        int ok;
        ntex_set_prio(1);
        ok = ntex_bind(s_tpage_word, clut, (u8)(um > 255u ? 255u : um), v0, (u8)(vm > 255u ? 255u : vm),
                       is_semi && ((s_tpage_word >> 5) & 1u) != 0u, s_env.e[1], &voff, &semi);
        ntex_set_prio(0);
        if (!ok) {
            s_nds_stats.poly_dropped_limit++;
            return;
        }
        v0 = (u8)(v0 - voff);
        if (is_semi && !semi) {
            poly_alpha = POLY_ALPHA(31);
        } else if (is_semi && semi == 2) {
            poly_alpha = (((s_tpage_word >> 5) & 3u) == 3u) ? POLY_ALPHA(12) : POLY_ALPHA(31);
        }
    } else {
        ntex_unbind();
    }

    glPolyFmt(poly_alpha | POLY_CULL_NONE | POLY_ID(2) | POLY_DEPTH_TEST_LESS | POLY_MODULATION);
    glBegin(GL_QUADS);
    glColor3b(r, g, b);
    if (is_textured) glTexCoord2t16(inttot16(u0), inttot16(v0));
    emit_gx_vtx(x, y, z);

    if (is_textured) glTexCoord2t16(inttot16(u0 + w), inttot16(v0));
    emit_gx_vtx((s16)(x + w), y, z);

    if (is_textured) glTexCoord2t16(inttot16(u0 + w), inttot16(v0 + h));
    emit_gx_vtx((s16)(x + w), (s16)(y + h), z);

    if (is_textured) glTexCoord2t16(inttot16(u0), inttot16(v0 + h));
    emit_gx_vtx(x, (s16)(y + h), z);
    glEnd();

#if NDS_SPRITE_AA
#ifdef NDS_DLG_DEBUG
    if (is_textured && poly_alpha == POLY_ALPHA(31) && w <= 16 && h <= 16) { extern u32 g_aa_calls; if (DLG_NOW()) g_aa_calls++; }
#endif
    if (is_textured && poly_alpha == POLY_ALPHA(31) && w <= 16 && h <= 16 && DLG_NOW()) sprite_aa_pass(x, y, z, w, h, u0, v0, r, g, b);
#endif

    s_nds_stats.rects_count++;
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
}

static void submit_fill(u16 fx, u16 fy, u16 fw, u16 fh, u32 rgb) {
    native_restore();
    s16 z;
    s32 x0 = (s32)fx - s_fb_x, y0 = (s32)fy - s_fb_y;
    s32 x1 = x0 + fw, y1 = y0 + fh;
    if (s_nds_stats.poly_submitted >= NDS_MAX_POLYS || s_nds_stats.vtx_submitted + 4u >= NDS_MAX_VERTS) {
        s_nds_stats.poly_dropped_limit++;
        return;
    }
    z = next_poly_z();
    ntex_unbind();
    glPolyFmt(POLY_ALPHA(31) | POLY_CULL_NONE | POLY_ID(4) | POLY_DEPTH_TEST_LESS);
    glBegin(GL_QUADS);
    glColor3b((u8)rgb, (u8)(rgb >> 8), (u8)(rgb >> 16));
    glVertex3v16((v16)(x0 << 4), (v16)(y0 << 4), (v16)z);
    glVertex3v16((v16)(x1 << 4), (v16)(y0 << 4), (v16)z);
    glVertex3v16((v16)(x1 << 4), (v16)(y1 << 4), (v16)z);
    glVertex3v16((v16)(x0 << 4), (v16)(y1 << 4), (v16)z);
    glEnd();
    s_nds_stats.vtx_submitted += 4u;
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
}

static void submit_line_seg(s16 x0, s16 y0, u32 c0, s16 x1, s16 y1, u32 c1, int is_semi) {
    native_restore();
    s16 z;
    if (!s_in_frame || s_nds_stats.poly_submitted >= NDS_MAX_POLYS || s_nds_stats.vtx_submitted + 3u >= NDS_MAX_VERTS) {
        return;
    }
    z = next_poly_z();
    nds_gx_tex_format(0);
    glPolyFmt((is_semi ? POLY_ALPHA(16) : POLY_ALPHA(31)) | POLY_CULL_NONE | POLY_ID(3) | POLY_DEPTH_TEST_LESS);
    glBegin(GL_TRIANGLES);
    glColor3b(mod_color((u8)c0, 0, 0), mod_color((u8)(c0 >> 8), 0, 0), mod_color((u8)(c0 >> 16), 0, 0));
    emit_gx_vtx(x0, y0, z);
    glColor3b(mod_color((u8)c1, 0, 0), mod_color((u8)(c1 >> 8), 0, 0), mod_color((u8)(c1 >> 16), 0, 0));
    emit_gx_vtx(x1, y1, z);
    emit_gx_vtx(x1, (s16)(y1 + 1), z);
    glEnd();
    s_nds_stats.lines_count++;
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
}

/* ---- Console --------------------------------------------------------------- */

void nds_console_init(void) {
    if (!s_console_inited) {
        s_console_inited = 1;
        powerOn(POWER_ALL);
        lcdMainOnTop();
        videoSetModeSub(MODE_0_2D | DISPLAY_BG0_ACTIVE);
        setBrightness(1, 0);
        setBrightness(2, 0);
        if ((VRAM_C_CR & 0x87u) == (VRAM_ENABLE | VRAM_C_SUB_BG)) {
            vramSetBankC(VRAM_C_TEXTURE);
        }
        vramSetBankH(VRAM_H_SUB_BG);
        consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, 0, 1, false, true);
        BG_PALETTE_SUB[0] = RGB15(1, 2, 5);
        bgUpdate();
    }
    s_console_active = 1;
    REG_DISPCNT_SUB |= DISPLAY_BG0_ACTIVE;
}

int nds_console_is_active(void) {
    return s_console_active;
}

void nds_console_set_active(int active) {
    if (active && !s_console_inited) {
        nds_console_init();
        return;
    }
    s_console_active = active ? 1 : 0;
    if (active) {
        REG_DISPCNT_SUB |= DISPLAY_BG0_ACTIVE;
    } else {
        REG_DISPCNT_SUB &= ~DISPLAY_BG0_ACTIVE;
    }
}

/* ---- GPU Hardware Control & Frame Management ------------------------------- */

void nds_gpu_init(void) {
    if (s_gpu_inited) {
        return;
    }
    s_gpu_inited = 1;
#ifdef NDS_ITCM_PAD
    if (g_itcm_pad_ref == (void (*)(void))1) g_itcm_pad_ref();
#endif
    videoSetMode(MODE_0_3D);
    glInit();
    ntex_init();

    glEnable(GL_TEXTURE_2D | GL_BLEND | GL_ALPHA_TEST);
    glAlphaFunc(1);
    glClearColor(0, 0, 0, 31);
    glClearPolyID(63);
#if NDS_PACE_IRQ
    g_vblank_hook = pace_vblank;
#endif
    glClearDepth(GL_MAX_DEPTH);
    glViewport(0, 0, 255, 191);

    gpu_soft_reset();
    gpu_soft_install();
    nds_gpu_begin_frame();
}

void nds_gpu_begin_frame(void) {
    s_nds_stats.last_frame_polys = s_nds_stats.poly_submitted;
    s_nds_stats.last_frame_dropped = s_nds_stats.poly_dropped_limit;
#ifdef MML1_DEBUG_HUD
    { extern u32 g_acc_drop; g_acc_drop += s_nds_stats.poly_dropped_limit; }
#endif
    s_nds_stats.poly_submitted = 0;
    s_nds_stats.poly_dropped_limit = 0;
    s_nds_stats.vtx_submitted = 0;
    s_nds_stats.tris_count = 0;
    s_nds_stats.quads_count = 0;
    s_nds_stats.rects_count = 0;
    s_nds_stats.lines_count = 0;

    gx_cache_reset();
    {
        /* the matrices survive the swap: set them only when the framebuffer size changes (writing them right after
         * a swap would stall until the next vblank) */
        static u32 mtx_key = 0xFFFFFFFFu;
        u32 key = ((u32)s_fb_w << 16) | s_fb_h;
        if (key != mtx_key) {
            mtx_key = key;
            gxq_finish();
            glResetMatrixStack();
            glMatrixMode(GL_PROJECTION);
            glLoadIdentity();
            glOrthof32(0, (int)s_fb_w << 4, (int)s_fb_h << 4, 0, 0, 4 << 12);
            glMatrixMode(GL_MODELVIEW);
            glLoadIdentity();
        }
    }
    s_in_frame = 1;
    s_frame_dirty = 0;
}

#ifndef NDS_PACE
#define NDS_PACE 0
#endif
#if NDS_PACE_IRQ
static volatile int s_pace_req;
static volatile u32 s_pace_vb, s_pace_last;
extern void (*g_vblank_hook)(void);
extern void ntex_flush_issued(void);
/* adaptive cadence: the fastest of 2/3/4 vblanks per swap the scene holds. Up one step when 2 of the last 8 frames were
 * ready too late for it; down one step after 45 frames in a row that were ready a whole vblank early. */
static volatile u32 s_pace_ready;
static u32 s_pace_n = NDS_PACE_IRQ, s_pace_late, s_pace_win, s_pace_early, s_pace_prev;
u32 g_pace_n_hist[5];
static void pace_vblank(void) {
    u32 vb = ++s_pace_vb;
    if (s_pace_req && vb - s_pace_last >= s_pace_n - 1u) {
        GFX_FLUSH = 0;          /* swap at the next vblank */
#if defined(MML1_DEBUG_HUD) && defined(MML1_AUTOPILOT)
        { extern u32 g_ft_hist[32]; static u32 s_prev_fl; u32 d = vb - s_prev_fl; s_prev_fl = vb; if (vb >= 3600u && d < 600u) { g_ft_hist[d < 31u ? d : 31u]++; g_pace_n_hist[s_pace_n]++; } }
#endif
#if NDS_PACE_ADAPT
        {
            u32 need = s_pace_ready - s_pace_prev;   /* vblanks from the previous flush to this frame being ready */
            s_pace_prev = vb;
            if (need > s_pace_n - 1u) s_pace_late++;
            if (++s_pace_win >= 8u) { s_pace_win = 0; s_pace_late = 0; }
            if (s_pace_late >= NDS_PACE_UP && s_pace_n < 4u) { s_pace_n++; s_pace_late = 0; s_pace_win = 0; s_pace_early = 0; }
            if (s_pace_n > 2u && need + 1u <= s_pace_n - 2u) {
                if (++s_pace_early >= NDS_PACE_DOWN) { s_pace_n--; s_pace_early = 0; s_pace_late = 0; s_pace_win = 0; }
            } else {
                s_pace_early = 0;
            }
        }
#endif
        s_pace_last = vb + 1u;
        s_pace_req = 0;
        ntex_flush_issued();
        g_flush_deferred = 0;
    }
}
#endif
#if defined(MML1_DEBUG_HUD) && defined(MML1_AUTOPILOT)
extern u32 g_skipped_frames;
u32 g_ft_hist[32], g_ft_log[160][13], g_ft_n;
#include <stdio.h>
void nds_ft_dump(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < 32; i++) if (g_ft_hist[i]) fprintf(f, "H %d %u\n", i, (unsigned)g_ft_hist[i]);
#ifdef MML1_MEMCPY_PROF
    { extern uint32_t g_mcp_lr[256], g_mcp_n[256], g_mcp_b[256]; for (int i = 0; i < 256; i++) if (g_mcp_lr[i]) fprintf(f, "M %08x %u %u\n", (unsigned)g_mcp_lr[i], (unsigned)g_mcp_n[i], (unsigned)g_mcp_b[i]); }
#endif
    { extern u32 g_xa_pred_hits, g_xa_pred_bad, g_xa_pred_learn; fprintf(f, "X %u %u %u\n", (unsigned)g_xa_pred_hits, (unsigned)g_xa_pred_bad, (unsigned)g_xa_pred_learn); }
    for (u32 i = 0; i < g_ft_n; i++) { fprintf(f, "L"); for (int k = 0; k < 13; k++) fprintf(f, " %u", (unsigned)g_ft_log[i][k]); fprintf(f, "\n"); }
    fclose(f);
}
#endif
void nds_gpu_end_frame(void) {
    if (!s_in_frame) {
        return;
    }
    memcpy(g_dbg_semi_last, g_dbg_semi, sizeof(g_dbg_semi));
    memset(g_dbg_semi, 0, sizeof(g_dbg_semi));
    native_restore();
    ntex_before_flush();
    glClearColor((uint8_t)(s_clear_r >> 3), (uint8_t)(s_clear_g >> 3), (uint8_t)(s_clear_b >> 3), 31);
    gxq_finish();
#ifndef NDS_GX_HUD
#define NDS_GX_HUD 1
#endif
#if defined(MML1_DEBUG_HUD) && NDS_GX_HUD
    {
        /* GX health for the HUD: polygon / vertex RAM of this frame, the min free line buffer count (RDLINES, 0-46) and
         * the sticky DISP3DCNT bits 12 (line buffer underflow) and 13 (polygon/vertex RAM overflow), cleared by writing 1 */
        u16 c = GFX_CONTROL;
        g_gx_prams = GFX_POLYGON_RAM_USAGE;
        g_gx_vrams = GFX_VERTEX_RAM_USAGE;
        g_gx_rdl = GFX_RDLINES_COUNT & 63u;
        if (c & (1u << 12)) g_gx_underflows++;
        if (c & (1u << 13)) g_gx_overflows++;
        if (c & (3u << 12)) GFX_CONTROL = c;
    }
#endif
#ifdef NDS_SPIN_TEST
    { for (volatile int i = 0; i < NDS_SPIN_TEST; i++) { } }   /* threshold experiment: a fixed CPU cost per frame */
#endif
#if defined(MML1_DEBUG_HUD) && defined(MML1_AUTOPILOT)
    {
        /* frame-time log: vblanks between swaps (as the viewer sees them), from 60 s on; long ones listed */
        extern u32 nds_real_vblanks(void);
        extern void nds_ft_counters(u32 *o);
        extern void nds_ft_extra(u32 *o);
        static u32 s_ft_prev, s_ft_c[10];
        u32 c[10], vb = nds_real_vblanks(), dt = vb - s_ft_prev;
        s_ft_prev = vb;
        nds_ft_counters(c);
        nds_ft_extra(c + 6);
        { extern void nds_prof_frame(u32 vb); nds_prof_frame(dt); }
#ifdef MML1_MEMCPY_PROF
        { extern volatile int g_mcp_on; g_mcp_on = vb >= 5700u && vb < 7500u; }
#endif
        if (vb >= 3600u && dt < 600u) {
#if !NDS_PACE_IRQ
            g_ft_hist[dt < 31u ? dt : 31u]++;
#endif
            if (dt >= 6u && g_ft_n < 160u) {
                g_ft_log[g_ft_n][0] = vb; g_ft_log[g_ft_n][1] = dt; g_ft_log[g_ft_n][2] = s_nds_stats.poly_submitted;
                for (int k = 0; k < 10; k++) g_ft_log[g_ft_n][3 + k] = c[k] - s_ft_c[k];
                g_ft_n++;
            }
        }
        for (int k = 0; k < 10; k++) s_ft_c[k] = c[k];
    }
#endif
#if NDS_PACE
    {
        /* even pacing: at least NDS_PACE vblanks between swaps (GX swaps at the vblank after the flush), so a fast frame
         * right after a slow one does not show for a single vblank (bursty motion) */
        extern u32 nds_real_vblanks(void);
        static u32 s_last_flush_vb;
        u32 vb = nds_real_vblanks();
        if (vb - s_last_flush_vb < (u32)NDS_PACE) {
            while ((vb = nds_real_vblanks()) - s_last_flush_vb < (u32)NDS_PACE - 1u) swiWaitForVBlank();
        }
        s_last_flush_vb = vb + 1u;
    }
#endif
#if NDS_PACE_IRQ
    {
        int irq = enterCriticalSection();
        s_pace_ready = s_pace_vb;
        g_flush_deferred = 1;   /* set BEFORE s_pace_req so VBlank IRQ can never clear it prematurely */
        s_gxq_on = 1;
        ntex_after_flush();
        s_pace_req = 1;
        leaveCriticalSection(irq);
    }
#else
    { ST_BEGIN();
    glFlush(0);
    ST_END(3); }
    s_gxq_on = 1;
    ntex_after_flush();
#endif
    s_nds_stats.frame_count++;
    s_in_frame = 0;
}

/* Present the frame accumulated since the last flip. GX swaps at the next hardware vblank and keeps re-rendering the
 * last submitted scene until then, so frames are never shown half-built and nothing flickers between flips. */
/* Early flush: the game walks its ordering table right after the flip (PS1 order: VSync, PutDispEnv, DrawOTag), so a
 * flush at the flip makes that walk wait for the next vblank (the swap) once the RAM queue fills: up to a whole vblank
 * of CPU per frame. When the previous flip saw exactly one walk, the frame is flushed at the end of its walk instead
 * (the swap then happens during the game logic of the next frame). Anything drawn between that walk and the flip turns
 * the mode off for a while (it would show as a frame of its own). */
static u32 s_walks_this_flip, s_walks_prev_flip;
static int s_early_flushed;
static u32 s_early_off;
u32 g_early_flushes;

#ifndef NDS_EARLY_FLUSH
#define NDS_EARLY_FLUSH 1
#endif
static void nds_gpu_walk_done(void) {
    if (NDS_EARLY_FLUSH && s_walks_this_flip == 1u && s_walks_prev_flip == 1u && s_early_off == 0u && s_in_frame && s_frame_dirty) {
        nds_gpu_end_frame();
        nds_gpu_begin_frame();
        s_early_flushed = 1;
        g_early_flushes++;
    }
}

/* set by skip_this_walk: this flip's ordering table was walked without drawing */
static int s_skip_pending;

void nds_gpu_present(void) {
    int early = s_early_flushed;
    s_early_flushed = 0;
    s_walks_prev_flip = s_walks_this_flip;
    s_walks_this_flip = 0;
    if (s_early_off != 0u) s_early_off--;
    if (s_skip_pending) {
        /* a skipped frame: the game's full-screen clear (outside the ordering table) still marks the frame dirty, and
         * flushing it showed an empty 3D scene (a black frame) for one flip. Keep showing the last scene instead. */
        s_skip_pending = 0;
        if (s_nds_stats.poly_submitted == 0u) {
            s_frame_dirty = 0;
            return;
        }
    }
    if (!s_in_frame || !s_frame_dirty) {
        return;
    }
    if (early) {
        if (s_nds_stats.poly_submitted == 0u) {
            /* Only a full-screen clear happened after early flush: do NOT flush an empty black frame */
            s_frame_dirty = 0;
            return;
        }
        s_early_off = 120u;
    }
    nds_gpu_end_frame();
    nds_gpu_begin_frame();
}

int nds_gpu_frame_dirty(void) {
    return s_frame_dirty;
}

void nds_gpu_get_stats(NdsGpuStats *out) {
    if (out != NULL) {
        *out = s_nds_stats;
    }
}

/* ---- gpu_soft.h Implementation --------------------------------------------- */

void gpu_soft_reset(void) {
    memset(&s_soft_stats, 0, sizeof(s_soft_stats));
    memset(&s_display, 0, sizeof(s_display));
    s_display.display_off = 1;
    s_display.mode = 0x01;
    s_tpage_word = 0;
    s_ofs_x = 0;
    s_ofs_y = 0;
    s_clip_x0 = 0;
    s_clip_y0 = 0;
    s_clip_x1 = 1023;
    s_clip_y1 = 511;
    s_fb_w = 320;
    s_fb_h = 240;
    s_fb_x = 0;
    s_fb_y = 0;
    s_clear_r = 0;
    s_clear_g = 0;
    s_clear_b = 0;
    ntex_load_cancel();
    s_read_active = 0;
    s_gpuread_latch = 0;

    s_env.e[0] = 0xE1000000u;
    s_env.e[1] = 0xE2000000u;
    s_env.e[2] = 0xE3000000u;
    s_env.e[3] = 0xE407FFFFu;
    s_env.e[4] = 0xE5000000u;
    s_env.e[5] = 0xE6000000u;

    if (s_gpu_inited) {
        ntex_reset();
    }
    if (s_tap != NULL) {
        s_tap(GPU_SOFT_TAP_RESET, NULL, 0u, s_tap_user);
    }
}

void gpu_soft_env(GpuSoftEnv *out) {
    if (out != NULL) {
        *out = s_env;
    }
}

const u16 *gpu_soft_vram(void) {
    return NULL;
}

u32 gpu_soft_vram_hash(void) {
    return 0u;
}

int gpu_soft_read_vram(u32 x, u32 y, u32 w, u32 h, u16 *out) {
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)out;
    return 0;
}

/* Last function in ITCM (section .zitcm_last, placed after every other ITCM function by the linker script): the other ITCM
 * functions keep their addresses when this big one changes size. The corridor rate in melonDS swings by 2 fps with the
 * ITCM offset of the hot functions (a dead 32 byte function in front cost it), so edits here must not move them. */
#ifndef NDS_GP0_LAST
#define NDS_GP0_LAST 0
#endif
#ifndef NDS_GP0_ITCM
#define NDS_GP0_ITCM 1
#endif
#if !NDS_GP0_ITCM
/* main RAM: frees 10 KB of ITCM */
#elif NDS_GP0_LAST
__attribute__((section(".zitcm_last")))
#else
ITCM_CODE
#endif
u32 gpu_soft_gp0(const u32 *words, u32 count) {
    u32 i = 0;
    u32 cmds = 0;

    if (words == NULL || count == 0u) {
        return 0u;
    }

    if (ntex_load_active()) {
        u32 feed = ntex_load_feed(&words[i], count - i);
        i += feed;
        if (s_tap != NULL && feed != 0u) {
            s_tap(GPU_SOFT_TAP_GP0_DATA, words, feed, s_tap_user);
        }
    }

    while (i < count) {
        u32 w0 = words[i];
        u8 op = (u8)(w0 >> 24);

        if (op == 0x00u || (op >= 0x04u && op <= 0x1Eu) || op == 0xE0u || (op >= 0xE7u && op <= 0xEFu)) {
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 1u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.nops++;
            i++;
            cmds++;
        } else if (op == 0x01u) {
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 1u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.nops++;
            i++;
            cmds++;
        } else if (op == 0x1Fu) {
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 1u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.irqs++;
            s_display.irq = 1;
            i++;
            cmds++;
        } else if (op == 0x02u) {
            if (i + 3u > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 3u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.fills++;
            {
                u16 fx = (u16)(words[i + 1u] & 0x3FFu);
                u16 fy = (u16)((words[i + 1u] >> 16) & 0x1FFu);
                u16 fw = (u16)(words[i + 2u] & 0x3FFu);
                u16 fh = (u16)((words[i + 2u] >> 16) & 0x1FFu);
                int in_draw = fx >= (u16)s_clip_x0 && fy >= (u16)s_clip_y0 &&
                              fx <= (u16)s_clip_x1 && fy <= (u16)s_clip_y1;
                if (fw >= 200u && fh >= 180u &&
                    (fy == (u16)s_fb_y || (s_display.start_y == fy && s_display.start_x == fx))) {
                    /* a full-screen clear of the draw buffer: the GX rear plane */
                    s_clear_r = (u8)(w0 & 0xFFu);
                    s_clear_g = (u8)((w0 >> 8) & 0xFFu);
                    s_clear_b = (u8)((w0 >> 16) & 0xFFu);
                    s_nds_stats.last_clear_rgb = w0 & 0xFFFFFFu;
                    s_frame_dirty = 1;
                } else if (in_draw) {
                    /* a partial fill inside the draw buffer: an opaque rectangle in painter order */
                    submit_fill(fx, fy, fw, fh, w0);
                } else if (fw != 0u && fh != 0u) {
                    /* a fill elsewhere in VRAM changes texture data */
                    u16 c15 = (u16)(((w0 >> 3) & 0x1Fu) | (((w0 >> 11) & 0x1Fu) << 5) | (((w0 >> 19) & 0x1Fu) << 10));
                    ntex_fill(fx, fy, fw, fh, c15);
                }
            }
            i += 3u;
            cmds++;
        } else if (op >= 0xE1u && op <= 0xE6u) {
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 1u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.env++;
            s_env.e[op - 0xE1u] = w0;
            if (op == 0xE1u) {
                s_tpage_word = (u16)(w0 & 0x9FFu);
            } else if (op == 0xE3u) {
                s_clip_x0 = (s16)(w0 & 0x3FFu);
                s_clip_y0 = (s16)((w0 >> 10) & 0x3FFu);
            } else if (op == 0xE4u) {
                s_clip_x1 = (s16)(w0 & 0x3FFu);
                s_clip_y1 = (s16)((w0 >> 10) & 0x3FFu);
                /* a drawing area of (nearly) screen size is a new frame buffer origin; a smaller one is a scissor
                 * window inside the current frame (scrolling text boxes, menus) and only clips */
                if (s_clip_x1 - s_clip_x0 + 1 >= 240 && s_clip_y1 - s_clip_y0 + 1 >= 160) {
                    s_fb_x = s_clip_x0;
                    s_fb_y = s_clip_y0;
                }
                ntex_note_draw_area((u16)s_clip_x0, (u16)s_clip_y0, (u16)s_clip_x1, (u16)s_clip_y1);
            } else if (op == 0xE5u) {
                s_ofs_x = sext11(w0);
                s_ofs_y = sext11(w0 >> 11);
            }
            i++;
            cmds++;
        } else if (op >= 0x20u && op <= 0x3Fu) {
            u32 nverts = ((op >> 3) & 1u) ? 4u : 3u;
            u32 is_gouraud = (op >> 4) & 1u;
            u32 is_tex = (op >> 2) & 1u;
            u32 wlen = 1u + nverts * (1u + is_tex) + (is_gouraud ? (nverts - 1u) : 0u);
            if (i + wlen > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], wlen, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.polygons++;
            if (is_tex) s_soft_stats.textured++;
            submit_polygon(&words[i], op);
            i += wlen;
            cmds++;
        } else if (op >= 0x40u && op <= 0x5Fu) {
            int is_poly = ((op >> 3) & 1u) != 0u;
            int is_gouraud = ((op >> 4) & 1u) != 0u;
            int is_semi = ((op >> 1) & 1u) != 0u;
            u32 wlen;
            if (!is_poly) {
                wlen = is_gouraud ? 4u : 3u;
                if (i + wlen > count) {
                    s_soft_stats.overrun++;
                    break;
                }
                if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], wlen, s_tap_user);
                submit_line_seg(sext11(words[i + 1u]), sext11(words[i + 1u] >> 16), w0,
                                sext11(words[i + (is_gouraud ? 3u : 2u)]),
                                sext11(words[i + (is_gouraud ? 3u : 2u)] >> 16),
                                is_gouraud ? words[i + 2u] : w0, is_semi);
                i += wlen;
            } else {
                u32 j = i + 1u;
                while (j < count && (words[j] & 0xF000F000u) != 0x50005000u) {
                    j++;
                }
                if (j >= count) {
                    s_soft_stats.overrun++;
                    break;
                }
                wlen = (j - i) + 1u;
                if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], wlen, s_tap_user);
                i += wlen;
            }
            s_soft_stats.commands++;
            s_soft_stats.lines++;
            cmds++;
        } else if (op >= 0x60u && op <= 0x7Fu) {
            u32 is_tex = (op >> 2) & 1u;
            u32 sz_code = (op >> 3) & 3u;
            u32 wlen = 2u + is_tex + (sz_code == 0u ? 1u : 0u);
            if (i + wlen > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], wlen, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.rects++;
            if (is_tex) s_soft_stats.textured++;
            submit_rect(&words[i], op);
            i += wlen;
            cmds++;
        } else if (op >= 0x80u && op <= 0x9Fu) {
            if (i + 4u > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 4u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.transfers++;
            ntex_move((u16)(words[i + 1u] & 0x3FFu), (u16)((words[i + 1u] >> 16) & 0x1FFu),
                      (u16)(words[i + 2u] & 0x3FFu), (u16)((words[i + 2u] >> 16) & 0x1FFu),
                      (u16)(((words[i + 3u] - 1u) & 0x3FFu) + 1u), (u16)((((words[i + 3u] >> 16) - 1u) & 0x1FFu) + 1u));
            i += 4u;
            cmds++;
        } else if (op >= 0xA0u && op <= 0xBFu) {
            if (i + 3u > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 3u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.transfers++;
            s_nds_stats.tex_uploads++;

            ntex_load_begin((u16)(words[i + 1u] & 0x3FFu),
                            (u16)((words[i + 1u] >> 16) & 0x1FFu),
                            (u16)(((words[i + 2u] - 1u) & 0x3FFu) + 1u),
                            (u16)((((words[i + 2u] >> 16) - 1u) & 0x1FFu) + 1u));
            i += 3u;
            cmds++;

            if (ntex_load_active() && i < count) {
                const u32 *dstart = &words[i];
                u32 feed = ntex_load_feed(dstart, count - i);
                i += feed;
                if (s_tap && feed != 0u) s_tap(GPU_SOFT_TAP_GP0_DATA, dstart, feed, s_tap_user);
            }
        } else if (op >= 0xC0u && op <= 0xDFu) {
            u16 rw, rh;
            if (i + 3u > count) {
                s_soft_stats.overrun++;
                break;
            }
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 3u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.transfers++;
            rw = (u16)(((words[i + 2u] - 1u) & 0x3FFu) + 1u);
            rh = (u16)((((words[i + 2u] >> 16) - 1u) & 0x1FFu) + 1u);
            s_read_x = (u16)(words[i + 1u] & 0x3FFu);
            s_read_y = (u16)((words[i + 1u] >> 16) & 0x1FFu);
            s_read_w = rw;
            s_read_cx = 0;
            s_read_cy = 0;
            s_read_words_left = ((u32)rw * (u32)rh + 1u) >> 1;
            s_read_active = (s_read_words_left > 0u);
            i += 3u;
            cmds++;
        } else {
            if (s_tap) s_tap(GPU_SOFT_TAP_GP0_CMD, &words[i], 1u, s_tap_user);
            s_soft_stats.commands++;
            s_soft_stats.unknown++;
            i++;
            cmds++;
        }
    }
    return cmds;
}

void gpu_soft_gp1(u32 word) {
    u8 cmd = (u8)(word >> 24);
    u32 arg = word & 0xFFFFFFu;

    if (s_tap != NULL) {
        s_tap(GPU_SOFT_TAP_GP1, &word, 1u, s_tap_user);
    }

    switch (cmd) {
        case 0x00u:
            gpu_soft_reset();
            break;
        case 0x01u:
            ntex_load_cancel();
            s_read_active = 0;
            break;
        case 0x02u:
            s_display.irq = 0;
            break;
        case 0x03u:
            s_display.display_off = (u8)(arg & 1u);
            break;
        case 0x04u:
            s_display.dma_dir = (u8)(arg & 3u);
            break;
        case 0x05u:
            s_display.start_x = (u16)(arg & 0x3FFu);
            s_display.start_y = (u16)((arg >> 10) & 0x1FFu);
            /* PS1 display flip (PutDispEnv): everything drawn since the previous flip is the frame that becomes visible now. */
            nds_gpu_present();
            break;
        case 0x06u:
            s_display.hrange_x1 = (u16)(arg & 0xFFFu);
            s_display.hrange_x2 = (u16)((arg >> 12) & 0xFFFu);
            break;
        case 0x07u:
            s_display.vrange_y1 = (u16)(arg & 0x3FFu);
            s_display.vrange_y2 = (u16)((arg >> 10) & 0x3FFu);
            break;
        case 0x08u:
            s_display.mode = (u8)(arg & 0x7Fu);
            {
                u8 hres = (u8)(arg & 3u);
                u16 new_w = (arg & 0x40u) ? 368u : (hres == 0u ? 256u : hres == 1u ? 320u : 512u);
                u16 new_h = (arg & 0x04u) ? 480u : 240u;
                if (new_w != s_fb_w || new_h != s_fb_h) {
                    s_fb_w = new_w;
                    s_fb_h = new_h;
                }
            }
            break;
        case 0x10u:
            if ((arg & 7u) >= 2u && (arg & 7u) <= 5u) {
                s_gpuread_latch = s_env.e[(arg & 7u) - 1u] & 0xFFFFFFu;
            } else if ((arg & 7u) == 7u) {
                s_gpuread_latch = 2u;
            }
            break;
        default:
            s_soft_stats.gp1_unknown++;
            break;
    }
}

u32 gpu_soft_status(void) {
    u32 st = s_env.e[0] & 0x7FFu;
    st |= ((u32)(s_env.e[5] & 1u)) << 11;
    st |= ((u32)(s_env.e[5] & 2u)) << 11;
    st |= ((u32)s_display.mode & 0x7Fu) << 16;
    if (s_display.display_off) st |= (1u << 23);
    if (s_display.irq) st |= (1u << 24);
    st |= (1u << 26) | (1u << 27) | (1u << 28);
    st |= ((u32)s_display.dma_dir & 3u) << 29;
    return st;
}

u32 gpu_soft_gpuread(void) {
    if (s_read_active && s_read_words_left > 0u) {
        u32 v = 0;
        int half;
        for (half = 0; half < 2; half++) {
            u16 px = ntex_read_pixel((u16)((s_read_x + s_read_cx) & 1023u), (u16)((s_read_y + s_read_cy) & 511u));
            v |= (u32)px << (half * 16);
            if (++s_read_cx >= s_read_w) {
                s_read_cx = 0;
                s_read_cy++;
            }
        }
        s_read_words_left--;
        if (s_read_words_left == 0u) {
            s_read_active = 0;
        }
        if (s_tap) s_tap(GPU_SOFT_TAP_READ, &v, 1u, s_tap_user);
        return v;
    }
    return s_gpuread_latch;
}

void gpu_soft_display(GpuSoftDisplay *out) {
    if (out != NULL) {
        *out = s_display;
    }
}

int gpu_soft_xfer_pending(void) {
    return ntex_load_active();
}

void gpu_soft_stats(GpuSoftStats *out) {
    if (out != NULL) {
        *out = s_soft_stats;
    }
}

void gpu_soft_stats_reset(void) {
    memset(&s_soft_stats, 0, sizeof(s_soft_stats));
}

void gpu_soft_set_tap(GpuSoftTap tap, void *user) {
    s_tap = tap;
    s_tap_user = user;
}

void gpu_soft_sink(const u32 *words, u32 count, void *user) {
    (void)user;
    if (s_tap != NULL) {
        s_tap(GPU_SOFT_TAP_OT_PACKET, NULL, count, s_tap_user);
    }
    (void)gpu_soft_gp0(words, count);
}

void gpu_soft_install(void) {
    gpu_set_prim_sink(gpu_soft_sink, NULL);
}

/* ---- Diagnostic Test Scene via Real PS1 ClearOTagR -> DrawOTag -> GX ------- */

#include "psyq/libgpu.h"
#include "psyq/libgte.h"
#include "runtime.h"

void nds_gpu_draw_test_scene(u32 frame_idx) {
    /* Allocate OT + prims in ps1ram scratch area [0x801F0000 .. 0x801F4000] */
    u32 *ot = (u32 *)ps1_to_host(0x801F0000u);
    POLY_F4 *bg = (POLY_F4 *)ps1_to_host(0x801F0800u);
    POLY_G3 *tri = (POLY_G3 *)ps1_to_host(0x801F0900u);
    POLY_F4 *floor_q = (POLY_F4 *)ps1_to_host(0x801F0C00u);
    DRAWENV env;
    s32 a = (s32)((frame_idx * 42u) & 4095u);
    s32 c = cosLerp((s16)(a << 3));
    s32 s = sinLerp((s16)(a << 3));
    int i;

    memset(&env, 0, sizeof(env));
    SetDefDrawEnv(&env, 0, 0, 320, 240);
    env.isbg = 1;
    env.r0 = 8;
    env.g0 = 16;
    env.b0 = 40;
    PutDrawEnv(&env);

    ClearOTagR(ot, 16);

    /* Perspective floor quad (OT backmost) */
    setPolyF4(floor_q);
    setRGB0(floor_q, 48, 112, 192);
    setXY4(floor_q, 60, 155, 260, 155, 16, 224, 304, 224);
    addPrim(&ot[14], floor_q);

    /* Rotating translucent Mega Man Refractor crystal (4 Gouraud faces) */
    for (i = 0; i < 4; i++) {
        POLY_G3 *f = &tri[i];
        s32 x1 = 160 + (((i == 0 ? 48 : i == 1 ? 0 : i == 2 ? -48 : 0) * c -
                         (i == 0 ? 0 : i == 1 ? 26 : i == 2 ? 0 : -26) * s) >> 12);
        s32 x2 = 160 + (((i == 0 ? 0 : i == 1 ? -48 : i == 2 ? 0 : 48) * c -
                         (i == 0 ? 26 : i == 1 ? 0 : i == 2 ? -26 : 0) * s) >> 12);
        u8 shade = (u8)(64 + ((i * 36) & 63));
        u16 g1 = ((u16)shade + 32u) * 2u;

        setPolyG3(f);
        setSemiTrans(f, 0);
        setRGB0(f, 192, 255, 255);
        setRGB1(f, (u8)(shade * 2u), (u8)(g1 > 255u ? 255u : g1), 255);
        setRGB2(f, 40, 96, 240);
        setXY3(f, 160, (i < 2) ? 46 : 168, (s16)x1, 108, (s16)x2, 108);
        addPrim(&ot[6 - i], f);
    }

    /* HUD accent bar (OT frontmost) */
    setPolyF4(bg);
    setSemiTrans(bg, 1);
    setRGB0(bg, 40, 160, 255);
    setXY4(bg, 16, 16, 304, 16, 16, 32, 304, 32);
    addPrim(&ot[1], bg);

    DrawOTag(&ot[15]);
}

/* ClearOTagR (linked in with -Wl,--wrap=ClearOTagR): the same reverse chain as libgpu.c's, written as plain words.
 * libgpu.c builds every link with setaddr/setlen (a read-modify-write each), which was ~2% of a 3D frame for the game's
 * 4096-entry table. Same CPU-time charge, same words: ot[0] the terminator, ot[i] -> ot[i - 1], all with length 0. */
void pc_cpu_time_charge(u32 decicycles);
u32 *__real_ClearOTagR(u32 *ot, s32 n);
u32 *__wrap_ClearOTagR(u32 *ot, s32 n) {
    extern u8 g_arena[];
    uintptr_t off = (uintptr_t)ot - (uintptr_t)g_arena;
    u32 link;
    s32 i;
    if (n < 2 || (off & 3u) != 0u || (uintptr_t)ot < (uintptr_t)g_arena || off >= 0x01000000u) {
        return __real_ClearOTagR(ot, n);   /* the checked path (and its fatal messages) */
    }
    pc_cpu_time_charge(2380u + (u32)n * 10u);
    ot[0] = 0x00FFFFFFu;
    link = (u32)off;
    for (i = 1; i < n; i++) {
        ot[i] = link;
        link += 4u;
    }
    return ot;
}

/* gpu_walk_ot (linked in with -Wl,--wrap=gpu_walk_ot): gpu_classic.c's walk without its per-link division and with the
 * DS sink called directly; any link or length it would reject goes back to the checked walk, which reports it. */
u32 __real_gpu_walk_ot(const u32 *ot);
/* Skip rendering when behind (NDS_SKIP_BEHIND = vblanks): when the previous game frame took longer than that many real
 * vblanks, this frame's ordering table is walked for its VRAM transfers and environment only (no polygon reaches GX, no
 * texture is bound or uploaded). Nothing gets flushed, and GX keeps showing the last scene. Never two frames in a row. */
#ifndef NDS_SKIP_BEHIND
#define NDS_SKIP_BEHIND 0   /* off: a skipped frame holds the last image for an extra frame (uneven motion), measured worse on screen */
#endif
#ifndef NDS_XA_SYNC_SKIP
#define NDS_XA_SYNC_SKIP 1  /* during XA streaming (cutscenes/voice), skip at most 1-in-2 renders when behind 30 Hz so visuals stay locked to audio */
#endif
#ifndef NDS_FTB_BATCH
#define NDS_FTB_BATCH 0     /* batch consecutive opaque native faces front-to-back at one painter depth to skip per-face 4x4 matrix loads */
#endif
u32 g_skipped_frames;
#if NDS_SKIP_BEHIND || NDS_XA_SYNC_SKIP
u32 nds_real_vblanks(void);
int nds_spu_cd_streaming(void);
static __attribute__((noinline)) u32 walk_skip(const u32 *ot, u32 size) {
    extern u8 g_arena[];
    uintptr_t off = (uintptr_t)ot - (uintptr_t)g_arena;
    u32 delivered = 0, steps = 0;
    for (;;) {
        u32 tag = *(const u32 *)(g_arena + off);
        u32 len = tag >> 24;
        u32 next = tag & 0xFFFFFFu;
        if (len != 0u) {
            if (off + 4u + 4u * len > size) break;
            const u32 *pw = (const u32 *)(g_arena + off) + 1;
            u32 cmd = pw[0] >> 24;
            if (!((len == 9u || len == 7u) && (cmd >> 4) == 0xFu) && !(cmd >= 0x20u && cmd < 0x80u) && cmd != 0x02u) {
                (void)gpu_soft_gp0(pw, len);
            }
            delivered++;
        }
        if (next == 0xFFFFFFu || next >= size || (next & 3u) != 0u || ++steps > (size >> 2)) break;
        off = next;
    }
    return delivered;
}
static __attribute__((noinline)) int skip_this_walk(void) {
    static u32 s_prev_vb;
    static int s_skipped_prev;
    static int s_xa_was;
    u32 vb = nds_real_vblanks();
    u32 dt = vb - s_prev_vb;
    int skip = 0;
    s_prev_vb = vb;
#if NDS_XA_SYNC_SKIP
    if (s_walks_this_flip == 1u) {
        static s32 s_xa_debt;
        if (nds_spu_cd_streaming()) {
            if (!s_xa_was || dt >= 30u) {
                s_xa_was = 1;
                s_xa_debt = 0;
            } else {
                if (dt > 2u) {
                    s_xa_debt += (s32)dt - 2;
                    if (s_xa_debt > 4) s_xa_debt = 4;
                } else if (s_xa_debt > 0) {
                    s_xa_debt--;
                }
                if (s_xa_debt >= 2 && !s_skipped_prev) {
                    skip = 1;
                    s_xa_debt -= 2;
                }
            }
        } else {
            s_xa_was = 0;
            s_xa_debt = 0;
        }
    }
#endif
#if NDS_SKIP_BEHIND
    if (!skip && s_walks_this_flip == 1u && !s_skipped_prev && dt > (u32)NDS_SKIP_BEHIND && dt < 60u) skip = 1;
#endif
    s_skipped_prev = skip;
    if (skip) { g_skipped_frames++; s_skip_pending = 1; }
    return skip;
}
#endif
#if NDS_FTB_BATCH
#define FTB_RUN_MAX 512u
static const u32 *s_ftb_run[FTB_RUN_MAX];
static __attribute__((noinline)) void flush_ftb_run(u32 n) {
    s16 band_zp = next_poly_z();
    u32 i = n;
    while (i-- > 0u) {
        nds_native_face_z(s_ftb_run[i], band_zp, 1);
    }
    /* Restore tpage state of the last face in forward OT order */
    {
        const u32 *last = s_ftb_run[n - 1u];
        u32 w0 = last[0];
        u32 kind = (w0 >> 15) & 3u;
        u16 tp = (kind == 3u && ((w0 >> 18) & 1u)) ? (u16)(last[4] >> 16) : (u16)last[1];
        s_tpage_word = tp;
        s_env.e[0] = (0xE1u << 24) | ((u32)tp & 0x9FFu);
    }
}
#endif
ITCM_CODE u32 __wrap_gpu_walk_ot(const u32 *ot) {
    extern u8 g_arena[], g_arena_end[];
    const u32 size = (u32)(g_arena_end - g_arena) & ~3u;
    uintptr_t off = (uintptr_t)ot - (uintptr_t)g_arena;
    u32 delivered = 0, steps = 0;
#if NDS_FTB_BATCH
    u32 run_n = 0;
#endif
    s_nmtx_pending = 0; /* the walk consumes every packet built since the last one */
    s_walks_this_flip++;
    if ((uintptr_t)ot < (uintptr_t)g_arena || off >= size || (off & 3u) != 0u || s_tap != NULL) {
        u32 d = __real_gpu_walk_ot(ot);
        nds_gpu_walk_done();
        return d;
    }
#if NDS_SKIP_BEHIND || NDS_XA_SYNC_SKIP
    if (skip_this_walk()) return walk_skip(ot, size);
#endif
    for (;;) {
        u32 tag = *(const u32 *)(g_arena + off);
        u32 len = tag >> 24;
        u32 next = tag & 0xFFFFFFu;
        if (len != 0u) {
            if (off + 4u + 4u * len > size) {
#if NDS_FTB_BATCH
                if (run_n) { flush_ftb_run(run_n); run_n = 0; }
#endif
                u32 d = __real_gpu_walk_ot(ot);
                nds_gpu_walk_done();
                return d;
            }
            const u32 *pw = (const u32 *)(g_arena + off) + 1;
            if ((len == 9u || len == 7u) && (pw[0] >> 28) == 0xFu) {
#if NDS_FTB_BATCH
                if (!((pw[0] >> 21) & 1u)) {
                    s_ftb_run[run_n++] = pw;
                    if (run_n >= FTB_RUN_MAX) { flush_ftb_run(run_n); run_n = 0; }
                } else {
                    if (run_n) { flush_ftb_run(run_n); run_n = 0; }
                    nds_native_face(pw);
                }
#else
                nds_native_face(pw);
#endif
            } else {
#if NDS_FTB_BATCH
                if (run_n) { flush_ftb_run(run_n); run_n = 0; }
#endif
                (void)gpu_soft_gp0(pw, len);
            }
            delivered++;
        }
        if (next == 0xFFFFFFu) {
#if NDS_FTB_BATCH
            if (run_n) { flush_ftb_run(run_n); run_n = 0; }
#endif
            nds_gpu_walk_done();
            return delivered;
        }
        if (next >= size || (next & 3u) != 0u || ++steps > (size >> 2)) {
#if NDS_FTB_BATCH
            if (run_n) { flush_ftb_run(run_n); run_n = 0; }
#endif
            u32 d = __real_gpu_walk_ot(ot);
            nds_gpu_walk_done();
            return d;
        }
        off = next;
    }
}
