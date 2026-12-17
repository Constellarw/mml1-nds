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

#ifdef MML1_PROF_SPIKE
/* spike mode: samples of the current frame go to a frame buffer; nds_prof_frame keeps them only when the frame took
 * at least MML1_PROF_SPIKE vblanks (and dumps at vblank MML1_PROF_END, or when the buffer is full) */
#ifndef MML1_PROF_END
#define MML1_PROF_END 20000u
#endif
#define PROF_FBUF 1024u
static u32 s_fbuf[PROF_FBUF];
static volatile u32 s_fn;
u32 g_prof_spike_frames;
static void prof_tick(void) {
    u32 n = s_fn;
    if (n < PROF_FBUF) {
        s_fbuf[n] = ((volatile u32 *)__sp_irq)[-1] - 4u;
        s_fn = n + 1u;
    }
}
void nds_prof_frame(u32 vb) {
    if (s_state == 1) {
        u32 n = s_fn;
        if (vb >= (u32)MML1_PROF_SPIKE) {
            u32 room = NDS_PROF_SAMPLES - s_n;
            if (n > room) n = room;
            memcpy(&s_samples[s_n], s_fbuf, n * 4u);
            s_n += n;
            g_prof_spike_frames++;
        }
    }
    s_fn = 0;
}
#else
static void prof_tick(void) {
    u32 n = s_n;
    if (n < NDS_PROF_SAMPLES) {
        s_samples[n] = ((volatile u32 *)__sp_irq)[-1] - 4u;
        s_n = n + 1u;
    }
}
void nds_prof_frame(u32 vb) { (void)vb; }
#endif

void nds_prof_poll(u32 vblank) {
    if (s_state == 0 && vblank >= (u32)MML1_PROF) {
        s_n = 0;
        timerStart(0, ClockDivider_1024, TIMER_FREQ_1024(1000), prof_tick);
        s_state = 1;
#ifdef MML1_PROF_SPIKE
    } else if (s_state == 1 && (s_n >= NDS_PROF_SAMPLES || vblank >= (u32)MML1_PROF_END)) {
        u32 nsamp = s_n;
#else
    } else if (s_state == 1 && s_n >= NDS_PROF_SAMPLES) {
        u32 nsamp = NDS_PROF_SAMPLES;
#endif
        FILE *f;
        int k;
        timerStop(0);
        f = fopen("fat:/mml1/prof.bin", "wb");
        if (f != NULL) {
            u32 hdr[2] = {0x464F5250u, nsamp};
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
            fwrite(s_samples, 4, nsamp, f);
            fclose(f);
        }
        s_state = 2;
    }
}

#else

void nds_prof_poll(u32 vblank) {
    (void)vblank;
}
void nds_prof_frame(u32 vb) {
    (void)vb;
}

#endif
