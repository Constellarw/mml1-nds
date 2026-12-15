/* PC-sampling profiler for test builds (make EXTRA_CFLAGS=-DMML1_PROF=<start vblank>).
 * Timer 0 interrupts at 1 kHz; the handler takes the interrupted PC from the word the BIOS IRQ entry pushed last
 * (lr_irq, at __sp_irq - 4). After NDS_PROF_SAMPLES samples the buffer, with the active overlays' descriptor addresses
 * (to relocate overlay PCs), is written to fat:/mml1/prof.bin. */
#include "nds_ovl.h"
#include "nds_port.h"

#include "nds_sdk.h"
#include <stdio.h>
#include <string.h>

#ifdef MML1_PROF

#define NDS_PROF_SAMPLES 6000u

extern u8 __sp_irq[];

static u32 s_samples[NDS_PROF_SAMPLES];
static volatile u32 s_n;
static int s_state; /* 0 idle, 1 sampling, 2 dumped */

static void prof_tick(void) {
    u32 n = s_n;
    if (n < NDS_PROF_SAMPLES) {
        s_samples[n] = ((volatile u32 *)__sp_irq)[-1] - 4u;
        s_n = n + 1u;
    }
}

void nds_prof_poll(u32 vblank) {
    if (s_state == 0 && vblank >= (u32)MML1_PROF) {
        s_n = 0;
        timerStart(0, ClockDivider_1024, TIMER_FREQ_1024(1000), prof_tick);
        s_state = 1;
    } else if (s_state == 1 && s_n >= NDS_PROF_SAMPLES) {
        FILE *f;
        int k;
        timerStop(0);
        f = fopen("fat:/mml1/prof.bin", "wb");
        if (f != NULL) {
            u32 hdr[2] = {0x464F5250u, NDS_PROF_SAMPLES};
            fwrite(hdr, 4, 2, f);
            for (k = 0; k < 3; k++) {
                const Mml1OvlDesc *d = nds_ovl_active((Mml1OvlKind)k);
                char id[12];
                u32 addr = (u32)(uintptr_t)d;
                memset(id, 0, sizeof(id));
                if (d != NULL) {
                    strncpy(id, d->id, sizeof(id) - 1u);
                }
                fwrite(id, 1, sizeof(id), f);
                fwrite(&addr, 4, 1, f);
            }
            fwrite(s_samples, 4, NDS_PROF_SAMPLES, f);
            fclose(f);
        }
        s_state = 2;
    }
}

#else

void nds_prof_poll(u32 vblank) {
    (void)vblank;
}

#endif
