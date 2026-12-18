/* Included into game_800203A8.c (see src/nds/patches/game_800203A8.patch), after Model_draw_entry_mode2, with its macros. */
/* DS native path for the mode-2 map model faces (the first ruin's walls and floors). The PS1 code projects each corner
 * with the emulated GTE and writes a POLY_FT4 with screen coordinates. Here the corners are transformed natively (the
 * camera matrix is the GTE's RT/TR, snapshotted once), the same culling, fog, depth-cue and ordering-table decisions are
 * taken from the eye-space depths, and the face is written as a native packet of the same size (0x28 bytes) holding the
 * corners' 16-bit world coordinates; gpu_nds.c draws it with the DS geometry engine (hardware transform, perspective and
 * clipping, perspective-correct texturing), at the painter depth of its place in the ordering table. No split of near
 * faces is needed (the hardware clips and maps textures in perspective). */
typedef long long s64;
int nds_native_mtx_snapshot(void);
unsigned int pc_gte_divide(unsigned int h, unsigned int sz3, int *overflow);
extern const s32 *nds_native_mtx_cur; /* RT (9 entries, 4.12), TR (3), set by nds_native_mtx_snapshot */

static inline s32 nm_clamp(s32 v, s32 lo, s32 hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* the GTE's depth cue of a colour word by the IR0 of a corner at depth sz (RTPS then DPCS, sf = 1) */
static u32 nm_dpcs(u32 code, s32 sz) {
    int ovf;
    s32 h = (s32)(pc_gte.ctrl[26] & 0xFFFFu);
    s32 q = (s32)pc_gte_divide((u32)h, (u32)nm_clamp(sz, 0, 0xFFFF), &ovf);
    s32 dqa = (s32)(s16)pc_gte.ctrl[27];
    s32 dqb = (s32)pc_gte.ctrl[28];
    s32 ir0 = nm_clamp((s32)(((s64)q * dqa + dqb) >> 12), 0, 0x1000);
    u32 out = code & 0xFF000000u;
    for (int k = 0; k < 3; k++) {
        s32 c = (s32)((code >> (8 * k)) & 0xFF);
        s32 m = c << 16;
        s32 t = nm_clamp((s32)((((s64)(s32)pc_gte.ctrl[21 + k] << 12) - m) >> 12), -0x8000, 0x7FFF);
        s32 m2 = (s32)(((s64)t * ir0 + m) >> 12);
        out |= (u32)nm_clamp(m2 >> 4, 0, 255) << (8 * k);
    }
    return out;
}

/* the GTE's screen x / y of an eye-space point (RTPT, sf = 1), for the see-through test */
static void nm_screen(const s32 *e, s16 *sxy) {
    int ovf;
    s32 h = (s32)(pc_gte.ctrl[26] & 0xFFFFu);
    s32 q = (s32)pc_gte_divide((u32)h, (u32)nm_clamp(e[2], 0, 0xFFFF), &ovf);
    s32 ix = nm_clamp(e[0], -0x8000, 0x7FFF), iy = nm_clamp(e[1], -0x8000, 0x7FFF);
    sxy[0] = (s16)nm_clamp((s32)(((s64)ix * q + (s32)pc_gte.ctrl[24]) >> 16), -0x400, 0x3FF);
    sxy[1] = (s16)nm_clamp((s32)(((s64)iy * q + (s32)pc_gte.ctrl[25]) >> 16), -0x400, 0x3FF);
}

#ifndef NDS_ENTRY_ITCM
#define NDS_ENTRY_ITCM 0
#endif
#if NDS_ENTRY_ITCM
__attribute__((section(".itcm.text.nds_native_entry")))
#endif
static __attribute__((noinline)) int nds_native_entry(u8 *pair, int mode) {
    QuadWork *wk = SPAD(0x100);
    u32 w1 = ((u32 *)pair)[1];
    u32 w0 = ((u32 *)pair)[0];
    u32 nfaces = w1 >> 24;
    s32 *rec = PS1_KUSEG_P(s32, w1 & PSX_TAG_ADDR_MASK) + 1;
    u32 *col = PS1_KUSEG_P(u32, w0 & PSX_TAG_ADDR_MASK);
    s32 scale, sh, fogsh;
    s32 ox, oy, oz;
    u32 head = 1, tagw;
    s32 fl, near, far, n2, f2;
    s32 mtx = nds_native_mtx_snapshot();
    const s32 *m;
    s32 ofx, ofy, hh;
    u32 clut_tpage_base_clut, tpage16;

    if (mtx < 0) {
        return 0;
    }
    m = nds_native_mtx_cur;
    hh = (s32)(pc_gte.ctrl[26] & 0xFFFFu);
    ofx = (s32)pc_gte.ctrl[24] >> 16;
    ofy = (s32)pc_gte.ctrl[25] >> 16;
    w1 = ((u32 *)SPAD(0x1C8))[(w0 >> 24) & 0xF];
    scale = *(u8 *)SPAD(0x74);
    sh = (w0 >> 28) + scale;
    fogsh = scale + 9;
    tagw = 9u << PSX_TAG_LEN_SHIFT;
    SW(0x1FC) = nfaces;
    SW(0x158) = w1 & 0xFFFF0000;
    SW(0x15C) = w1 << 16;
    clut_tpage_base_clut = w1 & 0xFFFF0000u;
    tpage16 = w1 & 0xFFFFu;
    ox = (s16)SHL(*(s16 *)SPAD(0x140), scale);
    oy = (s16)SHL(*(s16 *)SPAD(0x142), scale);
    oz = (s16)SHL(*(s16 *)SPAD(0x144), scale);
    (void)ox; (void)oy; (void)oz;
    while (nfaces != 0) {
        s16 v[4][3];
        s32 e[4][3];
        s32 z[4];
        s32 z0, opz;
        u32 code, fog;
        u32 *p;
        s32 a;

        fl = rec[-1];
        nfaces--;
        if (FL_BIT(fl, 28) && head == 0) {
            rec += 4;
            col += 2;
            continue;
        }
        {
            u32 r0 = (u32)rec[0], r1 = (u32)rec[1], r2 = (u32)rec[2];
            v[0][0] = (s16)(SHL(SB(r0, 0), sh) + (s32)SHL(*(s16 *)SPAD(0x140), scale));
            v[0][1] = (s16)((s32)SHL(*(s16 *)SPAD(0x142), scale) - SHL(UB(r0, 1), sh));
            v[0][2] = (s16)(SHL(SB(r0, 2), sh) + (s32)SHL(*(s16 *)SPAD(0x144), scale));
            v[1][0] = (s16)(SHL(SB(r0, 3), sh) + (s32)SHL(*(s16 *)SPAD(0x140), scale));
            v[1][1] = (s16)((s32)SHL(*(s16 *)SPAD(0x142), scale) - SHL((u8)r1, sh));
            v[1][2] = (s16)(SHL(SB(r1, 1), sh) + (s32)SHL(*(s16 *)SPAD(0x144), scale));
            v[2][0] = (s16)(SHL(SB(r1, 2), sh) + (s32)SHL(*(s16 *)SPAD(0x140), scale));
            v[2][1] = (s16)((s32)SHL(*(s16 *)SPAD(0x142), scale) - SHL(UB(r1, 3), sh));
            v[2][2] = (s16)(SHL(SB(r2, 0), sh) + (s32)SHL(*(s16 *)SPAD(0x144), scale));
            v[3][0] = (s16)(SHL(SB(r2, 1), sh) + (s32)SHL(*(s16 *)SPAD(0x140), scale));
            v[3][1] = (s16)((s32)SHL(*(s16 *)SPAD(0x142), scale) - SHL(UB(r2, 2), sh));
            v[3][2] = (s16)(SHL(SB(r2, 3), sh) + (s32)SHL(*(s16 *)SPAD(0x144), scale));
        }
        for (int k = 0; k < 4; k++) {
            s32 x = v[k][0], y = v[k][1], zz = v[k][2];
            e[k][0] = ((m[0] * x + m[1] * y + m[2] * zz) >> 12) + m[9];
            e[k][1] = ((m[3] * x + m[4] * y + m[5] * zz) >> 12) + m[10];
            e[k][2] = ((m[6] * x + m[7] * y + m[8] * zz) >> 12) + m[11];
            z[k] = nm_clamp(e[k][2], 0, 0xFFFF);
        }
#ifndef NDS_ENTRY_CULL_FIRST
#define NDS_ENTRY_CULL_FIRST 0
#endif
#if NDS_ENTRY_CULL_FIRST
        /* the off-screen test first (32-bit, culls many faces), then the 64-bit NCLIP sign; both only cull, so the order
         * does not change which faces are drawn */
        SW(0x14C) = fl;
        /* off screen: every corner beyond the same edge (corners behind the eye count as beyond none) */
        {
            int out_l = 1, out_r = 1, out_t = 1, out_b = 1, behind = 1;
            for (int k = 0; k < 4; k++) {
                s32 ez = e[k][2];
                if (ez <= 0) {
                    out_l = out_r = out_t = out_b = 0;
                    continue;
                }
                behind = 0;
                {
                    s32 px = hh * e[k][0] + ofx * ez;
                    s32 py = hh * e[k][1] + ofy * ez;
                    if (px >= 0) out_l = 0;
                    if (px < 0x140 * ez) out_r = 0;
                    if (py >= 0) out_t = 0;
                    if (py < 0xF0 * ez) out_b = 0;
                }
            }
            if (behind || out_l || out_r || out_t || out_b) {
                goto cull;
            }
        }
#endif
        {
            /* the sign of NCLIP: which side of the face's plane the eye is on (the triple product of corners 0..2) */
            s64 cx = (s64)e[1][1] * e[2][2] - (s64)e[1][2] * e[2][1];
            s64 cy = (s64)e[1][2] * e[2][0] - (s64)e[1][0] * e[2][2];
            s64 cz = (s64)e[1][0] * e[2][1] - (s64)e[1][1] * e[2][0];
            s64 det = cx * e[0][0] + cy * e[0][1] + cz * e[0][2];
            opz = det > 0 ? 1 : (det < 0 ? -1 : 0);
        }
        SW(0x14C) = fl;
        if (mode == 2) {
            if (opz == 0) {
                goto cull;
            }
            if (opz < 0 && FL_BIT(fl, 30)) {
                opz = 1;
            }
        } else if (opz <= 0) {
            /* modes 0 / 3: a back (or edge-on) face only when two-sided, then drawn as a front face */
            if (!FL_BIT(fl, 30)) {
                goto cull;
            }
            opz = 1;
        }
#if !NDS_ENTRY_CULL_FIRST
        /* off screen: every corner beyond the same edge (corners behind the eye count as beyond none) */
        {
            int out_l = 1, out_r = 1, out_t = 1, out_b = 1, behind = 1;
            for (int k = 0; k < 4; k++) {
                s32 ez = e[k][2];
                if (ez <= 0) {
                    out_l = out_r = out_t = out_b = 0;
                    continue;
                }
                behind = 0;
                {
                    s32 px = hh * e[k][0] + ofx * ez;
                    s32 py = hh * e[k][1] + ofy * ez;
                    if (px >= 0) out_l = 0;
                    if (px < 0x140 * ez) out_r = 0;
                    if (py >= 0) out_t = 0;
                    if (py < 0xF0 * ez) out_b = 0;
                }
            }
            if (behind || out_l || out_r || out_t || out_b) {
                goto cull;
            }
        }
#endif
        code = (fl & 0x2FFFFFF) | 0x2C000000;
        if (z[0] < z[1]) { n2 = z[0]; f2 = z[1]; } else { n2 = z[1]; f2 = z[0]; }
        if (z[2] < z[3]) { near = z[2]; far = z[3]; } else { near = z[3]; far = z[2]; }
        if (n2 < near) near = n2;
        if (far < f2) far = f2;
        z0 = z[0];
        if (fl < 0) {
            if (!FL_BIT(fl, 27)) {
                z0 = far;
            }
        } else {
            if (far < 0xC1) {
                goto cull;
            }
            if FL_BIT(fl, 27) {
                z0 = far - 0x10;
            } else {
                z0 = (far + ((z[0] + z[1] + z[2] + z[3]) >> 2)) >> 1;
            }
        }
        if (!FL_BIT(fl, 28)) {
            code = nm_dpcs(code, z[3]);
            wk->fog = *((u8 *)SPAD(0x100) + (PS1_SRAV(z0, fogsh) & 0x1F)) << 16;
        }
        wk->code = code;
        fog = wk->fog;
        if (fl < 0 && FL_BIT(fl, 27)) {
            z0 = 0x3E80;
        }
        if (mode == 2 && opz < 0) {
            if (!((s32)SW(0x1C0) < near) || FL_BIT(fl, 24)) {
                goto cull;
            }
            if (!FL_BIT(fl, 30)) {
                code = 0x2C010101;
                z0 = far;
                goto draw;
            }
        }
        if (FL_BIT(fl, 29) && near >= 0x181) {
            goto draw;
        }
        if (mode == 2 && fl > 0 && far < (s32)SW(0x1C0)) {
            /* a face nearer than the player over the middle of the screen goes see-through (scratchpad 0x7C) */
            s16 s[4][2];
            for (int k = 0; k < 4; k++) nm_screen(e[k], s[k]);
            if (s[0][0] < s[1][0]) { n2 = s[0][0]; f2 = s[1][0]; } else { n2 = s[1][0]; f2 = s[0][0]; }
            if (s[2][0] < s[3][0]) { near = s[2][0]; far = s[3][0]; } else { near = s[3][0]; far = s[2][0]; }
            if (n2 < near) near = n2;
            if (far < f2) far = f2;
            if (far >= 0x97 && near < 0xAA) {
                if (s[0][1] < s[1][1]) { n2 = s[0][1]; f2 = s[1][1]; } else { n2 = s[1][1]; f2 = s[0][1]; }
                if (s[2][1] < s[3][1]) { near = s[2][1]; far = s[3][1]; } else { near = s[3][1]; far = s[2][1]; }
                if (n2 < near) near = n2;
                if (far < f2) far = f2;
                if (far >= 0x79 && near < 0xA0) {
                    code |= SW(0x7C);
                }
            }
        }
    draw:
        p = PS1_P(u32, SW(0x70));
        if FL_BIT(fl, 28) {
            u32 *hp;
            if (head <= 1) {
                goto next;
            }
            hp = PS1_P(u32, head);
            PSX_TAG_WORD(p) = tagw | PSX_TAG_WORD(hp);
            PSX_TAG_WORD(hp) = (PS1_A(p) & PSX_TAG_ADDR_MASK) | tagw;
        } else {
            u32 *slot = PS1_P(u32, SW(0x3C)) + (z0 >> 3);
            PSX_TAG_WORD(p) = tagw | PSX_TAG_WORD(slot);
            PSX_TAG_WORD(slot) = PS1_A(p) & PSX_TAG_ADDR_MASK;
            head = PS1_A(p);
        }
        a = ((code >> 3) & 0x1F) | (((code >> 11) & 0x1F) << 5) | (((code >> 19) & 0x1F) << 10);
        p[1] = 0xF0000000u | ((((u32)mtx & 63u) << 22) | (((u32)mtx >> 6) << 19)) | (((code >> 25) & 1u) << 21) | (u32)a;
        p[2] = (clut_tpage_base_clut | fog) | tpage16;
        p[3] = PS1_A(col);
        p[4] = (u16)v[0][0] | ((u32)(u16)v[0][1] << 16);
        p[5] = (u16)v[0][2] | ((u32)(u16)v[1][0] << 16);
        p[6] = (u16)v[1][1] | ((u32)(u16)v[1][2] << 16);
        p[7] = (u16)v[2][0] | ((u32)(u16)v[2][1] << 16);
        p[8] = (u16)v[2][2] | ((u32)(u16)v[3][0] << 16);
        p[9] = (u16)v[3][1] | ((u32)(u16)v[3][2] << 16);
        SW(0x70) += 0x28;
        goto next;
    cull:
        if (!FL_BIT(fl, 28)) {
            head = 0;
        }
    next:
        rec += 4;
        col += 2;
    }
    return 1;
}

int nds_native_entry_mode2(u8 *pair) { return nds_native_entry(pair, 2); }
int nds_native_entry_mode0(u8 *pair) { return nds_native_entry(pair, 0); }
int nds_native_entry_mode3(u8 *pair) { return nds_native_entry(pair, 3); }


/* Native terrain tiles: Tile_draw (subdiv 0) and Tile_draw_subdivided (subdiv 1, the near tiles; no 3 x 3 split, the
 * hardware maps textures in perspective). Same faces, culling, fog, depth cue, uv cells and ordering-table links as the
 * originals; the packet holds the corners' x / z (a tile face is flat: one y) and both uv words. */
static __attribute__((noinline)) int nds_native_tile_impl(u8 *src, SVECTOR *pos, u32 flags, int subdiv) {
    extern TileCell D_800BADB0[];
    TileWork *work = (TileWork *)MEMMAP_PTR(SCRATCHPAD(0x130));
    u32 len = PS1_GET_BYTE_QUAD_WORD(src[0], src[1], src[2], src[3]);
    u32 lst = PS1_GET_BYTE_QUAD_WORD(src[4], src[5], src[6], src[7]);
    u32 n = lst >> 24;
    u32 *corner = PS1_KUSEG_P(u32, lst & PSX_TAG_ADDR_MASK) + TILE_FACE_CORNER_WORD;
    TileUv *uv = PS1_KUSEG_P(TileUv, len & PSX_TAG_ADDR_MASK);
    s32 sc74 = *(u8 *)MEMMAP_PTR(SCRATCHPAD(0x74));
    s32 shift = (len >> 28) + sc74;
    s32 x, y, z;
    u32 head = 0, tile_cell = 0;
    s32 mtx = nds_native_mtx_snapshot();
    const s32 *m;
    s32 ofx, ofy, hh, my0, my1, my2;

    if (mtx < 0) {
        return 0;
    }
    m = nds_native_mtx_cur;
    hh = (s32)(pc_gte.ctrl[26] & 0xFFFFu);
    ofx = (s32)pc_gte.ctrl[24] >> 16;
    ofy = (s32)pc_gte.ctrl[25] >> 16;
    if (flags << 24 > 0x7FFFFFFF) {
        work->attr = PS1_GET_BYTE_QUAD_WORD(src[-4], src[-3], src[-2], src[-1]);
    } else {
        tile_cell = D_800BADB0[flags >> 2 & 0x1F].attr;
        work->uv[0] = D_800BADB0[flags >> 2 & 0x1F].cells;
        work->attr = (tile_cell & 0xFFFF0000) | 0x1D;
        tile_cell &= 0xFF;
    }
    work->clut = work->attr & 0xFFFF0000;
    work->page = work->attr << 16;
    x = (s32)PS1_SLLV((u32)pos->vx, sc74);
    y = (s32)PS1_SLLV((u32)pos->vy, sc74);
    z = (s32)PS1_SLLV((u32)pos->vz, sc74);
    {
        s32 ys = (s16)y; /* every corner of the tile has this height: its column of the rotation is one product per tile */
        my0 = m[1] * ys; my1 = m[4] * ys; my2 = m[7] * ys;
    }
    while (n != 0) {
        u32 c0 = corner[0], c1 = corner[1], c2 = corner[2];
        u32 face_flags = corner[TILE_FACE_FLAGS_WORD - TILE_FACE_CORNER_WORD];
        int tri = TILE_FACE_TRI(face_flags) ? 1 : 0;
        int nv = tri ? 3 : 4;
        s16 vx[4], vz[4], vy = (s16)y;
        s32 e[4][3], zz[4];
        s32 z0, far;
        u32 colour, z2, z3, word, *p, slot;

        n--;
        if (flags & 1) {
            vz[0] = (s16)-(s32)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 0), shift);
            vx[0] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 2), shift);
            vz[1] = (s16)-(s32)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 3), shift);
            vx[1] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c1, 1), shift);
            vz[2] = (s16)-(s32)PS1_SLLV((u32)TILE_CORNER_BYTE(c1, 2), shift);
            vx[2] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 0), shift);
            vz[3] = (s16)-(s32)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 1), shift);
            vx[3] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 3), shift);
        } else {
            vx[0] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 0), shift);
            vz[0] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 2), shift);
            vx[1] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c0, 3), shift);
            vz[1] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c1, 1), shift);
            vx[2] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c1, 2), shift);
            vz[2] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 0), shift);
            vx[3] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 1), shift);
            vz[3] = (s16)PS1_SLLV((u32)TILE_CORNER_BYTE(c2, 3), shift);
        }
        for (int k = 0; k < 4; k++) {
            if (flags & 2) {
                vx[k] = (s16)(x - vx[k]);
                vz[k] = (s16)(z - vz[k]);
            } else {
                vx[k] = (s16)(vx[k] + x);
                vz[k] = (s16)(vz[k] + z);
            }
        }
        for (int k = 0; k < nv; k++) {
            s32 ax = vx[k], az = vz[k];
            e[k][0] = ((m[0] * ax + my0 + m[2] * az) >> 12) + m[9];
            e[k][1] = ((m[3] * ax + my1 + m[5] * az) >> 12) + m[10];
            e[k][2] = ((m[6] * ax + my2 + m[8] * az) >> 12) + m[11];
            zz[k] = nm_clamp(e[k][2], 0, 0xFFFF);
        }
        if (tri) {
            zz[3] = zz[2];
            vx[3] = vx[2];
            vz[3] = vz[2];
        }
        {
            s64 cx = (s64)e[1][1] * e[2][2] - (s64)e[1][2] * e[2][1];
            s64 cy = (s64)e[1][2] * e[2][0] - (s64)e[1][0] * e[2][2];
            s64 cz = (s64)e[1][0] * e[2][1] - (s64)e[1][1] * e[2][0];
            s64 det = cx * e[0][0] + cy * e[0][1] + cz * e[0][2];
            if (det <= 0 && !TILE_FACE_TWO_SIDED(face_flags)) {
                if (subdiv && !tri) {
                    return 1; /* a culled one-sided quad ends the whole list */
                }
                goto culled;
            }
        }
        if (TILE_FACE_CHAINED(face_flags) && head == 0) {
            goto culled;
        }
        {
            int out_l = 1, out_r = 1, out_t = 1, out_b = 1, behind = 1;
            for (int k = 0; k < nv; k++) {
                s32 ez = e[k][2];
                if (ez <= 0) {
                    out_l = out_r = out_t = out_b = 0;
                    continue;
                }
                behind = 0;
                {
                    s32 px = hh * e[k][0] + ofx * ez;
                    s32 py = hh * e[k][1] + ofy * ez;
                    if (px >= 0) out_l = 0;
                    if (px < 0x140 * ez) out_r = 0;
                    if (py >= 0) out_t = 0;
                    if (py < 0xF0 * ez) out_b = 0;
                }
            }
            if (behind || out_l || out_r || out_t || out_b) {
                goto culled;
            }
        }
        colour = (face_flags & 0x3FFFFFF) | (tri ? 0x24000000u : 0x2C000000u);
        if (TILE_FACE_CHAINED(face_flags)) {
            slot = head;
        } else {
            far = zz[0] < zz[1] ? zz[1] : zz[0];
            z0 = zz[2] < zz[3] ? zz[3] : zz[2];
            if (z0 < far) z0 = far;
            if ((*(u8 *)MEMMAP_PTR(SCRATCHPAD(0x78)) & 1) && y >= 0) {
                slot = PS1_GET_SCRATCH_WORD(0x3C) + 0x1F40;
            } else {
                slot = PS1_A(PS1_P(u32, PS1_GET_SCRATCH_WORD(0x3C)) + (z0 >> 3));
            }
        }
        colour = nm_dpcs(colour, tri ? zz[2] : zz[3]);
        work->colour = colour;
        if (!(flags << 24 > 0x7FFFFFFF)) {
            if (flags << 16 > 0x7FFFFFFF) {
                z2 = uv->first;
                z3 = uv->last;
                if (n >= 4) {
                    word = *((u8 *)MEMMAP_PTR(SCRATCHPAD(0x187)) - n);
                    goto have_cell;
                }
            } else {
                z2 = 0x1F0000;
                z3 = 0x1F1F1F00;
            }
            word = tile_cell;
        have_cell:
            word = ((word & 7) << 5) | ((word >> 3) << 13) | ((word & 7) << 21) | ((word >> 3) << 29);
            z2 += word;
            z3 += word;
        } else {
            z2 = uv->first;
            z3 = uv->last;
            if (subdiv) {
                work->uv[0] = z2;
                work->uv[1] = z3;
            }
        }
        p = PS1_P(u32, PS1_GET_SCRATCH_WORD(0x70));
        {
            const u32 tagw = 9u << PSX_TAG_LEN_SHIFT;
            if (TILE_FACE_CHAINED(face_flags)) {
                u32 *hp = PS1_P(u32, slot);
                p[0] = tagw | (hp[0] & 0xFF000000u) | (hp[0] & PSX_TAG_ADDR_MASK);
                hp[0] = (hp[0] & 0xFF000000u) | (PS1_A(p) & PSX_TAG_ADDR_MASK);
            } else {
                u32 *sp = PS1_P(u32, slot);
                p[0] = tagw | *sp;
                *sp = PS1_A(p) & PSX_TAG_ADDR_MASK;
                head = PS1_A(p);
            }
        }
        {
            u32 a = ((colour >> 3) & 0x1F) | (((colour >> 11) & 0x1F) << 5) | (((colour >> 19) & 0x1F) << 10);
            p[1] = 0xF0000000u | ((((u32)mtx & 63u) << 22) | (((u32)mtx >> 6) << 19)) | (((colour >> 25) & 1u) << 21) | ((tri ? 2u : 1u) << 15) | a;
        }
        p[2] = ((work->clut | work->fog) & 0xFFFF0000u) | (work->page >> 16);
        p[3] = z2;
        p[4] = (u16)vx[0] | ((u32)(u16)vz[0] << 16);
        p[5] = (u16)vx[1] | ((u32)(u16)vz[1] << 16);
        p[6] = (u16)vx[2] | ((u32)(u16)vz[2] << 16);
        p[7] = (u16)vx[3] | ((u32)(u16)vz[3] << 16);
        p[8] = (u16)vy;
        p[9] = z3;
        PS1_SET_SCRATCH_WORD(0x70, PS1_GET_SCRATCH_WORD(0x70) + sizeof(TilePacket));
        goto next;
    culled:
        if (!TILE_FACE_CHAINED(face_flags)) {
            head = 0;
        }
    next:
        corner += TILE_FACE_WORDS;
        uv++;
    }
    return 1;
}

int nds_native_tile(u8 *src, SVECTOR *pos, u32 flags) { return nds_native_tile_impl(src, pos, flags, 0); }
int nds_native_tile_subdivided(u8 *src, SVECTOR *pos, u32 flags) { return nds_native_tile_impl(src, pos, flags, 1); }
