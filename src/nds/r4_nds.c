#include "nds_ovl.h"
#include "ovl/stgrec.h"
#include "ovl/titlectl.h"
#include "ps1ptr.h"
#include "psyq/libapi.h"
#include "r4.h"
#include "runtime.h"
#include "sha1.h"

#include <stdbool.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void Scene_idle_handler(TitleCtl *arg0);

static void nds_scene_idle_stg(StgRec *arg0) {
    (void)arg0;
}

static void nds_scene_idle_s32(s32 *arg0) {
    (void)arg0;
}

static const Ps1FnTwin main_twins[] = {
    {((void (*)(void))Scene_idle_handler), 1u, ((void (*)(void))nds_scene_idle_stg)},
    {((void (*)(void))Scene_idle_handler), 2u, ((void (*)(void))nds_scene_idle_s32)},
};

typedef struct {
    void *handle;
    const Mml1OvlDesc *desc;
    u32 loaded_tag;
    u32 sig;          /* window_sig() of the window when this overlay was matched */
    char id[16];
} NdsOvlSlot;

typedef struct {
    u32 kind;
    u32 tag;
    u32 sig;
    s16 manifest_idx;
} NdsTagCacheEntry;

static const Ps1FnTable *table;
static const Ps1OvlSet *legacy_overlays;
static const Ps1FnTwin *twins = main_twins;
static u32 ntwins = (u32)(sizeof(main_twins) / sizeof(main_twins[0]));

static NdsOvlSlot slots[MML1_OVL_WINDOW_COUNT];
static NdsTagCacheEntry tag_cache[64];
static u32 tag_cache_count;
static char last_err[160];

static const u32 window_bases[MML1_OVL_WINDOW_COUNT] = {0x800D8800u, 0x80100000u, 0x801D8000u};
static const u32 window_ends[MML1_OVL_WINDOW_COUNT] = {0x80100000u, 0x801D8000u, 0x80200000u};

static void set_err(const char *msg) {
    snprintf(last_err, sizeof(last_err), "%s", msg ? msg : "");
}

const char *nds_ovl_last_error(void) {
    return last_err;
}

void pc_r4_install(const Ps1FnTable *t) {
    table = t;
}

void pc_r4_install_overlays(const Ps1OvlSet *set) {
    legacy_overlays = set;
}

void pc_r4_install_twins(const Ps1FnTwin *t, u32 count) {
    twins = t;
    ntwins = t != NULL ? count : 0u;
}

void nds_ovl_init(void) {
    memset(slots, 0, sizeof(slots));
    tag_cache_count = 0;
    last_err[0] = '\0';
    pc_r4_install_twins(main_twins, (u32)(sizeof(main_twins) / sizeof(main_twins[0])));
}

static long floor_index(const Ps1FnTable *t, u32 addr) {
    long lo = 0, hi = (long)t->count - 1, found = -1;

    while (lo <= hi) {
        long mid = lo + (hi - lo) / 2;
        if (t->entries[mid].addr <= addr) {
            found = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return found;
}

static int window_index_of(u32 addr) {
    int i;
    for (i = 0; i < MML1_OVL_WINDOW_COUNT; i++) {
        if (addr >= window_bases[i] && addr < window_ends[i]) {
            return i;
        }
    }
    return -1;
}

void nds_ovl_unload_slot(u32 kind) {
    if (kind >= MML1_OVL_WINDOW_COUNT) {
        return;
    }
    if (slots[kind].handle != NULL) {
        dlclose(slots[kind].handle);
        slots[kind].handle = NULL;
    }
    slots[kind].desc = NULL;
    slots[kind].loaded_tag = 0;
    slots[kind].id[0] = '\0';
}

const Mml1OvlDesc *nds_ovl_active(u32 kind) {
    return (kind < MML1_OVL_WINDOW_COUNT) ? slots[kind].desc : NULL;
}

u32 nds_ovl_loaded_tag(u32 kind) {
    return (kind < MML1_OVL_WINDOW_COUNT) ? slots[kind].loaded_tag : 0u;
}

/* The libnds DSL loader stores only the symbol value for an R_ARM_ABS32 relocation against a main-binary symbol and
 * loses the addend kept in place (tools/dsl_fixups.py), so "table + 0x3C" in an overlay reads as "table". The build
 * writes those relocations to <id>.fix next to the .dsl; add the addends back right after dlopen(). */
/* the overlay folder under fat:/mml1 (a comparison build can keep its own overlays next to the normal ones) */
#ifndef NDS_OVL_DIR
#define NDS_OVL_DIR "ovl"
#endif

static int apply_ovl_fixups(const char *id, const Mml1OvlDesc *desc) {
    char path[64];
    FILE *f;
    u32 hdr[3], ent[2], i;
    u8 *base;

    snprintf(path, sizeof(path), "fat:/mml1/" NDS_OVL_DIR "/%s.fix", id);
    f = fopen(path, "rb");
    if (f == NULL) {
        snprintf(path, sizeof(path), "nitro:/ovl/%s.fix", id);
        f = fopen(path, "rb");
    }
    if (f == NULL) {
        snprintf(last_err, sizeof(last_err), "missing %s.fix next to %s.dsl", id, id);
        return -1;
    }
    if (fread(hdr, 4, 3, f) != 3 || hdr[0] != 0x3158464Du /* "MFX1" */) {
        fclose(f);
        snprintf(last_err, sizeof(last_err), "bad %s.fix", id);
        return -1;
    }
    base = (u8 *)desc - hdr[1];
    for (i = 0; i < hdr[2]; i++) {
        if (fread(ent, 4, 2, f) != 2) {
            fclose(f);
            snprintf(last_err, sizeof(last_err), "short %s.fix", id);
            return -1;
        }
        *(u32 *)(base + ent[0]) += ent[1];
    }
    fclose(f);
    return 0;
}

static int load_manifest_idx(u32 idx, u32 tag_word) {
    const Mml1OvlManifestEntry *e = &g_mml1_ovl_manifest[idx];
    char path[64];
    void *h;
    const Mml1OvlDesc *desc;

    if (slots[e->kind].handle != NULL && strcmp(slots[e->kind].id, e->id) == 0) {
        slots[e->kind].loaded_tag = tag_word;
        return 0;
    }

    nds_ovl_unload_slot(e->kind);

    snprintf(path, sizeof(path), "fat:/mml1/" NDS_OVL_DIR "/%s.dsl", e->id);
    h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (h == NULL) {
        snprintf(path, sizeof(path), "nitro:/ovl/%s.dsl", e->id);
        h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    if (h == NULL) {
        const char *de = dlerror();
        snprintf(last_err, sizeof(last_err), "dlopen %s failed: %s", e->id, de ? de : "unknown");
        return -1;
    }

    desc = (const Mml1OvlDesc *)dlsym(h, "mml1_ovl_desc");
    if (desc == NULL || desc->table == NULL) {
        dlclose(h);
        snprintf(last_err, sizeof(last_err), "dlsym mml1_ovl_desc missing in %s.dsl", e->id);
        return -1;
    }

    if (apply_ovl_fixups(e->id, desc) != 0) {
        dlclose(h);
        return -1;
    }

    slots[e->kind].handle = h;
    slots[e->kind].desc = desc;
    slots[e->kind].loaded_tag = tag_word;
    snprintf(slots[e->kind].id, sizeof(slots[e->kind].id), "%s", e->id);
    last_err[0] = '\0';
    return 0;
}

int nds_ovl_load_by_id(const char *id) {
    u32 i;
    if (id == NULL) {
        set_err("null overlay id");
        return -1;
    }
    for (i = 0; i < g_mml1_ovl_manifest_count; i++) {
        if (strcmp(g_mml1_ovl_manifest[i].id, id) == 0) {
            return load_manifest_idx(i, 0xFFFFFFFFu);
        }
    }
    snprintf(last_err, sizeof(last_err), "unknown overlay id: %s", id);
    return -1;
}

static int identify_by_sha1(u32 kind) {
    u8 idx_order[48];
    u32 count = 0;
    u32 i, j;
    PcSha1 ctx;
    u32 hashed = 0;
    const u8 *ram_base;

    for (i = 0; i < g_mml1_ovl_manifest_count && count < 48; i++) {
        if (g_mml1_ovl_manifest[i].kind == kind) {
            idx_order[count++] = (u8)i;
        }
    }
    if (count == 0) {
        return -1;
    }
    /* Insertion sort by expected_size ascending so one streaming SHA-1 checks all candidates */
    for (i = 1; i < count; i++) {
        u8 key = idx_order[i];
        u32 key_sz = g_mml1_ovl_manifest[key].expected_size;
        j = i;
        while (j > 0 && g_mml1_ovl_manifest[idx_order[j - 1]].expected_size > key_sz) {
            idx_order[j] = idx_order[j - 1];
            j--;
        }
        idx_order[j] = key;
    }

    ram_base = (const u8 *)ps1_to_host(window_bases[kind]);
    pc_sha1_init(&ctx);
    for (i = 0; i < count; i++) {
        const Mml1OvlManifestEntry *e = &g_mml1_ovl_manifest[idx_order[i]];
        PcSha1 snap;
        uint8_t digest[20];

        if (e->expected_size > hashed) {
            pc_sha1_update(&ctx, ram_base + hashed, e->expected_size - hashed);
            hashed = e->expected_size;
        }
        snap = ctx;
        pc_sha1_final(&snap, digest);
        if (memcmp(digest, e->sha1, 20) == 0) {
            return (int)idx_order[i];
        }
    }
    return -1;
}

/* The first word of an overlay is not unique (several stage overlays start with the same word), so an overlay is known
 * by that word plus a hash of the window's first 256 bytes. */
static u32 window_sig(u32 kind) {
    const u32 *w = (const u32 *)ps1_to_host(window_bases[kind]);
    u32 h = 2166136261u, i;
    for (i = 0; i < 64u; i++) {
        h = (h ^ w[i]) * 16777619u;
    }
    return h;
}

static int s_sync_nocache;   /* sync_slot: identify by SHA-1 even when the tag cache has an entry */

/* force: re-check the window even when its first word did not change (after FlushCache: new code was loaded) */
static int force_single;   /* sync_slot: a code call needs this window; take its only overlay if SHA-1 fails */
static void sync_slot(u32 kind, int force) {
    u32 word = *(const u32 *)ps1_to_host(window_bases[kind]);
    u32 i, sig;
    int m_idx;

    /* a zero first word is an empty window, except when a code call into it found no overlay (s_sync_nocache): some
     * overlays start with a zero header word */
    if ((word == 0 && !s_sync_nocache) || (!force && word == slots[kind].loaded_tag)) {
        return;
    }
    sig = window_sig(kind);
    if (word == slots[kind].loaded_tag && sig == slots[kind].sig) {
        return;
    }
    for (i = 0; i < (s_sync_nocache ? 0u : tag_cache_count); i++) {
        if (tag_cache[i].kind == kind && tag_cache[i].tag == word && tag_cache[i].sig == sig) {
            if (load_manifest_idx((u32)tag_cache[i].manifest_idx, word) != 0) {
                ps1_fatal("overlay load failed: %s", last_err);
            }
            slots[kind].sig = sig;
            return;
        }
    }
    m_idx = identify_by_sha1(kind);
    if (m_idx < 0) {
        /* The game may have changed data in the window since it was loaded (SHA-1 and signature no longer match):
         * fall back to the overlay most recently identified with this first word. Otherwise it could be a non-code
         * chunk written temporarily at window base; keep what is loaded until a code call says otherwise */
        if (s_sync_nocache) {
            return;     /* re-identification after a failed code lookup: only an exact match counts */
        }
        if (slots[kind].desc != NULL && word == slots[kind].loaded_tag) {
            slots[kind].sig = sig;
            return;
        }
        for (i = tag_cache_count; i-- > 0u;) {
            if (tag_cache[i].kind == kind && tag_cache[i].tag == word) {
                if (load_manifest_idx((u32)tag_cache[i].manifest_idx, word) != 0) {
                    ps1_fatal("overlay load failed: %s", last_err);
                }
                slots[kind].sig = sig;
                return;
            }
        }
        if (force_single) {
            /* a window with a single possible overlay (support): its data is already initialized when code is
             * first called, so the SHA-1 of the whole image no longer matches */
            int only = -1, n = 0;
            for (i = 0; i < g_mml1_ovl_manifest_count; i++) {
                if (g_mml1_ovl_manifest[i].kind == kind) { only = (int)i; n++; }
            }
            if (n == 1) {
                if (load_manifest_idx((u32)only, word) != 0) {
                    ps1_fatal("overlay load failed: %s", last_err);
                }
                slots[kind].sig = sig;
            }
        }
        return;
    }
    if (tag_cache_count == (u32)(sizeof(tag_cache) / sizeof(tag_cache[0]))) {
        memmove(&tag_cache[0], &tag_cache[1], (tag_cache_count - 1u) * sizeof(tag_cache[0]));
        tag_cache_count--;
    }
    {
        tag_cache[tag_cache_count].kind = kind;
        tag_cache[tag_cache_count].tag = word;
        tag_cache[tag_cache_count].sig = sig;
        tag_cache[tag_cache_count].manifest_idx = (s16)m_idx;
        tag_cache_count++;
    }
    if (load_manifest_idx((u32)m_idx, word) != 0) {
        ps1_fatal("overlay load failed: %s", last_err);
    }
    slots[kind].sig = sig;
}

void nds_ovl_on_flush_cache(void) {
    u32 k;
    for (k = 0; k < MML1_OVL_WINDOW_COUNT; k++) {
        sync_slot(k, 1);
    }
}

void __main(void) {
}

void FlushCache(void) {
    nds_ovl_on_flush_cache();
}

const char *pc_r4_name(u32 addr) {
    u32 i;
    long k;
    int widx;

    if (table == NULL) {
        return NULL;
    }
    k = floor_index(table, addr);
    if (k >= 0 && table->entries[k].addr == addr) {
        return table->names[k];
    }
    widx = window_index_of(addr);
    if (widx >= 0 && slots[widx].desc != NULL) {
        const Ps1FnTable *t = slots[widx].desc->table;
        k = floor_index(t, addr);
        if (k >= 0 && t->entries[k].addr == addr) {
            return t->names[k];
        }
        return NULL;
    }
    for (i = 0; i < table->lib_count; i++) {
        if (table->lib[i].addr == addr) {
            return table->lib[i].name;
        }
    }
    return NULL;
}

static void (*lookup_overlay_fn(int widx, u32 addr, const Mml1OvlDesc **out_desc))(void) {
    const Mml1OvlDesc *d;
    long k;

    force_single = 1;
    sync_slot((u32)widx, 0);
    force_single = 0;
    d = slots[widx].desc;
    if (d == NULL) {
        u32 word = *(const u32 *)ps1_to_host(window_bases[widx]);
        if (word == 0) {
            ps1_fatal("pc_ps1_fn: 0x%08X in empty overlay window 0x%08X", (unsigned)addr, (unsigned)window_bases[widx]);
        }
        ps1_fatal("pc_ps1_fn: 0x%08X in window 0x%08X (tag 0x%08X): no matching .dsl (%s)",
                  (unsigned)addr, (unsigned)window_bases[widx], (unsigned)word, last_err);
    }
    k = floor_index(d->table, addr);
    if (k >= 0 && d->table->entries[k].addr == addr) {
        if (out_desc != NULL) {
            *out_desc = d;
        }
        return d->table->entries[k].fn;
    }
    /* the window may hold different code with the same first words: identify it again before giving up */
    if (slots[widx].desc == d) {
        slots[widx].sig = 0;
        slots[widx].loaded_tag = 0;
        s_sync_nocache = 1;
        sync_slot((u32)widx, 1);
        s_sync_nocache = 0;
        if (slots[widx].desc != NULL && slots[widx].desc != d) {
            return lookup_overlay_fn(widx, addr, out_desc);
        }
        if (widx == MML1_OVL_STAGE) {
            /* the window's bytes match no overlay (its data already changed): take the current stage's overlay
             * (Game_stage, 0x800C1B60) if it has this function */
            char id[8];
            u32 word = *(const u32 *)ps1_to_host(window_bases[widx]);
            snprintf(id, sizeof(id), "st%02x", (unsigned)*(const u8 *)ps1_to_host(0x800C1B60u));
            if (strcmp(id, d->id) != 0 && nds_ovl_load_by_id(id) == 0 && slots[widx].desc != NULL &&
                slots[widx].desc != d) {
                const Mml1OvlDesc *nd = slots[widx].desc;
                long j = floor_index(nd->table, addr);
                slots[widx].loaded_tag = word;
                slots[widx].sig = window_sig((u32)widx);
                if (j >= 0 && nd->table->entries[j].addr == addr) {
                    if (out_desc != NULL) {
                        *out_desc = nd;
                    }
                    return nd->table->entries[j].fn;
                }
                d = nd;
            }
        }
    }
    ps1_fatal("pc_ps1_fn: 0x%08X not in overlay %s (tag 0x%08X)", (unsigned)addr, d->id, (unsigned)slots[widx].loaded_tag);
}

void (*pc_ps1_fn(u32 addr))(void) {
    long k;
    int widx;
    const char *lib;

    if (table == NULL) {
        ps1_fatal("pc_ps1_fn: R4 table not installed (0x%08X)", (unsigned)addr);
    }
    k = floor_index(table, addr);
    if (k >= 0 && table->entries[k].addr == addr) {
        return table->entries[k].fn;
    }
    widx = window_index_of(addr);
    if (widx >= 0) {
        return lookup_overlay_fn(widx, addr, NULL);
    }
    lib = pc_r4_name(addr);
    if (lib != NULL) {
        ps1_fatal("pc_ps1_fn: 0x%08X is Psy-Q %s (no HLE)", (unsigned)addr, lib);
    }
    ps1_fatal("pc_ps1_fn: 0x%08X not in main table", (unsigned)addr);
}

void (*pc_ps1_fn_as(u32 addr, u32 kind))(void) {
    long k;
    int widx;
    const Mml1OvlDesc *d = NULL;
    void (*fn)(void);
    u32 i;

    if (table == NULL) {
        ps1_fatal("pc_ps1_fn_as: R4 table not installed (0x%08X)", (unsigned)addr);
    }
    k = floor_index(table, addr);
    if (k >= 0 && table->entries[k].addr == addr) {
        fn = table->entries[k].fn;
    } else {
        widx = window_index_of(addr);
        if (widx >= 0) {
            fn = lookup_overlay_fn(widx, addr, &d);
        } else {
            fn = pc_ps1_fn(addr);
        }
    }

    if (kind != 0) {
        for (i = 0; i < ntwins; i++) {
            if (twins[i].fn == fn && twins[i].kind == kind) {
                return twins[i].twin;
            }
        }
        if (d != NULL && d->twins != NULL) {
            for (i = 0; i < d->twin_count; i++) {
                if (d->twins[i].fn == fn && d->twins[i].kind == kind) {
                    return d->twins[i].twin;
                }
            }
        }
    }
    return fn;
}

static long find_fn(const Ps1FnTable *t, void (*fn)(void)) {
    u32 i;
    for (i = 0; i < t->count; i++) {
        if (t->entries[i].fn == fn) {
            return (long)i;
        }
    }
    return -1;
}

u32 pc_ps1_fn_addr(void (*fn)(void)) {
    long i;
    u32 k;

    if (table == NULL) {
        ps1_fatal("pc_ps1_fn_addr: R4 table not installed");
    }
    i = find_fn(table, fn);
    if (i >= 0) {
        return table->entries[i].addr;
    }
    for (k = 0; k < MML1_OVL_WINDOW_COUNT; k++) {
        if (slots[k].desc != NULL) {
            i = find_fn(slots[k].desc->table, fn);
            if (i >= 0) {
                return slots[k].desc->table->entries[i].addr;
            }
        }
    }
    ps1_fatal("pc_ps1_fn_addr: function %p not found", (void *)fn);
}

static void nearest(const Ps1FnTable *t, uintptr_t h, uintptr_t *best, const char **name, int *have) {
    u32 i;
    for (i = 0; i < t->count; i++) {
        uintptr_t f = (uintptr_t)t->entries[i].fn;
        if (f <= h && (!*have || f > *best)) {
            *best = f;
            *name = t->names[i];
            *have = 1;
        }
    }
}

const char *pc_r4_host_name(const void *host, u32 *offset) {
    uintptr_t best = 0, h = (uintptr_t)host;
    const char *name = NULL;
    int have = 0;
    u32 k;

    if (table == NULL) {
        return NULL;
    }
    nearest(table, h, &best, &name, &have);
    for (k = 0; k < MML1_OVL_WINDOW_COUNT; k++) {
        if (slots[k].desc != NULL) {
            nearest(slots[k].desc->table, h, &best, &name, &have);
        }
    }
    if (have && h - best <= 16384u) {
        if (offset != NULL) {
            *offset = (u32)(h - best);
        }
        return name;
    }
    return NULL;
}
