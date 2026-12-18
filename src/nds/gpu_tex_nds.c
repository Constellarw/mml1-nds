#include "gpu_tex_nds.h"

#include "nds_sdk.h"
void nds_gx_tex_format(u32 v);
void nds_gx_pal_format(u32 v);
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* See gpu_tex_nds.h for the design. */

#define TILE_W 64u
#define TILE_H 16u
#define TILE_HW (TILE_W * TILE_H)          /* 1024 halfwords = 2 KiB */
#define TILES_X 16u
#define TILES_Y 32u
#define REGIONS 32u                         /* 64 x 256 pixel regions: 16 columns x 2 rows */

/* a unit is 4 KiB: 32 rows (a band) of a 4bpp page. An entry holds a run of bands, as many as the polygons that use it
 * sample (v range), times the width: 4bpp 1, 8bpp 2, 15bpp n units a band. */
#define SLOTS_PER_HALF 128u
#define SLOT_BYTES 0x800u
#define BAND_ROWS 16u
#define LCD_TEX_BASE 0x06800000u            /* A, B, C, D are contiguous in LCD mode */
#define LCD_PAL_BASE 0x06890000u            /* F, G are contiguous in LCD mode */
#define PAL_HALF_BYTES 0x4000u

#define PAL4_ENTRIES 384u                   /* 384 x 32 B = 12 KiB */
#define PAL8_ENTRIES 8u                     /* 8 x 512 B = 4 KiB, after the 4bpp pool */
#define PAL8_BASE (PAL4_ENTRIES * 32u)
#define PAL4_PROBE 16u

typedef struct {
    u8 valid;
    u8 head;      /* first slot of an entry */
    u8 owner;     /* head slot index this slot belongs to */
    u8 cx, cy, tp, nslots;
    u8 nw;        /* width in 64-texel regions (15bpp n) or the 4bpp/8bpp page's 1/2 */
    u8 vh;        /* bands held: (first << 4) | last, 16-row bands 0..15 */
    u16 clut;     /* tp 3 only: the CLUT the texel alphas come from */
    u32 gen;
    u32 age;
    u32 frame;
    u32 cons_frame; /* last frame a consolidation of this page into one hull entry was tried from this entry */
} TexSlot;

typedef struct {
    u16 clut;
    u8 valid;
    u8 t0;        /* entry 0 is 0x0000: index 0 transparent */
    u32 gen;
    u32 age;
    u32 frame;
} PalEntry;

static u16 *s_tile[TILES_X * TILES_Y];
static u32 s_region_gen[REGIONS];
static u32 s_global_gen;

static TexSlot s_ts[2][SLOTS_PER_HALF];
static PalEntry s_p4[2][PAL4_ENTRIES];
static PalEntry s_p8[2][PAL8_ENTRIES];
static u32 s_age;
static u32 s_frame = 1;
static int s_back;            /* half the frame being built uses */
static int s_back_lcd;        /* back half banks are mapped to LCD right now */
static int s_swap_pending;    /* a glFlush was issued and the swap may not have happened yet */
static volatile u32 s_hw_vb;
static u32 s_flush_vb;

static NdsTexStats s_st;
static u32 s_frame_tex_overflow, s_frame_pal_overflow;
#ifdef MML1_DEBUG_HUD
#define DBGC(x) x
#else
#define DBGC(x)
#endif
#ifdef MML1_DEBUG_HUD
u32 g_acc_to, g_acc_smax;
#ifdef MML1_AUTOPILOT
static char s_odump[12288];
#else
static char s_odump[4];
#endif
static u32 s_odump_len, s_odump_n;
void nds_tex_odump(const char *path) { FILE *f = fopen(path, "w"); if (f) { fwrite(s_odump, 1, s_odump_len, f); fclose(f); } }
u32 g_acc_p4max, g_acc_p8max, g_acc_p4o, g_acc_p8o;
u32 g_dbg_p4used, g_dbg_p8used, g_dbg_p4o, g_dbg_p8o, g_dbg_p4o_f, g_dbg_p8o_f;
#endif

/* framebuffer rectangles (draw areas of at least 256x200): never shadowed */
static u16 s_fb[2][4];
static int s_fb_n;
static u32 s_fb_drop;

/* LoadImage state */
static int s_ld_active;
static u16 s_ld_x, s_ld_y, s_ld_w, s_ld_h, s_ld_cx, s_ld_cy;
static u32 s_ld_idx, s_ld_total;

/* last bind */
static u32 s_lb_key = 0xFFFFFFFFu, s_lb_gen, s_lb_frame;
static int s_lb_voff, s_lb_semi;
static u32 s_lb_tex, s_lb_pal;

/* deferred flush (NDS_PACE_IRQ in gpu_nds.c): the frame's SWAP_BUFFERS is written from this IRQ on the cadence */
volatile int g_flush_deferred;
void (*g_vblank_hook)(void);
static void on_hw_vblank(void) {
    s_hw_vb++;
    if (g_vblank_hook) g_vblank_hook();
}
void ntex_flush_issued(void) { s_flush_vb = s_hw_vb; }

static inline u32 tile_index(u32 x, u32 y) {
    return ((y & 511u) >> 4) * TILES_X + ((x & 1023u) >> 6);
}

static inline u32 region_index(u32 x, u32 y) {
    return ((y & 511u) >> 8) * 16u + ((x & 1023u) >> 6);
}

static inline int in_fb(u32 x, u32 y) {
    int i;
    for (i = 0; i < s_fb_n; i++) {
        if (x >= s_fb[i][0] && x < s_fb[i][2] && y >= s_fb[i][1] && y < s_fb[i][3]) {
            return 1;
        }
    }
    return 0;
}

/* VRAM banks E (64 KiB) and I (16 KiB) in LCD mode are otherwise unused: the first 40 shadow tiles live there, so the
 * PS1 VRAM shadow costs that much less main RAM (16/32-bit accesses only, as everything here does). */
#define VTILE_E_BASE 0x06880000u
#define VTILE_I_BASE 0x068A0000u
#define VTILES_E 32u
#define VTILES 40u
static u8 s_vtile_used[VTILES];

static int is_vtile(const u16 *t) {
    uintptr_t a = (uintptr_t)t;
    return (a >= VTILE_E_BASE && a < VTILE_E_BASE + VTILES_E * TILE_HW * 2u) ||
           (a >= VTILE_I_BASE && a < VTILE_I_BASE + (VTILES - VTILES_E) * TILE_HW * 2u);
}

#ifndef NDS_VTILES
#define NDS_VTILES 1
#endif

static u16 *vtile_alloc(void) {
    u32 i;
    if (!NDS_VTILES) return NULL;
    for (i = 0; i < VTILES; i++) {
        if (!s_vtile_used[i]) {
            s_vtile_used[i] = 1;
            return (u16 *)(i < VTILES_E ? VTILE_E_BASE + i * TILE_HW * 2u
                                        : VTILE_I_BASE + (i - VTILES_E) * TILE_HW * 2u);
        }
    }
    return NULL;
}

static u16 *tile_alloc(u32 ti) {
    u16 *t = s_tile[ti];
    if (t == NULL) {
        t = vtile_alloc();
        if (t != NULL) {
            u32 *w = (u32 *)t, k;
            for (k = 0; k < TILE_HW / 2u; k++) w[k] = 0;
            s_tile[ti] = t;
            s_st.tiles_alloc++;
            return t;
        }
        t = (u16 *)malloc(TILE_HW * 2u);
        if (t == NULL) {
            s_st.tiles_failed++;
            return NULL;
        }
        memset(t, 0, TILE_HW * 2u);
        s_tile[ti] = t;
        s_st.tiles_alloc++;
    }
    return t;
}

static inline void bump_region(u32 r) {
    s_region_gen[r]++;
    s_global_gen++;
    s_st.region_mask |= 1u << r;
}

u16 ntex_read_pixel(u16 x, u16 y) {
    const u16 *t = s_tile[tile_index(x, y)];
    return t ? t[((y & 15u) << 6) | (x & 63u)] : 0u;
}

static inline void write_pixel(u32 x, u32 y, u16 px) {
    u32 ti;
    u16 *t;
    x &= 1023u;
    y &= 511u;
    if (s_fb_n && in_fb(x, y)) {
        s_fb_drop++;
        return;
    }
    ti = tile_index(x, y);
    t = s_tile[ti];
    if (t == NULL) {
        if (px == 0u) {
            return;
        }
        t = tile_alloc(ti);
        if (t == NULL) {
            return;
        }
    }
    t[((y & 15u) << 6) | (x & 63u)] = px;
}

/* ---- banks ---------------------------------------------------------------- */

static void map_half_tex(int half) {
    if (half == 0) {
        vramSetBankA(VRAM_A_TEXTURE_SLOT0);
        vramSetBankB(VRAM_B_TEXTURE_SLOT1);
        vramSetBankF(VRAM_F_TEX_PALETTE_SLOT0);
    } else {
        vramSetBankC(VRAM_C_TEXTURE_SLOT2);
        vramSetBankD(VRAM_D_TEXTURE_SLOT3);
        vramSetBankG(VRAM_G_TEX_PALETTE_SLOT1);
    }
}

static void map_half_lcd(int half) {
    if (half == 0) {
        vramSetBankA(VRAM_A_LCD);
        vramSetBankB(VRAM_B_LCD);
        vramSetBankF(VRAM_F_LCD);
    } else {
        vramSetBankC(VRAM_C_LCD);
        vramSetBankD(VRAM_D_LCD);
        vramSetBankG(VRAM_G_LCD);
    }
}

/* Uploads requested while the swap is still pending are queued and run once it has happened (at a later bind or
 * at the latest before the next flush), so building a frame never waits for the hardware vblank. */
typedef struct {
    u8 kind;      /* 0 page, 1 palette */
    u8 slot, cx, cy, tp, n, vh;
    u16 clut;
    u32 off, ncolors;
} PendingUpload;

#define PENDING_MAX 96u
static PendingUpload s_pend[PENDING_MAX];
static u32 s_pend_n;

static void upload_page(int half, u32 slot, u8 cx, u8 cy, u8 tp, u8 n, u8 vh, u16 clut);
static void upload_pal(int half, u32 off, u16 clut, u32 ncolors);

static inline int swap_done(void) {
    return !s_swap_pending || (!g_flush_deferred && s_hw_vb != s_flush_vb && !(GFX_STATUS & (1u << 27)));
}

/* The back half may be written only once the 3D engine has stopped reading it: after the swap that followed the
 * last flush (the half was the shown one until then). */
static void ensure_back_lcd(void);

static void run_pending(void) {
    u32 i;
    if (s_pend_n == 0u) {
        return;
    }
    ensure_back_lcd();
    for (i = 0; i < s_pend_n; i++) {
        PendingUpload *p = &s_pend[i];
        if (p->kind == 0u) {
            upload_page(s_back, p->slot, p->cx, p->cy, p->tp, p->n, p->vh, p->clut);
        } else {
            upload_pal(s_back, p->off, p->clut, p->ncolors);
        }
    }
    s_pend_n = 0;
}

static void queue_page(u32 slot, u8 cx, u8 cy, u8 tp, u8 n, u8 vh, u16 clut) {
    if (s_back_lcd || swap_done()) {
        run_pending();
        ensure_back_lcd();
        upload_page(s_back, slot, cx, cy, tp, n, vh, clut);
        return;
    }
    if (s_pend_n >= PENDING_MAX) {
        run_pending();
        upload_page(s_back, slot, cx, cy, tp, n, vh, clut);
        return;
    }
    s_pend[s_pend_n].kind = 0;
    s_pend[s_pend_n].slot = (u8)slot;
    s_pend[s_pend_n].cx = cx;
    s_pend[s_pend_n].cy = cy;
    s_pend[s_pend_n].tp = tp;
    s_pend[s_pend_n].n = n;
    s_pend[s_pend_n].vh = vh;
    s_pend[s_pend_n].clut = clut;
    s_pend_n++;
}

static void queue_pal(u32 off, u16 clut, u32 ncolors) {
    if (s_back_lcd || swap_done()) {
        run_pending();
        ensure_back_lcd();
        upload_pal(s_back, off, clut, ncolors);
        return;
    }
    if (s_pend_n >= PENDING_MAX) {
        run_pending();
        upload_pal(s_back, off, clut, ncolors);
        return;
    }
    s_pend[s_pend_n].kind = 1;
    s_pend[s_pend_n].off = off;
    s_pend[s_pend_n].clut = clut;
    s_pend[s_pend_n].ncolors = ncolors;
    s_pend_n++;
}

static void ensure_back_lcd(void) {
    if (s_back_lcd) {
        return;
    }
    if (s_swap_pending) {
        if (g_flush_deferred) {
            s_st.swap_waits++;
            while (g_flush_deferred) swiWaitForVBlank();
        }
        if (s_hw_vb == s_flush_vb || (GFX_STATUS & (1u << 27))) {
            s_st.swap_waits++;
            while (s_hw_vb == s_flush_vb) {
                swiWaitForVBlank();
            }
            while (GFX_STATUS & (1u << 27)) {
            }
        }
        s_swap_pending = 0;
    }
    map_half_lcd(s_back);
    s_back_lcd = 1;
}

static inline u32 *slot_lcd(int half, u32 slot) {
    return (u32 *)(LCD_TEX_BASE + ((u32)half * SLOTS_PER_HALF + slot) * SLOT_BYTES);
}

static inline u16 *pal_lcd(int half, u32 off) {
    return (u16 *)(LCD_PAL_BASE + (u32)half * PAL_HALF_BYTES + off);
}

/* ---- init / reset ---------------------------------------------------------- */

void ntex_reset(void) {
    u32 i;
    memset(s_ts, 0, sizeof(s_ts));
    memset(s_p4, 0, sizeof(s_p4));
    memset(s_p8, 0, sizeof(s_p8));
    for (i = 0; i < REGIONS; i++) {
        s_region_gen[i]++;
    }
    s_global_gen++;
    s_lb_key = 0xFFFFFFFFu;
    s_ld_active = 0;
}

void ntex_init(void) {
    u32 i;
    irqSet(IRQ_VBLANK, on_hw_vblank);
    irqEnable(IRQ_VBLANK);
    for (i = 0; i < TILES_X * TILES_Y; i++) {
        if (s_tile[i] != NULL) {
            if (!is_vtile(s_tile[i])) free(s_tile[i]);
            s_tile[i] = NULL;
        }
    }
    memset(s_vtile_used, 0, sizeof(s_vtile_used));
    memset(&s_st, 0, sizeof(s_st));
    map_half_lcd(0);
    map_half_lcd(1);
    memset((void *)LCD_TEX_BASE, 0, 4u * 128u * 1024u);
    memset((void *)LCD_PAL_BASE, 0, 2u * PAL_HALF_BYTES);
    map_half_tex(0);
    map_half_tex(1);
    vramSetBankE(VRAM_E_LCD); /* shadow tiles (tile_alloc) */
    vramSetBankI(VRAM_I_LCD);
    s_back = 0;
    s_back_lcd = 0;
    s_swap_pending = 0;
    s_fb_n = 0;
    ntex_reset();
}

void ntex_note_draw_area(u16 x0, u16 y0, u16 x1, u16 y1) {
    int i;
    if (x1 < x0 || y1 < y0 || (u32)(x1 - x0 + 1u) < 256u || (u32)(y1 - y0 + 1u) < 200u) {
        return;
    }
    for (i = 0; i < s_fb_n; i++) {
        if (s_fb[i][0] == x0 && s_fb[i][1] == y0) {
            s_fb[i][2] = (u16)(x1 + 1u);
            s_fb[i][3] = (u16)(y1 + 1u);
            return;
        }
    }
    if (s_fb_n < 2) {
        i = s_fb_n++;
    } else {
        s_fb[0][0] = s_fb[1][0];
        s_fb[0][1] = s_fb[1][1];
        s_fb[0][2] = s_fb[1][2];
        s_fb[0][3] = s_fb[1][3];
        i = 1;
    }
    s_fb[i][0] = x0;
    s_fb[i][1] = y0;
    s_fb[i][2] = (u16)(x1 + 1u);
    s_fb[i][3] = (u16)(y1 + 1u);
}

/* ---- transfers -------------------------------------------------------------- */

void ntex_load_begin(u16 x, u16 y, u16 w, u16 h) {
    s_ld_x = x;
    s_ld_y = y;
    s_ld_w = w;
    s_ld_h = h;
    s_ld_cx = 0;
    s_ld_cy = 0;
    s_ld_idx = 0;
    s_ld_total = (u32)w * (u32)h;
    s_ld_active = s_ld_total != 0u;
    s_st.load_images++;
}

int ntex_load_active(void) {
    return s_ld_active;
}

void ntex_load_cancel(void) {
    s_ld_active = 0;
}

u32 ntex_load_feed(const u32 *words, u32 max_words) {
    /* span-wise: a span is the rest of the current image row inside one 64-pixel tile row */
    const u16 *src = (const u16 *)words;
    u32 avail = max_words * 2u;
    u32 hw = 0;
    u32 regions = 0;

    while (hw < avail && s_ld_idx < s_ld_total) {
        u32 x = (u32)(s_ld_x + s_ld_cx) & 1023u;
        u32 y = (u32)(s_ld_y + s_ld_cy) & 511u;
        u32 span = 64u - (x & 63u);
        u32 k;
        if (span > (u32)(s_ld_w - s_ld_cx)) span = (u32)(s_ld_w - s_ld_cx);
        if (span > avail - hw) span = avail - hw;
        if (span > s_ld_total - s_ld_idx) span = s_ld_total - s_ld_idx;

        if (s_fb_n && in_fb(x, y)) {
            s_fb_drop += span;
        } else {
            u32 ti = tile_index(x, y);
            u16 *t = s_tile[ti];
            if (t == NULL) {
                for (k = 0; k < span; k++) {
                    if (src[hw + k] != 0u) {
                        t = tile_alloc(ti);
                        break;
                    }
                }
            }
            if (t != NULL) {
                /* copy and compare: a reload of identical texels (the game re-sends its CLUTs every frame) does not
                 * bump the region, so nothing that samples it is re-uploaded or rebound */
                u16 *d = t + (((y & 15u) << 6) | (x & 63u));
                const u16 *sp = src + hw;
                u32 diff = 0;
                k = 0;
                if ((((uintptr_t)d | (uintptr_t)sp) & 3u) == 0u) {
                    u32 *d32 = (u32 *)d;
                    const u32 *s32 = (const u32 *)sp;
                    u32 n32 = span >> 1, i;
                    for (i = 0; i < n32; i++) {
                        u32 nv = s32[i];
                        diff |= d32[i] ^ nv;
                        d32[i] = nv;
                    }
                    k = n32 << 1;
                }
                for (; k < span; k++) {
                    diff |= (u32)(d[k] ^ sp[k]);
                    d[k] = sp[k];
                }
                if (diff) regions |= 1u << region_index(x, y);
            }
        }
        hw += span;
        s_ld_idx += span;
        s_ld_cx = (u16)(s_ld_cx + span);
        if (s_ld_cx >= s_ld_w) {
            s_ld_cx = 0;
            s_ld_cy++;
        }
    }
    while (regions) {
        u32 r = (u32)__builtin_ctz(regions);
        regions &= regions - 1u;
        bump_region(r);
    }
    if (s_ld_idx >= s_ld_total) {
        s_ld_active = 0;
    }
    return (hw + 1u) >> 1;
}

static void bump_rect(u16 x0, u16 y0, u16 w, u16 h) {
    u32 i, j;
    for (j = 0; j < h;) {
        u32 y = (u32)(y0 + j) & 511u;
        for (i = 0; i < w;) {
            u32 x = (u32)(x0 + i) & 1023u;
            bump_region(region_index(x, y));
            i += 64u - (x & 63u);
        }
        j += 256u - (y & 255u);
    }
}

void ntex_move(u16 sx, u16 sy, u16 dx, u16 dy, u16 w, u16 h) {
    u32 i, j;
    s_st.move_images++;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            write_pixel(dx + i, dy + j, ntex_read_pixel((u16)((sx + i) & 1023u), (u16)((sy + j) & 511u)));
        }
    }
    bump_rect(dx, dy, w, h);
}

void ntex_fill(u16 x, u16 y, u16 w, u16 h, u16 color15) {
    u32 i, j;
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            write_pixel(x + i, y + j, color15);
        }
    }
    bump_rect(x, y, w, h);
}

/* ---- texture slots ----------------------------------------------------------- */

static u32 page_gen(u8 cx, u8 cy, u8 n) {
    u32 g = 0, k;
    for (k = 0; k < n; k++) {
        g += s_region_gen[(u32)cy * 16u + ((cx + k) & 15u)];
    }
    return g;
}

/* PS1 texture window (GP0 E2): the texels of the window rectangle, w x h with w = 8 << (n >> 5), h = 8 << (vh >> 5), from
 * page texel (8 * (n & 31), 8 * (vh & 31)), as a small texture the DS repeats in s and t like the PS1 wraps u and v. */
static void upload_window(int half, u32 slot, u8 cx, u8 cy, u8 tp, u8 n, u8 vh) {
    u16 *d = (u16 *)slot_lcd(half, slot);
    const u32 w = 8u << (n >> 5), h = 8u << (vh >> 5), ox = (u32)(n & 31u) * 8u, oy = (u32)(vh & 31u) * 8u;
    const u32 bx = (u32)cx * 64u, by = (u32)cy * 256u;
    u32 x, y;
    for (y = 0; y < h; y++) {
        const u16 vy = (u16)((by + ((oy + y) & 255u)) & 511u);
        if (tp == 4u) {
            for (x = 0; x < w; x += 4u) {
                u32 q = 0, k;
                for (k = 0; k < 4u; k++) {
                    u32 u = (ox + x + k) & 255u;
                    u16 wd = ntex_read_pixel((u16)((bx + (u >> 2)) & 1023u), vy);
                    q |= (u32)((wd >> ((u & 3u) * 4u)) & 15u) << (k * 4u);
                }
                *d++ = (u16)q;
            }
        } else if (tp == 5u) {
            for (x = 0; x < w; x += 2u) {
                u32 q = 0, k;
                for (k = 0; k < 2u; k++) {
                    u32 u = (ox + x + k) & 255u;
                    u16 wd = ntex_read_pixel((u16)((bx + (u >> 1)) & 1023u), vy);
                    q |= (u32)((wd >> ((u & 1u) * 8u)) & 255u) << (k * 8u);
                }
                *d++ = (u16)q;
            }
        } else {
            for (x = 0; x < w; x++) {
                u16 c = ntex_read_pixel((u16)((bx + ((ox + x) & 255u)) & 1023u), vy);
                *d++ = c ? (u16)(c | 0x8000u) : 0u;
            }
        }
    }
    s_st.tex_uploads++;
    s_st.tex_upload_bytes += w * h * (tp == 4u ? 1u : tp == 5u ? 2u : 4u) / 2u;
}

static void upload_page(int half, u32 slot, u8 cx, u8 cy, u8 tp, u8 n, u8 vh, u16 clut) {
    u32 *dst = slot_lcd(half, slot);
    if (tp >= 4u) {
        upload_window(half, slot, cx, cy, tp, n, vh);
        return;
    }
    u32 band, r, k;
    const u32 r0 = (u32)(vh >> 4) * BAND_ROWS, r1 = ((u32)(vh & 15u) + 1u) * BAND_ROWS;
    u32 bytes = (r1 - r0) * (tp == 0u ? 128u : tp == 1u || tp == 3u ? 256u : 128u * n);

    if (tp == 3u) {
        /* A3I5 from a 4bpp page: index in bits 0-4, alpha (bits 5-7) from the CLUT colour's brightness, so an additive
         * PS1 blend (B + F) becomes a blend that shows bright texels and lets dark ones through */
        u8 amap[16];
        u16 x0 = (u16)((u32)(clut & 0x3Fu) << 4), y0 = (u16)((clut >> 6) & 0x1FFu);
        u8 *d8 = (u8 *)dst;
        for (k = 0; k < 16u; k++) {
            u16 c = ntex_read_pixel((u16)((x0 + k) & 1023u), y0);
            u32 mx = c & 31u, g5 = (c >> 5) & 31u, b5 = (c >> 10) & 31u;
            if (g5 > mx) mx = g5;
            if (b5 > mx) mx = b5;
            amap[k] = (u8)((((mx * 7u + 15u) / 31u) << 5) | k);
        }
        for (r = r0; r < r1; r++) {
            const u16 *t = s_tile[((u32)cy * 16u + (r >> 4)) * TILES_X + cx];
            u16 *dd = (u16 *)(d8 + (r - r0) * 256u);
            if (t) {
                t += (r & 15u) * 64u;
                for (k = 0; k < 64u; k++) {
                    u16 w = t[k];
                    /* 16-bit VRAM writes: two output texels at a time */
                    dd[2u * k] = (u16)(amap[w & 15u] | ((u16)amap[(w >> 4) & 15u] << 8));
                    dd[2u * k + 1u] = (u16)(amap[(w >> 8) & 15u] | ((u16)amap[w >> 12] << 8));
                }
            } else {
                for (k = 0; k < 128u; k++) dd[k] = 0;
            }
        }
    } else if (tp == 0u) {
        /* 4bpp: 256 texels = 64 halfwords a row, one region; a tile is 16 whole rows of the slot */
        for (band = r0 >> 4; band < (r1 >> 4); band++) {
            const u32 *t = (const u32 *)s_tile[((u32)cy * 16u + band) * TILES_X + cx];
            u32 *d = dst + (band - (r0 >> 4)) * (TILE_HW / 2u);
            if (t) {
                for (k = 0; k < TILE_HW / 2u; k++) d[k] = t[k];
            } else {
                for (k = 0; k < TILE_HW / 2u; k++) d[k] = 0;
            }
        }
    } else if (tp == 1u) {
        /* 8bpp: 256 texels = 128 halfwords a row, regions cx and cx+1 side by side */
        for (r = r0; r < r1; r++) {
            u32 *d = dst + (r - r0) * 64u;
            for (k = 0; k < 2u; k++) {
                const u32 *t = (const u32 *)s_tile[((u32)cy * 16u + (r >> 4)) * TILES_X + ((cx + k) & 15u)];
                u32 *dd = d + k * 32u;
                u32 m;
                if (t) {
                    t += (r & 15u) * 32u;
                    for (m = 0; m < 32u; m++) dd[m] = t[m];
                } else {
                    for (m = 0; m < 32u; m++) dd[m] = 0;
                }
            }
        }
    } else {
        /* 15bpp: 64 * n texels a row from n regions; 0x0000 stays transparent, everything else opaque */
        u16 *d16 = (u16 *)dst;
        for (r = r0; r < r1; r++) {
            for (k = 0; k < n; k++) {
                const u16 *t = s_tile[((u32)cy * 16u + (r >> 4)) * TILES_X + ((cx + k) & 15u)];
                u16 *dd = d16 + (r - r0) * 64u * n + k * 64u;
                u32 m;
                if (t) {
                    t += (r & 15u) * 64u;
                    for (m = 0; m < 64u; m++) {
                        u16 px = t[m];
                        dd[m] = px ? (u16)(px | 0x8000u) : 0u;
                    }
                } else {
                    for (m = 0; m < 64u; m++) dd[m] = 0;
                }
            }
        }
    }
    s_st.tex_uploads++;
    s_st.tex_upload_bytes += bytes;
}

#ifndef NDS_TEX_RESERVE
#define NDS_TEX_RESERVE 1
#endif
static u32 clut_gen(u16 clut, u32 ncolors);
static u32 s_last_over_frame = 0x80000000u;   /* last frame the pool ran out */
static u32 s_last_frame_units;                /* units used in the previous frame: triggers proactive consolidation */

/* Per-page band mask tracker (4bpp & 8bpp): eliminates intra-frame sub-band duplication
 * without bridging large unused band gaps (e.g. bands 0..1 + 5..6 stay 4 units, not 8). */
typedef struct {
    u16 cur_mask;
    u16 prev_mask;
    u32 cur_frame, prev_frame;
} PageHull;
static PageHull s_hull[2][32];

static inline void hull_record(u8 cx, u8 cy, u8 tp, u8 vh_orig) {
    PageHull *h = &s_hull[tp][(u32)cy * 16u + cx];
    u32 lo = (u32)(vh_orig >> 4), hi = (u32)(vh_orig & 15u);
    u16 bits = (u16)(((2u << hi) - (1u << lo)) & 0xFFFFu);
    if (h->cur_frame != s_frame) {
        h->prev_mask = h->cur_mask;
        h->prev_frame = h->cur_frame;
        h->cur_mask = bits;
        h->cur_frame = s_frame;
    } else {
        h->cur_mask |= bits;
    }
}

/* Compute the contiguous cluster in mask containing [req_lo..req_hi] (strictly adjacent bands, 0 gap waste). */
static inline void mask_cluster(u16 mask, u32 req_lo, u32 req_hi, u32 *out_lo, u32 *out_hi) {
    u32 lo = req_lo, hi = req_hi;
    while (lo > 0u && (mask & (1u << (lo - 1u)))) lo--;
    while (hi < 15u && (mask & (1u << (hi + 1u)))) hi++;
    *out_lo = lo;
    *out_hi = hi;
}

static inline u16 hull_recent_mask(u8 cx, u8 cy, u8 tp) {
    const PageHull *h = &s_hull[tp][(u32)cy * 16u + cx];
    u16 m = 0;
    if (h->cur_frame != 0u && s_frame - h->cur_frame <= 4u) m |= h->cur_mask;
    if (h->prev_frame != 0u && s_frame - h->prev_frame <= 4u) m |= h->prev_mask;
    return m;
}

static void preframe_defrag(void) {
    TexSlot *ts = s_ts[s_back];
    u32 i;
    for (i = 0; i < SLOTS_PER_HALF; i++) {
        TexSlot *e = &ts[i];
        if (!e->valid || !e->head) continue;
        if (s_frame - e->frame > 4u) {
            u32 k, n = e->nslots;
            for (k = i; k < i + n && k < SLOTS_PER_HALF; k++) {
                ts[k].valid = 0;
                ts[k].head = 0;
            }
            continue;
        }
        /* If an entry is smaller than its contiguous band cluster (or overlaps another entry of the same page),
         * invalidate it before s_frame starts so the first polygon allocates one clean cluster block. */
        if (e->tp < 2u) {
            u16 m = hull_recent_mask(e->cx, e->cy, e->tp);
            u32 elo = (u32)(e->vh >> 4), ehi = (u32)(e->vh & 15u);
            u32 clo = elo, chi = ehi;
            int drop = 0;
            if (m) {
                mask_cluster(m, elo, ehi, &clo, &chi);
                if (clo < elo || chi > ehi) drop = 1;
            }
            if (!drop) {
                /* Also drop if another entry for the same page overlaps [elo..ehi] */
                u32 j;
                for (j = 0; j < SLOTS_PER_HALF; j++) {
                    TexSlot *o = &ts[j];
                    if (j == i || !o->valid || !o->head) continue;
                    if (o->cx == e->cx && o->cy == e->cy && o->tp == e->tp && o->nw == e->nw) {
                        u32 olo = (u32)(o->vh >> 4), ohi = (u32)(o->vh & 15u);
                        if (olo <= ehi && ohi >= elo) { drop = 1; break; }
                    }
                }
            }
            if (drop) {
                u32 k, n = e->nslots;
                for (k = i; k < i + n && k < SLOTS_PER_HALF; k++) {
                    ts[k].valid = 0;
                    ts[k].head = 0;
                }
            }
        }
    }
    /* If heavy VRAM usage has fragmented free slots so no 8-unit contiguous run exists
     * despite >=8 free units total (or after a real overflow), pack cleanly from slot 0. */
    {
        u32 total_free = 0, run = 0, max_run = 0;
        for (i = 0; i < SLOTS_PER_HALF; i++) {
            if (!ts[i].valid) {
                total_free++;
                run++;
                if (run > max_run) max_run = run;
            } else {
                run = 0;
            }
        }
        if ((max_run < 16u && total_free >= 8u && (SLOTS_PER_HALF - total_free) >= 80u) ||
            (s_frame - s_last_over_frame <= 2u && max_run < 16u)) {
            memset(ts, 0, sizeof(s_ts[0]));
        }
    }
}


/* take the oldest group of units no polygon of this frame uses and make it a new entry; 0xFFFFFFFF when none is free */
/* Under pressure (a real drop in the last 120 frames or >= 48 units used) the last TEX_RESERVE units of a frame are
 * kept for 2D sprites: the HUD and dialogue glyphs come late in the ordering table and must never disappear. */
#define TEX_RESERVE 4u
static int s_tex_prio;
void ntex_set_prio(int prio) { s_tex_prio = prio; }
static __attribute__((noinline)) int reserve_blocks(u32 units) {
    const TexSlot *ts = s_ts[s_back];
    u32 i, freeu = 0;
    for (i = 0; i < SLOTS_PER_HALF; i++) {
        if (!ts[i].valid || ts[ts[i].owner].frame != s_frame) freeu++;
    }
    return freeu < units + TEX_RESERVE;
}

static u32 alloc_units(u32 units, u8 cx, u8 cy, u8 tp, u8 nw, u8 vh, u16 clut, u32 gen) {
    TexSlot *ts = s_ts[s_back];
    u32 i, best = 0xFFFFFFFFu, best_rec = 2u, best_rlen = 0xFFFFFFFFu, best_age = 0xFFFFFFFFu;
    if (NDS_TEX_RESERVE && !s_tex_prio && s_frame - s_last_over_frame < 120u && reserve_blocks(units)) {
        s_frame_tex_overflow++;
        return 0xFFFFFFFEu;
    }
    /* Edge best-fit over maximal contiguous available runs (slots not used by this frame).
     * Placing at run_start or run_end - units prevents splitting large contiguous runs in half. */
    i = 0;
    while (i < SLOTS_PER_HALF) {
        u32 rstart, rlen, pass;
        if (ts[i].valid && ts[ts[i].owner].frame == s_frame) {
            i++;
            continue;
        }
        rstart = i;
        while (i < SLOTS_PER_HALF && !(ts[i].valid && ts[ts[i].owner].frame == s_frame)) {
            i++;
        }
        rlen = i - rstart;
        if (rlen < units) {
            continue;
        }
        for (pass = 0; pass < 2u; pass++) {
            u32 pos = (pass == 0u) ? rstart : (i - units);
            u32 k, rec = 0u, age = 0u;
            if (pass == 1u && pos == rstart) break;
            for (k = 0; k < units; k++) {
                if (ts[pos + k].valid) {
                    const TexSlot *e = &ts[ts[pos + k].owner];
                    if (s_frame - e->frame <= 2u) rec = 1u;
                    if (e->age > age) age = e->age;
                }
            }
            if (rec < best_rec ||
                (rec == best_rec && rlen < best_rlen) ||
                (rec == best_rec && rlen == best_rlen && age < best_age)) {
                best_rec = rec;
                best_rlen = rlen;
                best_age = age;
                best = pos;
            }
        }
    }
    if (best == 0xFFFFFFFFu) {
        s_frame_tex_overflow++;
        return best;
    }
    for (i = best; i < best + units; i++) {
        if (ts[i].valid) {
            u32 o = ts[i].owner, k;
            u32 on = ts[o].nslots;
            for (k = o; k < o + on && k < SLOTS_PER_HALF; k++) {
                ts[k].valid = 0;
                ts[k].head = 0;
            }
        }
    }
    for (i = best; i < best + units; i++) {
        ts[i].valid = 1;
        ts[i].head = (u8)(i == best);
        ts[i].owner = (u8)best;
    }
    ts[best].cx = cx;
    ts[best].cy = cy;
    ts[best].tp = tp;
    ts[best].nslots = (u8)units;
    ts[best].nw = nw;
    ts[best].vh = vh;
    ts[best].clut = clut;
    ts[best].gen = gen;
    ts[best].age = ++s_age;
    ts[best].frame = s_frame;
    queue_page(best, cx, cy, tp, nw, vh, clut);
    return best;
}

static int get_window(u8 cx, u8 cy, u8 tp, u8 n, u8 vh) {
    TexSlot *ts = s_ts[s_back];
    const u32 bytes = (8u << (n >> 5)) * (8u << (vh >> 5)) * (tp == 4u ? 1u : tp == 5u ? 2u : 4u) / 2u;
    const u32 units = (bytes + SLOT_BYTES - 1u) / SLOT_BYTES;
    const u32 gen = page_gen(cx, cy, tp == 4u ? 1u : tp == 5u ? 2u : 4u);
    u32 i;
    if (units > SLOTS_PER_HALF / 4u) {
        return -2;  /* too big for a window texture: the caller draws without the window */
    }
    for (i = 0; i < SLOTS_PER_HALF; i++) {
        TexSlot *e = &ts[i];
        if (e->valid && e->head && e->cx == cx && e->cy == cy && e->tp == tp && e->nw == n && e->vh == vh) {
            if (e->gen != gen) {
                queue_page(i, cx, cy, tp, n, vh, 0);
                e->gen = gen;
            }
            e->age = ++s_age;
            e->frame = s_frame;
            return (int)i;
        }
    }
    i = alloc_units(units, cx, cy, tp, n, vh, 0, gen);
    return i >= 0xFFFFFFFEu ? -1 : (int)i;
}

/* Page entries hold a range of 32-row bands. Requests that no single entry covers used to allocate their own range,
 * so a page used in a frame with bands 0-1, 1-1, 1-2, 2-3, 3-3, ... ended up with overlapping entries of up to twice
 * the units of the page's real extent (61 of the 64 units in the forest, and the late polygons of the frame -- the HUD
 * sprites -- found no free group and were dropped on alternate frames). A new entry now takes the hull of the request
 * and every recent entry of the same page, and a lookup picks the widest entry that covers the request, so the
 * overlapping fragments stop being touched and age out. */
#define PAGE_HULL_FRAMES 8u
#ifndef NDS_TEX_CONSOLIDATE
#define NDS_TEX_CONSOLIDATE 1
#endif

/* Cold path, kept out of ITCM (inlined into ntex_bind it cost ~1.9 fps in the corridor even when never taken). A page in
 * use as several overlapping band ranges (each request hits its own fragment, so no hull is ever made and the fragments
 * hold up to 1.5x the units of the page's extent: 63 units for a 41-unit busy ruin frame, and the late polygons -- Mega
 * Man, the HUD, dialogue glyphs -- were dropped) gets one entry for the hull of its entries of the last
 * PAGE_HULL_FRAMES frames; later requests pick it as the widest cover and the fragments age out. Only runs within 120
 * frames of a real drop. */
static int get_page(u8 cx, u8 cy, u8 tp, u8 n, u8 vh, u8 vh_orig, u16 clut, u8 *got_vh) {
    TexSlot *ts = s_ts[s_back];
    /* n: 4bpp 1, 8bpp 2, 15bpp regions wide; units for 128 rows: 4bpp 1, 8bpp 2, 15bpp n */
    const u8 nw = n;
    const u32 rows_units = tp == 0u ? 1u : tp == 3u ? 2u : (u32)n;
    u32 units;
    u32 gen = tp == 3u ? page_gen(cx, cy, 1u) + clut_gen(clut, 16u) * 7u : page_gen(cx, cy, tp == 1u ? 2u : n);
    u32 i, best, hit = 0xFFFFFFFFu, hit_units = 0;
    u32 lo = (u32)(vh_orig >> 4), hi = (u32)(vh_orig & 15u);
    int has_live_overlap = 0;

    if (tp < 2u) {
        u16 m = hull_recent_mask(cx, cy, tp);
        if (m) mask_cluster(m, lo, hi, &lo, &hi);
    } else {
        lo = (u32)(vh >> 4);
        hi = (u32)(vh & 15u);
    }

    for (i = 0; i < SLOTS_PER_HALF; i++) {
        TexSlot *e = &ts[i];
        if (!e->valid || !e->head || e->cx != cx || e->cy != cy || e->tp != tp) {
            continue;
        }
        if (tp == 3u && e->clut != clut) {
            continue;
        }
        if (e->nw >= nw && (e->vh >> 4) <= (vh_orig >> 4) && (e->vh & 15u) >= (vh_orig & 15u)) {
            if (hit == 0xFFFFFFFFu || e->nslots > hit_units) {
                hit = i;
                hit_units = e->nslots;
            }
        }
        if (e->nw == nw && e->frame == s_frame) {
            u32 elo = (u32)(e->vh >> 4), ehi = (u32)(e->vh & 15u);
            if (elo <= hi && ehi >= lo) has_live_overlap = 1;
        }
    }
    /* If this page already has a live s_frame entry overlapping [lo..hi], do NOT allocate a larger
     * overlapping block in the same frame (which would duplicate bands); allocate only vh_orig, and
     * preframe_defrag() will merge cleanly before the next frame. */
    if (has_live_overlap) {
        lo = (u32)(vh_orig >> 4);
        hi = (u32)(vh_orig & 15u);
    }
    if (hit != 0xFFFFFFFFu) {
        TexSlot *e = &ts[hit];
        if (tp != 3u) gen = page_gen(cx, cy, tp == 1u ? 2u : e->nw);
        if (e->gen != gen) {
            queue_page(hit, cx, cy, tp, e->nw, e->vh, clut);
            e->gen = gen;
        }
        e->age = ++s_age;
        e->frame = s_frame;
        *got_vh = e->vh;
        return (int)hit;
    }
    {
        vh = (u8)((lo << 4) | hi);
        units = rows_units * (hi - lo + 1u);
        best = alloc_units(units, cx, cy, tp, nw, vh, clut, gen);
        if (best >= 0xFFFFFFFEu && vh != vh_orig) {
            /* no free group for the hull/buddy range: fall back to the exact tight band range */
            s_frame_tex_overflow--;
            vh = vh_orig;
            units = rows_units * ((u32)(vh_orig & 15u) - (u32)(vh_orig >> 4) + 1u);
            best = alloc_units(units, cx, cy, tp, nw, vh, clut, gen);
        }
    }
    if (best >= 0xFFFFFFFEu) {
        if (best == 0xFFFFFFFFu) {
            s_last_over_frame = s_frame;   /* only a genuine full-pool drop arms reserve/consolidate */
        }
        return -1;
    }
    *got_vh = vh;
    return (int)best;
}

static u32 clut_gen(u16 clut, u32 ncolors) {
    u32 x = (u32)(clut & 0x3Fu) << 4;
    u32 y = (u32)(clut >> 6) & 0x1FFu;
    u32 r0 = region_index(x, y), r1 = region_index(x + ncolors - 1u, y);
    return s_region_gen[r0] + (r1 != r0 ? s_region_gen[r1] * 3u : 0u);
}

/* bit 0: entry 0 is 0x0000 (index 0 transparent). bit 1: the polygon's semi-transparency shows: on the PS1 it applies
 * only to texels with bit 15 set, so a CLUT with no such entry draws opaque even on a semi-transparent primitive; with
 * both kinds the more common one decides (the DS has one alpha per polygon). */
static u8 clut_flags(u16 clut, u32 ncolors) {
    u16 x = (u16)((u32)(clut & 0x3Fu) << 4), y = (u16)((clut >> 6) & 0x1FFu);
    u32 i, stp = 0, opaque = 0;
    u8 f = ntex_read_pixel(x, y) == 0u ? 1u : 0u;
    for (i = 0; i < ncolors; i++) {
        u16 c = ntex_read_pixel((u16)((x + i) & 1023u), y);
        if (c & 0x8000u) stp++;
        else if (c != 0u) opaque++;
    }
    if (stp != 0u && stp * 2u >= opaque) f |= 2u;
    return f;
}

static void upload_pal(int half, u32 off, u16 clut, u32 ncolors) {
    u32 x = (u32)(clut & 0x3Fu) << 4;
    u32 y = (u32)(clut >> 6) & 0x1FFu;
    u16 *d = pal_lcd(half, off);
    u32 i;
    for (i = 0; i < ncolors; i++) {
        d[i] = ntex_read_pixel((u16)((x + i) & 1023u), (u16)y);
    }
    s_st.pal_uploads++;
}

/* returns the palette byte offset inside the half, or -1 */
static int get_pal(u16 clut, int is8, u8 *t0) {
    u32 gen = clut_gen(clut, is8 ? 256u : 16u);
    if (!is8) {
        PalEntry *p = s_p4[s_back];
        u32 h = ((u32)clut * 2654435761u) >> 16;
        u32 k, victim = 0xFFFFFFFFu, vage = 0xFFFFFFFFu;
        h %= PAL4_ENTRIES;
        for (k = 0; k < PAL4_PROBE; k++) {
            u32 idx = (h + k) % PAL4_ENTRIES;
            PalEntry *e = &p[idx];
            if (e->valid && e->clut == clut) {
                if (e->gen != gen) {
                                        queue_pal(idx * 32u, clut, 16u);
                    e->t0 = clut_flags(clut, is8 ? 256u : 16u);
                    e->gen = gen;
                }
                e->age = ++s_age;
                e->frame = s_frame;
                *t0 = e->t0;
                return (int)(idx * 32u);
            }
            if (!e->valid) {
                if (vage != 0u) {
                    victim = idx;
                    vage = 0u;
                }
            } else if (e->frame != s_frame && e->age < vage) {
                victim = idx;
                vage = e->age;
            }
        }
        if (victim == 0xFFFFFFFFu) {
            s_frame_pal_overflow++; DBGC(g_dbg_p4o_f++;)
            return -1;
        }
        p[victim].valid = 1;
        p[victim].clut = clut;
        p[victim].gen = gen;
        p[victim].age = ++s_age;
        p[victim].frame = s_frame;
                queue_pal(victim * 32u, clut, 16u);
        p[victim].t0 = clut_flags(clut, is8 ? 256u : 16u);
        *t0 = p[victim].t0;
        return (int)(victim * 32u);
    } else {
        PalEntry *p = s_p8[s_back];
        u32 k, victim = 0xFFFFFFFFu, vage = 0xFFFFFFFFu;
        for (k = 0; k < PAL8_ENTRIES; k++) {
            PalEntry *e = &p[k];
            if (e->valid && e->clut == clut) {
                if (e->gen != gen) {
                                        queue_pal(PAL8_BASE + k * 512u, clut, 256u);
                    e->t0 = clut_flags(clut, is8 ? 256u : 16u);
                    e->gen = gen;
                }
                e->age = ++s_age;
                e->frame = s_frame;
                *t0 = e->t0;
                return (int)(PAL8_BASE + k * 512u);
            }
            if (!e->valid) {
                if (vage != 0u) {
                    victim = k;
                    vage = 0u;
                }
            } else if (e->frame != s_frame && e->age < vage) {
                victim = k;
                vage = e->age;
            }
        }
        if (victim == 0xFFFFFFFFu) {
            s_frame_pal_overflow++; DBGC(g_dbg_p8o_f++;)
            return -1;
        }
        p[victim].valid = 1;
        p[victim].clut = clut;
        p[victim].gen = gen;
        p[victim].age = ++s_age;
        p[victim].frame = s_frame;
                queue_pal(PAL8_BASE + victim * 512u, clut, 256u);
        p[victim].t0 = clut_flags(clut, is8 ? 256u : 16u);
        *t0 = p[victim].t0;
        return (int)(PAL8_BASE + victim * 512u);
    }
}

static int get_pal(u16 clut, int is8, u8 *t0);

/* lowest set bit of a 5-bit window mask as a size: mask 0x1C (texels 32..255 replaced) keeps u & 31, a 32-texel window */
static u32 win_log2(u32 mask) {
    u32 b = 0;
    if (mask == 0u) return 5u;     /* no window on this axis: the whole 256 texels */
    while (!(mask & 1u)) { mask >>= 1; b++; }
    return b;
}

static int bind_window(u8 tp, u8 cx, u8 cy, u16 clut, u32 tw, int *voff, int *semi) {
    const u32 mx = tw & 31u, my = (tw >> 5) & 31u, offx = (tw >> 10) & 31u, offy = (tw >> 15) & 31u;
    const u32 lw = win_log2(mx), lh = win_log2(my);
    const u8 wtp = (u8)(4u + tp);
    const u8 n = (u8)((lw << 5) | ((offx & mx) & 31u));
    const u8 vh = (u8)((lh << 5) | ((offy & my) & 31u));
    int slot, pal = 0;
    u8 t0 = 0;
    u32 tex;
    if (tp != 2u) {
        pal = get_pal(clut, tp == 1u, &t0);
        if (pal < 0) return 0;
    }
    slot = get_window(cx, cy, wtp, n, vh);
    if (slot == -2) return -1;
    if (slot < 0) return 0;
    tex = (((u32)s_back * SLOTS_PER_HALF + (u32)slot) * (SLOT_BYTES >> 3)) | ((u32)lw << 20) | ((u32)lh << 23) |
          (1u << 16) | (1u << 17) |
          ((u32)(tp == 0u ? GL_RGB16 : tp == 1u ? GL_RGB256 : GL_RGBA) << 26);
    if ((t0 & 1u) && tp != 2u) tex |= (u32)GL_TEXTURE_COLOR0_TRANSPARENT;
    *voff = 0;
    *semi = tp < 2u ? (int)((t0 >> 1) & 1u) : 1;
    nds_gx_tex_format(tex);
    if (tp != 2u) nds_gx_pal_format(((u32)s_back * PAL_HALF_BYTES + (u32)pal) >> 4);
    s_lb_key = 0xFFFFFFFFu;
    return 1;
}

#ifndef NDS_A3I5
#define NDS_A3I5 1
#endif

#define BIND_CACHE 64u
typedef struct { u32 key, gen, frame, tex, pal; s16 voff; u8 semi; } BindCache;
static BindCache s_bc[BIND_CACHE];

ITCM_CODE int ntex_bind(u16 tpage, u16 clut, u8 umax, u8 vmin, u8 vmax, int add, u32 texwin, int *voff, int *semi) {
    u8 tp = (u8)((tpage >> 7) & 3u);
    u8 cx = (u8)(tpage & 0xFu);
    u8 cy = (u8)((tpage >> 4) & 1u);
    u8 n;
    u32 key;
    int slot, pal = 0;
    u8 t0 = 0;
    u8 vh_orig = (u8)(((vmin / BAND_ROWS) << 4) | (vmax / BAND_ROWS)), vh = vh_orig, got_vh = 15u;
    u32 tex;

    if (tp == 3u) {
        tp = 2u;
    }
    texwin &= 0xFFFFFu;
    if (texwin) {
        int r = bind_window(tp, cx, cy, clut, texwin, voff, semi);
        if (r >= 0) {
            return r;
        }
    }
    if (tp == 0u && add && NDS_A3I5) {
        tp = 3u;   /* internal: the 4bpp page as A3I5 with the CLUT's brightness as alpha (additive blends) */
    }
#ifndef NDS_TEX_BUDDY
#define NDS_TEX_BUDDY 0
#endif
#if NDS_TEX_BUDDY
    if (tp == 0u || tp == 3u) {
        /* Bounded binary-buddy band alignment: prevents overlapping sub-band fragmentation
         * without bloating 1-band or midpoint-straddling 2-band textures (e.g. [3..4] -> [0..7])
         * that previously overflowed VRAM in heavy Cardon Forest views (Flutter + Roll + Barrell). */
        u32 lo = (u32)(vh >> 3), hi = (u32)(vh & 7u), d = lo ^ hi;
        u32 blo = lo, bhi = hi;
        if (d == 0u) {
            if (s_last_frame_units < 40u) { blo = lo & ~1u; bhi = blo | 1u; }
        } else if (d <= 1u) {
            blo = lo & ~1u; bhi = blo | 1u;
        } else if (d <= 3u && (hi - lo) >= 2u) {
            blo = lo & ~3u; bhi = blo | 3u;
        } else if ((hi - lo) >= 5u) {
            blo = 0u; bhi = 7u;
        }
        vh = (u8)((blo << 3) | bhi);
    }
#endif
    if (tp < 2u) {
        hull_record(cx, cy, tp, vh_orig);
    }
    n = tp == 0u ? 1u : tp == 1u || tp == 3u ? 2u : (umax < 64u ? 1u : umax < 128u ? 2u : 4u);
    /* Key strictly by vh_orig (exact requested bands), never widened vh: guarantees any cached
     * got_vh covers [vmin..vmax] and prevents u8 underflow on (v - voff). */
    key = ((u32)cx) | ((u32)cy << 4) | ((u32)tp << 5) | ((u32)(n >> 1) << 7) | ((u32)vh_orig << 9) | ((tp != 2u ? ((u32)clut & 0x7FFFu) : 0u) << 17);
    if (key == s_lb_key && s_lb_gen == s_global_gen && s_lb_frame == s_frame) {
        *voff = s_lb_voff;
        *semi = s_lb_semi;
        nds_gx_tex_format(s_lb_tex);
        if (tp != 2u) nds_gx_pal_format(s_lb_pal);
        return 1;
    }
    {
        /* a small per-frame cache of earlier binds (same validity as the last-bind one: frame and generation) */
        BindCache *bc = &s_bc[(key ^ (key >> 7) ^ (key >> 16) ^ (key >> 23)) & (BIND_CACHE - 1u)];
        if (bc->key == key && bc->gen == s_global_gen && bc->frame == s_frame) {
            s_lb_key = key; s_lb_gen = s_global_gen; s_lb_frame = s_frame;
            s_lb_voff = *voff = bc->voff;
            s_lb_semi = *semi = bc->semi;
            s_lb_tex = bc->tex;
            nds_gx_tex_format(bc->tex);
            if (tp != 2u) { s_lb_pal = bc->pal; nds_gx_pal_format(bc->pal); }
            return 1;
        }
    }
    if (tp != 2u) {
        pal = get_pal(clut, tp == 1u, &t0);
        if (pal < 0) {
            return 0;
        }
        if (tp == 3u && !(t0 & 2u)) {
            tp = 0u;   /* no semi-transparent texels: drawn opaque, the plain 4bpp texture */
            n = 1u;
        }
    }
    slot = get_page(cx, cy, tp, n, vh, vh_orig, clut, &got_vh);
    if (slot < 0) {
        return 0;
    }
    tex = (((u32)s_back * SLOTS_PER_HALF + (u32)slot) * (SLOT_BYTES >> 3)) |
          ((u32)TEXTURE_SIZE_256 << 23);
    *voff = (int)((u32)(got_vh >> 4) * BAND_ROWS);
    s_lb_voff = *voff;
    if (tp == 0u) {
        tex |= ((u32)TEXTURE_SIZE_256 << 20) | ((u32)GL_RGB16 << 26);
    } else if (tp == 1u) {
        tex |= ((u32)TEXTURE_SIZE_256 << 20) | ((u32)GL_RGB256 << 26);
    } else if (tp == 3u) {
        tex |= ((u32)TEXTURE_SIZE_256 << 20) | ((u32)GL_RGB32_A3 << 26);
    } else {
        tex |= ((u32)(n == 1u ? TEXTURE_SIZE_64 : n == 2u ? TEXTURE_SIZE_128 : TEXTURE_SIZE_256) << 20) |
               ((u32)GL_RGBA << 26);
    }
    if ((t0 & 1u) && tp != 3u) {
        tex |= (u32)GL_TEXTURE_COLOR0_TRANSPARENT;
    }
    *semi = tp == 3u ? 2 : tp < 2u ? (int)((t0 >> 1) & 1u) : 1;
    s_lb_semi = *semi;
    nds_gx_tex_format(tex);
    s_lb_tex = tex;
    if (tp != 2u) {
        s_lb_pal = ((u32)s_back * PAL_HALF_BYTES + (u32)pal) >> 4;
        nds_gx_pal_format(s_lb_pal);
    }
    s_lb_key = key;
    s_lb_gen = s_global_gen;
    s_lb_frame = s_frame;
    {
        BindCache *bc = &s_bc[(key ^ (key >> 7) ^ (key >> 16) ^ (key >> 23)) & (BIND_CACHE - 1u)];
        bc->key = key; bc->gen = s_global_gen; bc->frame = s_frame;
        bc->tex = tex; bc->pal = s_lb_pal; bc->voff = (s16)*voff; bc->semi = (u8)*semi;
    }
    return 1;
}

void ntex_unbind(void) {
    nds_gx_tex_format(0);
}

void ntex_before_flush(void) {
    u32 i, used = 0;
    run_pending();
    if (s_back_lcd) {
        map_half_tex(s_back);
        s_back_lcd = 0;
    }
    s_st.frame_units[0] = s_st.frame_units[1] = s_st.frame_units[2] = s_st.frame_units[3] = 0;
    for (i = 0; i < SLOTS_PER_HALF; i++) {
        if (s_ts[s_back][i].valid && s_ts[s_back][s_ts[s_back][i].owner].frame == s_frame) {
            used++;
            s_st.frame_units[s_ts[s_back][s_ts[s_back][i].owner].tp & 3u]++;
        }
    }
#ifdef MML1_DEBUG_HUD
    { u32 k, c4 = 0, c8 = 0;
      for (k = 0; k < PAL4_ENTRIES; k++) if (s_p4[s_back][k].valid && s_p4[s_back][k].frame == s_frame) c4++;
      for (k = 0; k < PAL8_ENTRIES; k++) if (s_p8[s_back][k].valid && s_p8[s_back][k].frame == s_frame) c8++;
      if (c4 > g_acc_p4max) g_acc_p4max = c4; if (c8 > g_acc_p8max) g_acc_p8max = c8; g_acc_p4o += g_dbg_p4o_f; g_acc_p8o += g_dbg_p8o_f; g_dbg_p4used = c4; g_dbg_p8used = c8; g_dbg_p4o = g_dbg_p4o_f; g_dbg_p8o = g_dbg_p8o_f; g_dbg_p4o_f = g_dbg_p8o_f = 0; }
#endif
#ifdef MML1_DEBUG_HUD
    if (s_frame_tex_overflow && s_odump_n < 12u && s_odump_len < sizeof(s_odump) - 2048u) {
        s_odump_n++;
        s_odump_len += (u32)snprintf(s_odump + s_odump_len, sizeof(s_odump) - s_odump_len, "F%u over%u:", (unsigned)s_frame, (unsigned)s_frame_tex_overflow);
        for (i = 0; i < SLOTS_PER_HALF; i++) {
            TexSlot *e = &s_ts[s_back][i];
            if (e->valid && e->head && s_odump_len < sizeof(s_odump) - 64u)
                s_odump_len += (u32)snprintf(s_odump + s_odump_len, sizeof(s_odump) - s_odump_len, " %u:%u,%u,t%u,n%u,b%u-%u,u%u%s", (unsigned)i, e->cx, e->cy, e->tp, e->nw, e->vh >> 4, e->vh & 15, e->nslots, e->frame == s_frame ? "*" : "");
        }
        s_odump[s_odump_len++] = 10;
    }
#endif
    s_st.frame_slots_used = used;
    s_last_frame_units = used;
    DBGC(g_acc_to += s_frame_tex_overflow; if (used > g_acc_smax) g_acc_smax = used;)
    s_st.frame_tex_overflow = s_frame_tex_overflow;
    s_st.frame_pal_overflow = s_frame_pal_overflow;
    s_frame_tex_overflow = 0;
    s_frame_pal_overflow = 0;
}

void ntex_after_flush(void) {
    s_flush_vb = s_hw_vb;
    s_swap_pending = 1;
    s_back ^= 1;
    s_frame++;
    s_lb_key = 0xFFFFFFFFu;
    preframe_defrag();
}

void ntex_get_stats(NdsTexStats *out) {
    if (out) {
        *out = s_st;
    }
}

/* debug: texture + palette uploads so far (frame-time log) */
u32 nds_tex_upload_count(void) { return s_st.tex_uploads + s_st.pal_uploads; }
/* debug: counters for the frame-time log */
void nds_ft_counters(u32 *o) {
    extern u32 g_cd_reads;
    o[0] = s_st.tex_uploads; o[1] = s_st.pal_uploads; o[2] = s_st.tex_upload_bytes >> 10; o[3] = s_st.load_images;
    o[4] = s_st.swap_waits; o[5] = g_cd_reads;
}
