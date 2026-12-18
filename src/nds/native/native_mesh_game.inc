/* Included into game_800203A8.c (see src/nds/patches/game_800203A8.patch) ahead of Player_draw_mesh_parts. */
/* DS native path for the player meshes (Mesh_draw_gouraud_tris / _quads: textured POLY_FT3 / POLY_FT4 records with their uv, CLUT and
 * texture-page words in place). Each face's corners go to eye space on the CPU with the part's GTE rotation/translation (snapshotted once per
 * call), the cull is the sign of the eye-space triple product, the slot the same AVSZ3 / AVSZ4 minus the bias; the record's packet keeps its
 * uv / CLUT / tpage words and its screen-point words carry the native header, the vertex table and the index word for gpu_nds.c. */
extern s32 D_80098550;

#ifndef NDS_MESH_VCACHE
#define NDS_MESH_VCACHE 0   /* A/B 2026-12-17: on 18.9 fps / 5.5% >4vb corridor, off 20.2 / 3.7%; long route equal */
#endif
#if NDS_MESH_VCACHE
/* eye-space corners of the current vertex table, shared by the faces (and the tri / quad calls) that index them: valid
 * while the table address and the GTE control registers (the part's matrix) are unchanged */
static s32 s_mvc[256][3];
static u16 s_mvc_tag[256];
static u16 s_mvc_gen;
static u32 s_mvc_vaddr = 0xFFFFFFFFu, s_mvc_cgen;
extern unsigned int nds_gte_cgen;
#endif
static __attribute__((noinline)) int nds_native_mesh(void *mesh, u32 *ot, u32 *verts, int quad) {
    u32 *hw = mesh;
    u32 *list = PS1_KUSEG_P(u32, hw[quad ? MESH_HDR_QUADS_WORD : MESH_HDR_TRIS_WORD]);
    s32 n = quad ? (s32)((hw[MESH_HDR_COUNTS_WORD] >> 8) & 0xFF) : (s32)(hw[MESH_HDR_COUNTS_WORD] & 0xFF);
    const u32 rec_words = quad ? MESH_QUAD_REC_WORDS : MESH_TRI_REC_WORDS;
    const SVECTOR *vertex;
    u32 *corner_word, *p;
    const s32 *m;
    s32 mtx, zsf;
    u32 rgb, fog, hdr, vaddr, len, nv = quad ? 4u : 3u;

    if (n == 0) {
        return 0; /* the original's empty-list path (one RTPT of whatever the table address names) */
    }
    mtx = nds_native_mtx_snapshot();
    if (mtx < 0) {
        return 0;
    }
    m = nds_native_mtx_cur;
    vertex = PS1_KUSEG_P(SVECTOR, *verts);
    corner_word = list + (quad ? MESH_QUAD_IDX_WORD : MESH_TRI_IDX_WORD);
    p = list + *(u8 *)MEMMAP_PTR(SCRATCHPAD(0)) * (quad ? MESH_QUAD_PRIM_WORDS : MESH_TRI_PRIM_WORDS);
    rgb = PS1_GET_SCRATCH_WORD(0xE4);
    fog = PS1_GET_SCRATCH_WORD(0xE0);
    hdr = 0xF0000000u | ((((u32)mtx & 63u) << 22) | (((u32)mtx >> 6) << 19)) | (((rgb >> 25) & 1u) << 21) | (1u << 18) | ((u32)quad << 17) | (3u << 15) |
          ((rgb >> 3) & 0x1Fu) | (((rgb >> 11) & 0x1Fu) << 5) | (((rgb >> 19) & 0x1Fu) << 10);
    vaddr = PS1_A(vertex);
#if NDS_MESH_VCACHE
    if (vaddr != s_mvc_vaddr || nds_gte_cgen != s_mvc_cgen) {
        s_mvc_vaddr = vaddr;
        s_mvc_cgen = nds_gte_cgen;
        if (++s_mvc_gen == 0) {
            memset(s_mvc_tag, 0, sizeof(s_mvc_tag));
            s_mvc_gen = 1;
        }
    }
#endif
    zsf = (s16)pc_gte.ctrl[quad ? 30 : 29];
    len = (quad ? 9u : 7u) << PSX_TAG_LEN_SHIFT;
    while (n != 0) {
        u32 c = *corner_word;
        s32 e[4][3];
        u32 sum = 0;
        n--;
        for (u32 k = 0; k < nv; k++) {
            u32 vi = (c >> (8u * k)) & 0xFFu;
#if NDS_MESH_VCACHE
            if (s_mvc_tag[vi] != s_mvc_gen) {
                const SVECTOR *v = &vertex[vi];
                s32 x = v->vx, y = v->vy, z = v->vz;
                s_mvc[vi][0] = ((m[0] * x + m[1] * y + m[2] * z) >> 12) + m[9];
                s_mvc[vi][1] = ((m[3] * x + m[4] * y + m[5] * z) >> 12) + m[10];
                s_mvc[vi][2] = ((m[6] * x + m[7] * y + m[8] * z) >> 12) + m[11];
                s_mvc_tag[vi] = s_mvc_gen;
            }
            e[k][0] = s_mvc[vi][0]; e[k][1] = s_mvc[vi][1]; e[k][2] = s_mvc[vi][2];
#else
            const SVECTOR *v = &vertex[vi];
            s32 x = v->vx, y = v->vy, z = v->vz;
            e[k][0] = ((m[0] * x + m[1] * y + m[2] * z) >> 12) + m[9];
            e[k][1] = ((m[3] * x + m[4] * y + m[5] * z) >> 12) + m[10];
            e[k][2] = ((m[6] * x + m[7] * y + m[8] * z) >> 12) + m[11];
#endif
            sum += e[k][2] < 0 ? 0u : (e[k][2] > 0xFFFF ? 0xFFFFu : (u32)e[k][2]);
        }
        {
            s64 cx = (s64)e[1][1] * e[2][2] - (s64)e[1][2] * e[2][1];
            s64 cy = (s64)e[1][2] * e[2][0] - (s64)e[1][0] * e[2][2];
            s64 cz = (s64)e[1][0] * e[2][1] - (s64)e[1][1] * e[2][0];
            if (cx * e[0][0] + cy * e[0][1] + cz * e[0][2] > 0) {
                s32 otz = (s32)(((s64)zsf * (s32)sum) >> 12);
                u32 *slot;
                otz = otz < 0 ? 0 : (otz > 0xFFFF ? 0xFFFF : otz);
                slot = &ot[otz - D_80098550];
                p[3] = (p[3] & 0xFFF8FFFFu) | fog;
                p[0] = len | *slot;
                *slot = PS1_A(p) & PSX_TAG_ADDR_MASK;
                p[1] = hdr;
                p[2] = vaddr;
                p[4] = c;
            }
        }
        corner_word += rec_words;
        p += rec_words;
    }
    return 1;
}
