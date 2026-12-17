/* pc_clock_lines without a 64-bit division per call (the game's VSync(1) polls it ~22 times per frame; __udivmoddi4
 * was ~1 % of the long route's slow frames). Same value: floor(pc_cd_now() * 263 / 150), carried incrementally. */
#include <stdint.h>
#include "nds_port.h"

uint64_t pc_cd_now(void);
uint32_t __real_pc_clock_lines(void);

#define LINES_NUM 263u   /* PC_CLOCK_LINES_PER_FRAME */
#define LINES_DEN 150u   /* PC_CLOCK_VBLANK_TICKS */

static uint64_t s_cl_now = UINT64_MAX;
static uint32_t s_cl_lines, s_cl_rem;

uint32_t __wrap_pc_clock_lines(void) {
    uint64_t now = pc_cd_now();
    if (now >= s_cl_now && now - s_cl_now < 0x00100000u) {
        uint32_t x = (uint32_t)(now - s_cl_now) * LINES_NUM + s_cl_rem;
        uint32_t q = x / LINES_DEN;
        s_cl_lines += q;
        s_cl_rem = x - q * LINES_DEN;
        s_cl_now = now;
        return s_cl_lines;
    }
    {
        uint64_t p = now * LINES_NUM;
        s_cl_now = now;
        s_cl_lines = (uint32_t)(p / LINES_DEN);
        s_cl_rem = (uint32_t)(p % LINES_DEN);
        return s_cl_lines;
    }
}
