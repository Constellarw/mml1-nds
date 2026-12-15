#ifndef GPU_TEX_NDS_H
#define GPU_TEX_NDS_H

#include "common.h"

/* PS1 VRAM model for the DS GX renderer (src/nds/gpu_tex_nds.c).
 *
 * The PS1 GPU samples textures and CLUTs out of its 1 MiB VRAM. The DS 3D engine samples texture banks while it
 * renders, which it does continuously while the frame is shown, so a texture bank must never be switched to LCD
 * (CPU-writable) mode while the shown frame uses it. This module therefore:
 *   - keeps every LoadImage/MoveImage/Fill write in a RAM shadow of PS1 VRAM made of 64x16-pixel tiles (2 KiB each,
 *     allocated on first non-zero write; framebuffer clears are never shadowed);
 *   - splits texture VRAM into two halves (A+B and C+D, 8 x 32 KiB slots each) and palette VRAM into F and G: the
 *     frame being built only uses the back half, which the 3D engine is not reading, and the halves swap roles on
 *     every present;
 *   - uploads a PS1 texture page from the shadow into a back-half slot on first use in a frame (or when the shadow
 *     changed since it was uploaded). */

typedef struct {
    u32 tiles_alloc;        /* shadow tiles in RAM */
    u32 tiles_failed;       /* allocations that failed (out of heap): those writes are lost */
    u32 tex_uploads;        /* slot uploads since boot */
    u32 tex_upload_bytes;
    u32 pal_uploads;
    u32 frame_slots_used;   /* slots referenced by the last presented frame */
    u32 frame_tex_overflow; /* binds that found no free slot in the last presented frame */
    u32 frame_pal_overflow;
    u32 swap_waits;         /* times the CPU had to wait for the GX swap before touching the back half */
    u32 load_images;
    u32 move_images;
    u32 region_mask;        /* 64x256 regions ever written */
} NdsTexStats;

void ntex_init(void);
void ntex_reset(void);
void ntex_note_draw_area(u16 x0, u16 y0, u16 x1, u16 y1);

void ntex_load_begin(u16 x, u16 y, u16 w, u16 h);
u32 ntex_load_feed(const u32 *words, u32 max_words);
int ntex_load_active(void);
void ntex_load_cancel(void);

void ntex_move(u16 sx, u16 sy, u16 dx, u16 dy, u16 w, u16 h);
void ntex_fill(u16 x, u16 y, u16 w, u16 h, u16 color15);
u16 ntex_read_pixel(u16 x, u16 y);

/* Selects the PS1 texture (tpage word, CLUT word) for the next polygon. umax is the largest u the polygon samples
 * (only 15bpp pages use it, to size the DS texture). Returns 0 when no slot could be given (draw untextured). */
int ntex_bind(u16 tpage, u16 clut, u8 umax);
void ntex_unbind(void);

void ntex_before_flush(void);
void ntex_after_flush(void);

void ntex_get_stats(NdsTexStats *out);

#endif
