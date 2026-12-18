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
    hdr = 0xF0000000u | ((((u32)mtx & 63u) << 22) | (((u32)mtx >> 6) << 19)) | (3u << 15) |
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

#ifndef NDS_NATIVE_TEXTURED
#define NDS_NATIVE_TEXTURED 1
#endif
#if NDS_NATIVE_TEXTURED
static NbEye s_mt_eye[256];
static u16 s_mt_tag[256];
static u16 s_mt_gen;

static inline const NbEye *mt_eye(u32 vi, const SVECTOR *verts, const s32 *m) {
    NbEye *e = &s_mt_eye[vi];
    if (s_mt_tag[vi] != s_mt_gen) {
        s32 x = verts[vi].vx, y = verts[vi].vy, z = verts[vi].vz;
        s32 ex = ((m[0] * x + m[1] * y + m[2] * z) >> 12) + m[9];
        s32 ey = ((m[3] * x + m[4] * y + m[5] * z) >> 12) + m[10];
        s_mt_tag[vi] = s_mt_gen;
        e->x = (s16)(ex < -0x8000 ? -0x8000 : (ex > 0x7FFF ? 0x7FFF : ex));
        e->y = (s16)(ey < -0x8000 ? -0x8000 : (ey > 0x7FFF ? 0x7FFF : ey));
        e->z = ((m[6] * x + m[7] * y + m[8] * z) >> 12) + m[11];
    }
    return e;
}

static __attribute__((noinline)) int nds_native_textured(MeshList *mesh, s32 colour, s32 flags) {
    const SVECTOR *verts;
    const s32 *m;
    const MeshFace *face;
    s32 mtx, zsf;
    u32 n, attr, ct, vaddr, base_code, hdr_base;
    int nocull = (flags & 0x40) != 0;
    int nodpcs = (flags & 8) != 0;

    mtx = nds_native_mtx_snapshot();
    if (mtx < 0) {
        return 0;
    }
    if (++s_mt_gen == 0u) {
        memset(s_mt_tag, 0, sizeof(s_mt_tag));
        s_mt_gen = 1u;
    }
    m = nds_native_mtx_cur;
    verts = PS1_P(SVECTOR, mesh->verts);
    vaddr = PS1_A(verts);
    attr = mesh->attr;
    ct = ((attr | *(u32 *)MEMMAP_PTR(SCRATCHPAD(0xE0))) & 0xFFFF0000u) | (attr & 0xFFFFu);
    hdr_base = 0xF0000000u | ((((u32)mtx & 63u) << 22) | (((u32)mtx >> 6) << 19)) | (3u << 15);

    n = mesh->ntri;
    if (n != 0u) {
        u32 plain_hdr = 0;
        base_code = (u32)colour | 0x24000000u;
        if (nodpcs) {
            plain_hdr = hdr_base | (((base_code >> 25) & 1u) << 21) |
                        ((base_code >> 3) & 0x1Fu) | (((base_code >> 11) & 0x1Fu) << 5) | (((base_code >> 19) & 0x1Fu) << 10);
        }
        zsf = (s16)pc_gte.ctrl[29];
        face = PS1_P(MeshFace, mesh->tris);
        for (; n != 0u; n--, face++) {
            u32 v0 = face->vert[0], v1 = face->vert[1], v2 = face->vert[2];
            const NbEye *a = mt_eye(v0, verts, m);
            const NbEye *b = mt_eye(v1, verts, m);
            const NbEye *c = mt_eye(v2, verts, m);
            u32 *p, *slot, hdr;
            s32 otz;
            if (!nocull && !nb_front(a, b, c)) {
                continue;
            }
            if (nodpcs) {
                hdr = plain_hdr;
            } else {
                u32 fc = nm_dpcs(base_code, (s32)nb_sz(c));
                hdr = hdr_base | (((fc >> 25) & 1u) << 21) |
                      ((fc >> 3) & 0x1Fu) | (((fc >> 11) & 0x1Fu) << 5) | (((fc >> 19) & 0x1Fu) << 10);
            }
            p = PS1_P(u32, *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x70)));
            *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x70)) += 0x20u;
            otz = (s32)(((s64)zsf * (s32)(nb_sz(a) + nb_sz(b) + nb_sz(c))) >> 12);
            otz = otz < 0 ? 0 : (otz > 0xFFFF ? 0xFFFF : otz);
            slot = PS1_P(u32, *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x3C))) + ((u32)otz >> 1);
            p[0] = (7u << PSX_TAG_LEN_SHIFT) | *slot;
            *slot = PS1_A(p) & PSX_TAG_ADDR_MASK;
            p[1] = hdr;
            p[2] = ct;
            p[3] = PS1_A(face);
            p[4] = vaddr;
            p[5] = v0 | (v1 << 8) | (v2 << 16);
        }
    }

    n = mesh->nquad;
    if (n != 0u) {
        u32 plain_hdr = 0;
        base_code = (u32)colour | 0x2C000000u;
        if (nodpcs) {
            plain_hdr = hdr_base | (1u << 17) | (((base_code >> 25) & 1u) << 21) |
                        ((base_code >> 3) & 0x1Fu) | (((base_code >> 11) & 0x1Fu) << 5) | (((base_code >> 19) & 0x1Fu) << 10);
        }
        zsf = (s16)pc_gte.ctrl[30];
        face = PS1_P(MeshFace, mesh->quads);
        for (; n != 0u; n--, face++) {
            u32 v0 = face->vert[0], v1 = face->vert[1], v2 = face->vert[2], v3 = face->vert[3];
            const NbEye *a = mt_eye(v0, verts, m);
            const NbEye *b = mt_eye(v1, verts, m);
            const NbEye *c = mt_eye(v2, verts, m);
            const NbEye *d;
            u32 *p, *slot, hdr;
            s32 otz;
            if (!nocull && !nb_front(a, b, c)) {
                continue;
            }
            d = mt_eye(v3, verts, m);
            if (nodpcs) {
                hdr = plain_hdr;
            } else {
                u32 fc = nm_dpcs(base_code, (s32)nb_sz(c));
                hdr = hdr_base | (1u << 17) | (((fc >> 25) & 1u) << 21) |
                      ((fc >> 3) & 0x1Fu) | (((fc >> 11) & 0x1Fu) << 5) | (((fc >> 19) & 0x1Fu) << 10);
            }
            p = PS1_P(u32, *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x70)));
            *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x70)) += 0x28u;
            otz = (s32)(((s64)zsf * (s32)(nb_sz(a) + nb_sz(b) + nb_sz(c) + nb_sz(d))) >> 12);
            otz = otz < 0 ? 0 : (otz > 0xFFFF ? 0xFFFF : otz);
            slot = PS1_P(u32, *(u32 *)MEMMAP_PTR(SCRATCHPAD(0x3C))) + ((u32)otz >> 1);
            p[0] = (9u << PSX_TAG_LEN_SHIFT) | *slot;
            *slot = PS1_A(p) & PSX_TAG_ADDR_MASK;
            p[1] = hdr;
            p[2] = ct;
            p[3] = PS1_A(face);
            p[4] = vaddr;
            p[5] = v0 | (v1 << 8) | (v2 << 16) | (v3 << 24);
        }
    }
    return 1;
}
#endif
