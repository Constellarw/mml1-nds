#ifndef NDS_PORT_H
#define NDS_PORT_H

#include "common.h"

#include <stddef.h>
#include <stdint.h>

/* Internal platform interfaces for MML1 on Original Nintendo DS (4 MB RAM). */

/* Sub-screen console + GPU telemetry */
typedef struct {
    u32 frame_count;
    u32 poly_submitted;
    u32 poly_dropped_limit;
    u32 vtx_submitted;
    u32 tris_count;
    u32 quads_count;
    u32 rects_count;
    u32 lines_count;
    u32 tex_uploads;
    u32 tex_cache_hits;
    u32 tex_cache_misses;
    u32 tex_cache_evicts;
    u32 vram_tex_bytes_used;
    u32 vram_pal_bytes_used;
    u32 last_clear_rgb;
    u32 last_frame_polys;
    u32 last_frame_dropped;
    u32 region_mask;
} NdsGpuStats;

void nds_gpu_init(void);
void nds_gpu_begin_frame(void);
void nds_gpu_end_frame(void);
void nds_gpu_present(void);
void nds_audio_init(void);
void nds_audio_stats(u32 *pages_kib, u32 *failed, u32 *active);
int nds_gpu_frame_dirty(void);
void nds_gpu_get_stats(NdsGpuStats *out);
void nds_gpu_draw_test_scene(u32 frame_idx);

/* Test-build PC sampling profiler (src/nds/prof_nds.c) */
void nds_prof_poll(u32 vblank);

/* Console / UI helpers */
void nds_console_init(void);
int nds_console_is_active(void);
void nds_console_set_active(int active);

/* Input + Touch L2/R2 */
void nds_pad_init(void);
void nds_pad_poll(void);
void nds_pad_set_script_mask(unsigned short mask);
int nds_pad_l2_held(void);
int nds_pad_r2_held(void);

/* Disc / Flashcard FAT & NitroFS */
typedef enum {
    NDS_DISC_NONE = 0,
    NDS_DISC_RAW_BIN = 1,
    NDS_DISC_PAK = 2
} NdsDiscSource;

int nds_cd_init_storage(void);
int nds_cd_has_disc(void);
NdsDiscSource nds_cd_source_kind(void);
const char *nds_cd_source_path(void);
int nds_cd_open_default(char *err, size_t err_size);

/* Memory card SD persistence */
void nds_card_init(void);
void nds_card_flush(void);

/* Audio phase-1 stubs & telemetry */

/* Memory & self-test diagnostics */
void nds_get_ram_stats(u32 *arena_start, u32 *arena_end, u32 *heap_start, u32 *heap_end, u32 *heap_used, u32 *heap_free);
int nds_run_coro_selftest(char *report, size_t report_size);
int nds_run_gte_selftest(char *report, size_t report_size);
int nds_run_overlay_selftest(char *report, size_t report_size);

/* Ensure g_mml1_dsl_exports stays linked for .dsl dynamic libraries */
void nds_keep_dsl_exports(void);

/* GTE Z-depth cache helpers (src/nds/gte_nds.c) */
uint16_t nds_gte_lookup_z(int16_t sx, int16_t sy, int *found);
void nds_gte_reset_hints(void);
void nds_gte_hints_off(void);

#endif /* NDS_PORT_H */
