/* memcpy for the DS build, ARM code in main RAM (the startup code copies the ITCM image with memcpy, so it cannot live there).
 * The decompiled draw code copies 8-byte SVECTOR records (halfword aligned) by struct assignment, which GCC lowers to
 * memcpy calls; the library memcpy takes its byte-at-a-time path for anything not word aligned, and that showed up as
 * ~6% of a 3D frame. This version copies word-aligned data with ldm/stm, halfword-aligned data by halfwords and only
 * falls back to bytes when the alignment really is odd.
 * Linked with -Wl,--wrap=memcpy: every memcpy reference resolves here. Overlapping buffers are undefined for memcpy, as before. */
#include <stddef.h>
#include <stdint.h>

#ifdef __arm__
#define ITCM_MEMCPY __attribute__((target("arm"), noinline, optimize("no-tree-loop-distribute-patterns")))
#else
#define ITCM_MEMCPY
#endif

#ifdef NDS_MEMCPY_PLAIN
void *__real_memcpy(void *restrict dst, const void *restrict src, size_t n);
#endif

ITCM_MEMCPY void *__wrap_memcpy(void *restrict dst, const void *restrict src, size_t n) {
#ifdef NDS_MEMCPY_PLAIN
    return __real_memcpy(dst, src, n);
#endif
    uintptr_t a = (uintptr_t)dst | (uintptr_t)src;
    if ((a & 3u) == 0u) {
        uint32_t *d = (uint32_t *)dst;
        const uint32_t *s = (const uint32_t *)src;
#ifdef __arm__
        while (n >= 32) {
            __asm__ volatile("ldmia %0!, {r2-r9}\n\tstmia %1!, {r2-r9}"
                             : "+r"(s), "+r"(d)
                             :
                             : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "memory");
            n -= 32;
        }
#endif
        while (n >= 4) {
            *d++ = *s++;
            n -= 4;
        }
        uint8_t *db = (uint8_t *)d;
        const uint8_t *sb = (const uint8_t *)s;
        while (n--) *db++ = *sb++;
        return dst;
    }
    if ((a & 1u) == 0u) {
        uint16_t *d = (uint16_t *)dst;
        const uint16_t *s = (const uint16_t *)src;
        while (n >= 8) {
            uint16_t x0 = s[0], x1 = s[1], x2 = s[2], x3 = s[3];
            d[0] = x0; d[1] = x1; d[2] = x2; d[3] = x3;
            d += 4; s += 4; n -= 8;
        }
        while (n >= 2) {
            *d++ = *s++;
            n -= 2;
        }
        if (n) *(uint8_t *)d = *(const uint8_t *)s;
        return dst;
    }
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}
