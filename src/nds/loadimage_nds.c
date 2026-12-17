/* LoadImage without the bounce buffer: libgpu.c's LoadImage copies the data into a 1 KB stack buffer (memset + memcpy)
 * before feeding the soft GPU. In the long route's slow frames that was ~12 LoadImage calls and ~12 KB per frame, the
 * largest memcpy caller. When the data is word aligned the soft GPU reads it in place; only a partial last word goes
 * through a small buffer, zero-padded as before. Same GP0 / GP1 stream as the original (see libgpu.c). */
#include "psyq/libgpu.h"
#include "gpu_soft.h"

#include <stdint.h>
#include <string.h>

void __real_LoadImage(RECT *rect, u8 *p);

#ifndef NDS_LOADIMAGE_DIRECT
#define NDS_LOADIMAGE_DIRECT 1
#endif

void __wrap_LoadImage(RECT *rect, u8 *p) {
#if NDS_LOADIMAGE_DIRECT
    u32 hdr[3], w;
    u32 left, whole;
    if (rect == NULL || p == NULL || ((uintptr_t)p & 3u) != 0u || rect->w <= 0 || rect->h <= 0 || rect->w > 1024 ||
        rect->h > 512) {
        __real_LoadImage(rect, p);   /* unaligned data, or the original's checks / fatal paths */
        return;
    }
    gpu_soft_gp1((0x04u << 24) | 0u);
    w = 0x01u << 24;
    gpu_soft_gp0(&w, 1);
    hdr[0] = 0xA0u << 24;
    hdr[1] = ((u32)rect->y << 16) | ((u32)rect->x & 0xFFFFu);
    hdr[2] = ((u32)rect->h << 16) | ((u32)rect->w & 0xFFFFu);
    gpu_soft_gp0(hdr, 3);
    left = (u32)rect->w * (u32)rect->h * 2u;
    if ((left + 3u) / 4u >= 16u) {
        gpu_soft_gp1((0x04u << 24) | 2u);
    }
    whole = left & ~3u;
    if (whole) {
        gpu_soft_gp0((const u32 *)(const void *)p, whole / 4u);
    }
    if (left & 3u) {
        u32 tail = 0;
        memcpy(&tail, p + whole, left & 3u);
        gpu_soft_gp0(&tail, 1);
    }
#else
    __real_LoadImage(rect, p);
#endif
}
