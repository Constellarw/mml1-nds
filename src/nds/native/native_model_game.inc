/* Included into game_800203A8.c (see src/nds/patches/game_800203A8.patch) ahead of Model_draw_jointed_block. */
/* DS native path for the jointed model blocks (enemies, NPCs, vehicles: Model_draw_jointed and its siblings). The PS1 code projects every
 * vertex with the emulated GTE (RTPT), culls by NCLIP on the screen points and writes a POLY_FT3 / POLY_FT4 per visible face. Here the
 * vertices go to eye space natively with the current GTE rotation/translation (snapshotted once per block), the cull is the sign of the eye-space
 * triple product (the sign of NCLIP), the ordering-table slot is the same AVSZ3 / AVSZ4 of the eye depths, and the packet (same slot, same size)
 * names the block's vertex table, the record's uv halfwords and its index word; gpu_nds.c draws it with the geometry engine. */
int nds_native_mtx_snapshot(void);
extern const s32 *nds_native_mtx_cur;

typedef struct { s16 x, y; s32 z; } NbEye;
static NbEye s_nb_eye[128];

static inline int nb_front(const NbEye *a, const NbEye *b, const NbEye *c) {
    s64 cx = (s64)b->y * c->z - (s64)b->z * c->y;
    s64 cy = (s64)b->z * c->x - (s64)b->x * c->z;
    s64 cz = (s64)b->x * c->y - (s64)b->y * c->x;
    return cx * a->x + cy * a->y + cz * a->z > 0;
}

static inline u32 nb_sz(const NbEye *e) {
    return e->z < 0 ? 0u : (e->z > 0xFFFF ? 0xFFFFu : (u32)e->z);
}

static __attribute__((noinline)) int nds_native_block(ModelHead *head) {
    u32 nvert = head->nvert;
    const SVECTOR *vtx;
    const s32 *m;
    const MeshFace *rec;
    s32 mtx, zsf;
    u32 i, n, hdr, ct, rgb, vaddr, w = head->w;

    if (nvert > 128u) {
        return 0;
    }
    mtx = nds_native_mtx_snapshot();
    if (mtx < 0) {
        return 0;
    }
    m = nds_native_mtx_cur;
    vtx = PS1_P(SVECTOR, head->vtx);
    for (i = 0; i < nvert; i++) {
        s32 x = vtx[i].vx, y = vtx[i].vy, z = vtx[i].vz;
        s32 ex = ((m[0] * x + m[1] * y + m[2] * z) >> 12) + m[9];
        s32 ey = ((m[3] * x + m[4] * y + m[5] * z) >> 12) + m[10];
        s_nb_eye[i].x = (s16)(ex < -0x8000 ? -0x8000 : (ex > 0x7FFF ? 0x7FFF : ex));
        s_nb_eye[i].y = (s16)(ey < -0x8000 ? -0x8000 : (ey > 0x7FFF ? 0x7FFF : ey));
        s_nb_eye[i].z = ((m[6] * x + m[7] * y + m[8] * z) >> 12) + m[11];
    }
    rgb = PS1_GET_SCRATCH_WORD(0xE4);
    hdr = 0xF0000000u | ((u32)mtx << 22) | (3u << 15) |
          ((rgb >> 3) & 0x1Fu) | (((rgb >> 11) & 0x1Fu) << 5) | (((rgb >> 19) & 0x1Fu) << 10);
    ct = ((w | PS1_GET_SCRATCH_WORD(0xE0)) & 0xFFFF0000u) | (w & 0xFFFFu) | 0x20u;
    vaddr = PS1_A(vtx);

    zsf = (s16)pc_gte.ctrl[29];
    n = head->ntri;
    rec = PS1_P(MeshFace, head->tri);
    for (; n != 0; n--, rec++) {
        u32 idx = PS1_GET_BYTE_QUAD_WORD(rec->vert[0], rec->vert[1], rec->vert[2], rec->vert[3]);
        const NbEye *a = &s_nb_eye[idx & 0xFF], *b = &s_nb_eye[(idx >> 8) & 0xFF], *c = &s_nb_eye[(idx >> 16) & 0xFF];
        u32 *p, *slot;
        s32 otz;
        u32 depth;
        if (!nb_front(a, b, c)) {
            continue;
        }
        p = PS1_P(u32, PS1_GET_SCRATCH_WORD(0x70));
        PS1_SET_SCRATCH_WORD(0x70, PS1_A(p + 8));
        otz = (s32)(((s64)zsf * (s32)(nb_sz(a) + nb_sz(b) + nb_sz(c))) >> 12);
        otz = otz < 0 ? 0 : (otz > 0xFFFF ? 0xFFFF : otz);
        depth = (u32)otz >> 1;
        if (depth * 4u < 0x2000u) {
            slot = PS1_P(u32, PS1_GET_SCRATCH_WORD(0x3C)) + depth;
            p[0] = (7u << PSX_TAG_LEN_SHIFT) | *slot;
            *slot = PS1_A(p) & PSX_TAG_ADDR_MASK;
            p[1] = hdr;
            p[2] = ct;
            p[3] = PS1_A(rec);
            p[4] = vaddr;
            p[5] = idx;
        }
    }
    zsf = (s16)pc_gte.ctrl[30];
    n = head->nquad;
    rec = PS1_P(MeshFace, head->quad);
    for (; n != 0; n--, rec++) {
        u32 idx = PS1_GET_BYTE_QUAD_WORD(rec->vert[0], rec->vert[1], rec->vert[2], rec->vert[3]);
        const NbEye *a = &s_nb_eye[idx & 0xFF], *b = &s_nb_eye[(idx >> 8) & 0xFF], *c = &s_nb_eye[(idx >> 16) & 0xFF];
        const NbEye *d = &s_nb_eye[idx >> 24];
        u32 *p, *slot;
        s32 otz;
        u32 depth;
        if (!nb_front(a, b, c)) {
            continue;
        }
        p = PS1_P(u32, PS1_GET_SCRATCH_WORD(0x70));
        PS1_SET_SCRATCH_WORD(0x70, PS1_A(p + 10));
        otz = (s32)(((s64)zsf * (s32)(nb_sz(a) + nb_sz(b) + nb_sz(c) + nb_sz(d))) >> 12);
        otz = otz < 0 ? 0 : (otz > 0xFFFF ? 0xFFFF : otz);
        depth = (u32)otz >> 1;
        if (depth * 4u < 0x2000u) {
            slot = PS1_P(u32, PS1_GET_SCRATCH_WORD(0x3C)) + depth;
            p[0] = (9u << PSX_TAG_LEN_SHIFT) | *slot;
            *slot = PS1_A(p) & PSX_TAG_ADDR_MASK;
            p[1] = hdr | (1u << 17);
            p[2] = ct;
            p[3] = PS1_A(rec);
            p[4] = vaddr;
            p[5] = idx;
        }
    }
    return 1;
}
