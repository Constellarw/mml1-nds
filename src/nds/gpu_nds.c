#include "gpu_soft.h"
#include "gpu_classic.h"
#include "nds_port.h"

#include "nds_sdk.h"
#include <stdint.h>
#include <string.h>

/* Hardware GX renderer + PS1 GP0/GP1 decoder for Nintendo DS (4 MB RAM):
 *   - Main display: MODE_0_3D (256x192 scaled from PS1 320x240 / 256x240)
 *   - Sub display:  MODE_0_2D on VRAM_H (leaves VRAM_A..D 100% free for 3D textures)
 *   - Texture cache: VRAM_A..D (512 KiB = 16 x 32 KiB PS1 TPage LRU slots)
 *   - CLUT cache:    VRAM_E (64 KiB = 128 x 512 B palettes) + VRAM_G (16 KiB raw CLUT staging)
 */

#define NDS_TPAGE_SLOTS   16u
#define NDS_TPAGE_WORDS   (32768u / 2u) /* 64 halfwords/row * 256 rows = 16384 halfwords */
#define NDS_CLUT_SLOTS    128u          /* 128 * 512 B = 64 KiB in VRAM_E */
#define NDS_CLUT_STAGES   32u           /* 32 * 512 B = 16 KiB in VRAM_G */
#define NDS_MAX_POLYS     1950u
#define NDS_MAX_VERTS     5800u

typedef struct {
    u8 valid;
    u8 cx;        /* 0..15 (VRAM x / 64) */
    u8 cy;        /* 0..1  (VRAM y / 256) */
    u8 dirty15;   /* bit 15 alpha forced for 15bpp direct textures */
    u32 age;
} TPageSlot;

typedef struct {
    u8 valid;
    u16 clut_word; /* (y << 6) | (x >> 4) */
    u8 is_8bpp;
    u32 age;
} ClutSlot;

typedef struct {
    u8 valid;
    u16 x;
    u16 y;
    u16 w;
    u32 age;
} ClutStageSlot;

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

static TPageSlot s_tpages[NDS_TPAGE_SLOTS];
static ClutSlot s_cluts[NDS_CLUT_SLOTS];
static ClutStageSlot s_clut_stage[NDS_CLUT_STAGES];
static u32 s_cache_age;

/* Active GP0 state */
static u16 s_tpage_word;
static s16 s_ofs_x, s_ofs_y;
static s16 s_clip_x0, s_clip_y0, s_clip_x1, s_clip_y1;
static u16 s_fb_w = 320, s_fb_h = 240;
static s16 s_fb_x, s_fb_y;
static u8 s_clear_r, s_clear_g, s_clear_b;

/* GP0(A0h) LoadImage streaming state */
static int s_load_active;
static u16 s_load_x, s_load_y, s_load_w, s_load_h;
static u16 s_load_cur_x, s_load_cur_y;
static u32 s_load_px_idx, s_load_px_total;
static s8 s_load_stage_idx = -1;

/* GP0(C0h) dummy readback */
static int s_read_active;
static u32 s_read_words_left;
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

static inline void tpage_bank_lcd(u32 slot) {
    switch (slot >> 2) {
        case 0: vramSetBankA(VRAM_A_LCD); break;
        case 1: vramSetBankB(VRAM_B_LCD); break;
        case 2: vramSetBankC(VRAM_C_LCD); break;
        default: vramSetBankD(VRAM_D_LCD); break;
    }
}

static inline void tpage_bank_tex(u32 slot) {
    switch (slot >> 2) {
        case 0: vramSetBankA(VRAM_A_TEXTURE); break;
        case 1: vramSetBankB(VRAM_B_TEXTURE); break;
        case 2: vramSetBankC(VRAM_C_TEXTURE); break;
        default: vramSetBankD(VRAM_D_TEXTURE); break;
    }
}

static u16 *tpage_lcd_ptr(u32 slot) {
    return (u16 *)(0x06800000u + slot * 0x8000u);
}

static u16 *clut_lcd_ptr(u32 slot) {
    return (u16 *)(0x06880000u + slot * 512u);
}

static u16 *stage_lcd_ptr(u32 slot) {
    return (u16 *)(0x06894000u + slot * 512u);
}

static void clear_vram_caches(void) {
    u32 i;

    memset(s_tpages, 0, sizeof(s_tpages));
    memset(s_cluts, 0, sizeof(s_cluts));
    memset(s_clut_stage, 0, sizeof(s_clut_stage));
    s_cache_age = 0;

    vramSetBankA(VRAM_A_LCD);
    vramSetBankB(VRAM_B_LCD);
    vramSetBankC(VRAM_C_LCD);
    vramSetBankD(VRAM_D_LCD);
    vramSetBankE(VRAM_E_LCD);
    vramSetBankG(VRAM_G_LCD);

    for (i = 0; i < 4u * 128u * 1024u / 2u; i++) {
        ((vu16 *)0x06800000u)[i] = 0;
    }
    for (i = 0; i < (64u * 1024u) / 2u; i++) {
        ((vu16 *)0x06880000u)[i] = 0;
    }
    for (i = 0; i < (16u * 1024u) / 2u; i++) {
        ((vu16 *)0x06894000u)[i] = 0;
    }

    vramSetBankA(VRAM_A_TEXTURE);
    vramSetBankB(VRAM_B_TEXTURE);
    vramSetBankC(VRAM_C_TEXTURE);
    vramSetBankD(VRAM_D_TEXTURE);
    vramSetBankE(VRAM_E_TEX_PALETTE);
    s_nds_stats.vram_tex_bytes_used = 0;
    s_nds_stats.vram_pal_bytes_used = 0;
}

static int find_tpage_slot(u8 cx, u8 cy) {
    u32 i;
    for (i = 0; i < NDS_TPAGE_SLOTS; i++) {
        if (s_tpages[i].valid && s_tpages[i].cx == cx && s_tpages[i].cy == cy) {
            return (int)i;
        }
    }
    return -1;
}

static u32 alloc_tpage_slot(u8 cx, u8 cy) {
    int existing = find_tpage_slot(cx, cy);
    u32 i, oldest = 0, oldest_age = 0xFFFFFFFFu;
    u16 *dst;

    if (existing >= 0) {
        s_tpages[existing].age = ++s_cache_age;
        s_nds_stats.tex_cache_hits++;
        return (u32)existing;
    }
    for (i = 0; i < NDS_TPAGE_SLOTS; i++) {
        if (!s_tpages[i].valid) {
            oldest = i;
            oldest_age = 0;
            break;
        }
        if (s_tpages[i].age < oldest_age) {
            oldest_age = s_tpages[i].age;
            oldest = i;
        }
    }
    if (s_tpages[oldest].valid) {
        s_nds_stats.tex_cache_evicts++;
    } else {
        s_nds_stats.vram_tex_bytes_used += 32768u;
    }
    s_nds_stats.tex_cache_misses++;
    s_tpages[oldest].valid = 1;
    s_tpages[oldest].cx = cx;
    s_tpages[oldest].cy = cy;
    s_tpages[oldest].dirty15 = 0;
    s_tpages[oldest].age = ++s_cache_age;

    tpage_bank_lcd(oldest);
    dst = tpage_lcd_ptr(oldest);
    for (i = 0; i < NDS_TPAGE_WORDS; i++) {
        dst[i] = 0;
    }
    tpage_bank_tex(oldest);
    return oldest;
}

static void invalidate_cluts_overlapping(u16 rx, u16 ry, u16 rw, u16 rh) {
    u32 i;
    for (i = 0; i < NDS_CLUT_SLOTS; i++) {
        if (s_cluts[i].valid) {
            u16 cx = (u16)((s_cluts[i].clut_word & 0x3Fu) << 4);
            u16 cy = (u16)((s_cluts[i].clut_word >> 6) & 0x1FFu);
            u16 cw = s_cluts[i].is_8bpp ? 256u : 16u;
            if (cy >= ry && cy < (u16)(ry + rh) && cx < (u16)(rx + rw) && (u16)(cx + cw) > rx) {
                s_cluts[i].valid = 0;
            }
        }
    }
}

static int find_clut_stage_slot(u16 rx, u16 ry, u16 min_w) {
    u32 i;
    for (i = 0; i < NDS_CLUT_STAGES; i++) {
        if (s_clut_stage[i].valid && s_clut_stage[i].y == ry &&
            rx >= s_clut_stage[i].x && (u32)(rx - s_clut_stage[i].x) + min_w <= s_clut_stage[i].w) {
            return (int)i;
        }
    }
    return -1;
}

static u32 alloc_clut_stage(u16 rx, u16 ry, u16 rw) {
    u32 i, oldest = 0, oldest_age = 0xFFFFFFFFu;
    for (i = 0; i < NDS_CLUT_STAGES; i++) {
        if (s_clut_stage[i].valid && s_clut_stage[i].x == rx && s_clut_stage[i].y == ry) {
            s_clut_stage[i].w = rw > 256u ? 256u : rw;
            s_clut_stage[i].age = ++s_cache_age;
            return i;
        }
        if (!s_clut_stage[i].valid) {
            oldest = i;
            oldest_age = 0;
            break;
        }
        if (s_clut_stage[i].age < oldest_age) {
            oldest_age = s_clut_stage[i].age;
            oldest = i;
        }
    }
    s_clut_stage[oldest].valid = 1;
    s_clut_stage[oldest].x = rx;
    s_clut_stage[oldest].y = ry;
    s_clut_stage[oldest].w = rw > 256u ? 256u : rw;
    s_clut_stage[oldest].age = ++s_cache_age;
    return oldest;
}

static u32 feed_load_words(const u32 *words, u32 max_words) {
    u32 consumed = 0u;
    int cur_tslot = -1;
    u16 *cur_dst = NULL;
    u8 cur_cx = 0xFFu;
    u8 cur_cy = 0xFFu;

    vramSetBankA(VRAM_A_LCD);
    vramSetBankB(VRAM_B_LCD);
    vramSetBankC(VRAM_C_LCD);
    vramSetBankD(VRAM_D_LCD);

    while (consumed < max_words && s_load_px_idx < s_load_px_total) {
        u32 w = words[consumed++];
        int half;
        for (half = 0; half < 2 && s_load_px_idx < s_load_px_total; half++) {
            u16 px = (u16)(half == 0 ? (w & 0xFFFFu) : (w >> 16));
            u16 lx_full = (u16)((s_load_x + s_load_cur_x) & 1023u);
            u16 ly_full = (u16)((s_load_y + s_load_cur_y) & 511u);
            u8 cx = (u8)(lx_full >> 6);
            u8 cy = (u8)(ly_full >> 8);

            if (s_load_h == 1u && s_load_px_idx < 256u && s_load_stage_idx >= 0) {
                stage_lcd_ptr((u32)s_load_stage_idx)[s_load_px_idx] = px;
            }

            if (cx != cur_cx || cy != cur_cy) {
                cur_cx = cx;
                cur_cy = cy;
                cur_tslot = find_tpage_slot(cx, cy);
                if (cur_tslot < 0 && s_load_h > 1u) {
                    cur_tslot = (int)alloc_tpage_slot(cx, cy);
                    tpage_bank_lcd((u32)cur_tslot);
                }
                if (cur_tslot >= 0) {
                    cur_dst = tpage_lcd_ptr((u32)cur_tslot);
                    s_tpages[cur_tslot].dirty15 = 0;
                } else {
                    cur_dst = NULL;
                }
            }

            if (cur_dst != NULL) {
                cur_dst[((ly_full & 255u) << 6) | (lx_full & 63u)] = px;
            }

            s_load_px_idx++;
            s_load_cur_x++;
            if (s_load_cur_x >= s_load_w) {
                s_load_cur_x = 0;
                s_load_cur_y++;
            }
        }
    }

    vramSetBankA(VRAM_A_TEXTURE);
    vramSetBankB(VRAM_B_TEXTURE);
    vramSetBankC(VRAM_C_TEXTURE);
    vramSetBankD(VRAM_D_TEXTURE);
    return consumed;
}

static u32 bind_ps1_texture(u16 tpage, u16 clut_word) {
    u8 tp = (u8)((tpage >> 7) & 3u);
    u8 cx = (u8)(tpage & 0xFu);
    u8 cy = (u8)((tpage >> 4) & 1u);
    u32 tslot = alloc_tpage_slot(cx, cy);
    u32 tex_fmt;
    u32 tex_w;
    u32 tex_param;

    if (tp == 0u) {
        tex_fmt = (u32)GL_RGB16;
        tex_w = (u32)TEXTURE_SIZE_256;
    } else if (tp == 1u) {
        tex_fmt = (u32)GL_RGB256;
        tex_w = (u32)TEXTURE_SIZE_128;
    } else {
        tex_fmt = (u32)GL_RGBA;
        tex_w = (u32)TEXTURE_SIZE_64;
        if (!s_tpages[tslot].dirty15) {
            u16 *tp_ptr;
            u32 k;
            tpage_bank_lcd(tslot);
            tp_ptr = tpage_lcd_ptr(tslot);
            for (k = 0; k < NDS_TPAGE_WORDS; k++) {
                u16 px = tp_ptr[k];
                if ((px & 0x7FFFu) != 0u) {
                    tp_ptr[k] = px | 0x8000u;
                }
            }
            tpage_bank_tex(tslot);
            s_tpages[tslot].dirty15 = 1;
        }
    }

    tex_param = (tslot * 4096u) | (tex_w << 20) | ((u32)TEXTURE_SIZE_256 << 23) | (tex_fmt << 26);
    if (tp < 2u) {
        u16 ncolors = (tp == 0u) ? 16u : 256u;
        u32 i;
        int cslot = -1;
        u32 oldest = 0, oldest_age = 0xFFFFFFFFu;

        tex_param |= (u32)GL_TEXTURE_COLOR0_TRANSPARENT;

        for (i = 0; i < NDS_CLUT_SLOTS; i++) {
            if (s_cluts[i].valid && s_cluts[i].clut_word == clut_word && s_cluts[i].is_8bpp == (tp == 1u)) {
                cslot = (int)i;
                s_cluts[i].age = ++s_cache_age;
                break;
            }
            if (!s_cluts[i].valid) {
                oldest = i;
                oldest_age = 0;
                break;
            }
            if (s_cluts[i].age < oldest_age) {
                oldest_age = s_cluts[i].age;
                oldest = i;
            }
        }

        if (cslot < 0) {
            u16 cx_px = (u16)((clut_word & 0x3Fu) << 4);
            u16 cy_px = (u16)((clut_word >> 6) & 0x1FFu);
            int st = find_clut_stage_slot(cx_px, cy_px, ncolors);
            int src_tp = find_tpage_slot((u8)(cx_px >> 6), (u8)(cy_px >> 8));
            u16 *pal_dst;

            cslot = (int)oldest;
            if (!s_cluts[cslot].valid) {
                s_nds_stats.vram_pal_bytes_used += 512u;
            }
            s_cluts[cslot].valid = 1;
            s_cluts[cslot].clut_word = clut_word;
            s_cluts[cslot].is_8bpp = (u8)(tp == 1u);
            s_cluts[cslot].age = ++s_cache_age;

            vramSetBankE(VRAM_E_LCD);
            pal_dst = clut_lcd_ptr((u32)cslot);
            if (st >= 0) {
                u16 *src = stage_lcd_ptr((u32)st) + (cx_px - s_clut_stage[st].x);
                for (i = 0; i < ncolors; i++) {
                    u16 col = src[i];
                    pal_dst[i] = (col == 0u) ? 0u : (u16)(col | 0x8000u);
                }
            } else if (src_tp >= 0) {
                u8 last_cx = 0xFFu;
                int tp_slot = -1;
                u16 *tp_ptr = NULL;
                u8 cy = (u8)(cy_px >> 8);
                u16 ly_row = (u16)((cy_px & 255u) << 6);

                vramSetBankA(VRAM_A_LCD);
                vramSetBankB(VRAM_B_LCD);
                vramSetBankC(VRAM_C_LCD);
                vramSetBankD(VRAM_D_LCD);
                for (i = 0; i < ncolors; i++) {
                    u16 gx = (u16)((cx_px + i) & 1023u);
                    u8 cx = (u8)(gx >> 6);
                    u16 col = 0u;
                    if (cx != last_cx) {
                        last_cx = cx;
                        tp_slot = find_tpage_slot(cx, cy);
                        tp_ptr = (tp_slot >= 0) ? tpage_lcd_ptr((u32)tp_slot) : NULL;
                    }
                    if (tp_ptr != NULL) {
                        col = tp_ptr[ly_row | (gx & 63u)];
                    }
                    pal_dst[i] = (col == 0u) ? 0u : (u16)(col | 0x8000u);
                }
                vramSetBankA(VRAM_A_TEXTURE);
                vramSetBankB(VRAM_B_TEXTURE);
                vramSetBankC(VRAM_C_TEXTURE);
                vramSetBankD(VRAM_D_TEXTURE);
            } else {
                for (i = 0; i < ncolors; i++) {
                    pal_dst[i] = (i == 0u) ? 0u : 0xFFFFu;
                }
            }
            vramSetBankE(VRAM_E_TEX_PALETTE);
        }
        GFX_PAL_FORMAT = ((u32)cslot * 512u) >> 4;
    }

    GFX_TEX_FORMAT = tex_param;
    return tex_param;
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

static void submit_polygon(const u32 *words, u32 cmd) {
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

    if (s_nds_stats.poly_submitted >= NDS_MAX_POLYS || s_nds_stats.vtx_submitted + nverts >= NDS_MAX_VERTS) {
        s_nds_stats.poly_dropped_limit++;
        return;
    }
    if (!s_in_frame) {
        return;
    }

    /* Probe GTE depth cache telemetry on vertex 0 */
    {
        int found = 0;
        (void)nds_gte_lookup_z(sx[0], sy[0], &found);
    }

    z = next_poly_z();
    if (is_textured) {
        bind_ps1_texture(tpage, clut);
    } else {
        GFX_TEX_FORMAT = 0;
    }

    glPolyFmt(poly_alpha | POLY_CULL_NONE | POLY_ID(is_semi ? 1 : 0) | POLY_DEPTH_TEST_LESS | POLY_MODULATION);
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

static void submit_rect(const u32 *words, u32 cmd) {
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
        bind_ps1_texture(s_tpage_word, clut);
    } else {
        GFX_TEX_FORMAT = 0;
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

    s_nds_stats.rects_count++;
    s_nds_stats.poly_submitted++;
    s_frame_dirty = 1;
}

static void submit_line_seg(s16 x0, s16 y0, u32 c0, s16 x1, s16 y1, u32 c1, int is_semi) {
    s16 z;
    if (!s_in_frame || s_nds_stats.poly_submitted >= NDS_MAX_POLYS || s_nds_stats.vtx_submitted + 3u >= NDS_MAX_VERTS) {
        return;
    }
    z = next_poly_z();
    GFX_TEX_FORMAT = 0;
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
    videoSetMode(MODE_0_3D);
    glInit();
    vramSetBankA(VRAM_A_TEXTURE);
    vramSetBankB(VRAM_B_TEXTURE);
    vramSetBankC(VRAM_C_TEXTURE);
    vramSetBankD(VRAM_D_TEXTURE);
    vramSetBankE(VRAM_E_TEX_PALETTE);
    vramSetBankG(VRAM_G_LCD);

    glEnable(GL_TEXTURE_2D | GL_BLEND | GL_ALPHA_TEST);
    glAlphaFunc(1);
    glClearColor(0, 0, 0, 31);
    glClearPolyID(63);
    glClearDepth(GL_MAX_DEPTH);
    glViewport(0, 0, 255, 191);

    gpu_soft_reset();
    gpu_soft_install();
    nds_gpu_begin_frame();
}

void nds_gpu_begin_frame(void) {
    nds_gte_reset_hints();
    s_nds_stats.poly_submitted = 0;
    s_nds_stats.poly_dropped_limit = 0;
    s_nds_stats.vtx_submitted = 0;
    s_nds_stats.tris_count = 0;
    s_nds_stats.quads_count = 0;
    s_nds_stats.rects_count = 0;
    s_nds_stats.lines_count = 0;

    glClearColor((uint8_t)(s_clear_r >> 3), (uint8_t)(s_clear_g >> 3), (uint8_t)(s_clear_b >> 3), 31);
    glResetMatrixStack();
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrthof32(0, (int)s_fb_w << 4, (int)s_fb_h << 4, 0, 0, 4 << 12);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    s_in_frame = 1;
    s_frame_dirty = 0;
}

void nds_gpu_end_frame(void) {
    if (!s_in_frame) {
        return;
    }
    glFlush(0);
    s_nds_stats.frame_count++;
    s_in_frame = 0;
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
    s_load_active = 0;
    s_read_active = 0;
    s_gpuread_latch = 0;

    s_env.e[0] = 0xE1000000u;
    s_env.e[1] = 0xE2000000u;
    s_env.e[2] = 0xE3000000u;
    s_env.e[3] = 0xE407FFFFu;
    s_env.e[4] = 0xE5000000u;
    s_env.e[5] = 0xE6000000u;

    if (s_gpu_inited) {
        clear_vram_caches();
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

u32 gpu_soft_gp0(const u32 *words, u32 count) {
    u32 i = 0;
    u32 cmds = 0;

    if (words == NULL || count == 0u) {
        return 0u;
    }

    if (s_load_active) {
        u32 feed = feed_load_words(&words[i], count - i);
        i += feed;
        if (s_tap != NULL && feed != 0u) {
            s_tap(GPU_SOFT_TAP_GP0_DATA, words, feed, s_tap_user);
        }
        if (s_load_px_idx >= s_load_px_total) {
            s_load_active = 0;
            s_load_stage_idx = -1;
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
                if (fw >= 200u && fh >= 180u &&
                    (fy == (u16)s_fb_y || (s_display.start_y == fy && s_display.start_x == fx))) {
                    s_clear_r = (u8)(w0 & 0xFFu);
                    s_clear_g = (u8)((w0 >> 8) & 0xFFu);
                    s_clear_b = (u8)((w0 >> 16) & 0xFFu);
                    s_nds_stats.last_clear_rgb = w0 & 0xFFFFFFu;
                    s_frame_dirty = 1;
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
                s_fb_x = s_clip_x0;
                s_fb_y = s_clip_y0;
            } else if (op == 0xE4u) {
                s_clip_x1 = (s16)(w0 & 0x3FFu);
                s_clip_y1 = (s16)((w0 >> 10) & 0x3FFu);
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

            s_load_x = (u16)(words[i + 1u] & 0x3FFu);
            s_load_y = (u16)((words[i + 1u] >> 16) & 0x1FFu);
            s_load_w = (u16)(((words[i + 2u] - 1u) & 0x3FFu) + 1u);
            s_load_h = (u16)((((words[i + 2u] >> 16) - 1u) & 0x1FFu) + 1u);
            s_load_cur_x = 0u;
            s_load_cur_y = 0u;
            s_load_px_idx = 0u;
            s_load_px_total = (u32)s_load_w * (u32)s_load_h;
            invalidate_cluts_overlapping(s_load_x, s_load_y, s_load_w, s_load_h);
            if (s_load_h == 1u && s_load_w >= 16u && s_load_w <= 256u) {
                s_load_stage_idx = (s8)alloc_clut_stage(s_load_x, s_load_y, s_load_w);
            } else {
                s_load_stage_idx = -1;
            }
            s_load_active = (s_load_px_total > 0u);
            i += 3u;
            cmds++;

            if (s_load_active && i < count) {
                const u32 *dstart = &words[i];
                u32 feed = feed_load_words(dstart, count - i);
                i += feed;
                if (s_tap && feed != 0u) s_tap(GPU_SOFT_TAP_GP0_DATA, dstart, feed, s_tap_user);
                if (s_load_px_idx >= s_load_px_total) {
                    s_load_active = 0;
                    s_load_stage_idx = -1;
                }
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
            s_load_active = 0;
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
    return s_load_active;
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
