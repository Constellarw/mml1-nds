/* The SPU on the DS sound hardware.
 *
 * The upstream libsnd / libspu HLE (src/pc/psyq) programs the SPU through spu.h. Instead of the PC port's software mixer
 * (24 voices x 44,100 Hz with Gaussian interpolation, far beyond the ARM9 budget), each PS1 voice is streamed into one DS
 * hardware channel: the ARM9 decodes the voice's SPU-ADPCM blocks at the voice's own sample rate into a small PCM ring that
 * the channel loops over, and the hardware does pitch, volume, pan and mixing. A 200 Hz timer keeps every ring ahead of
 * its channel (the played position follows from the real time and the rate) and steps the ADSR envelopes, which reach
 * the hardware as channel volume.
 *
 * Sound RAM is held in 2 KiB pages allocated when non-zero data is first written (VAB bodies only occupy part of the
 * 512 KiB), so the DS (4 MiB) only pays for what a stage loads. CD audio (XA) arrives as 44,100 Hz stereo from the virtual
 * clock and is played at 22,050 Hz on two channels through a jitter ring.
 */
#include <nds.h>
#include <stdlib.h>
#include <string.h>

#include "spu.h"
#include "sound_clock.h"
#include "snd.h"
#include "nds_port.h"
#include "xa.h"

#define PAGE_SHIFT 11u
#define PAGE_SIZE (1u << PAGE_SHIFT)
#define PAGE_COUNT (PC_SPU_RAM_SIZE >> PAGE_SHIFT)
#define HEAP_RESERVE (256u * 1024u)    /* sound RAM pages never take the heap below this */
#define DS_SPU_BUDGET (224u * 1024u)   /* DS (4 MiB): sound RAM beyond this stays silent; DSi keeps all 512 KiB */

#define VOICE_CHANNELS 14              /* DS channels 0..13 for voices, 14/15 for CD audio */
#define RING 1024u                     /* samples per voice ring */
#define TICK_HZ 200u
#define XA_RING 8192u                  /* per side: 433 ms at 18,900 Hz (37,800 Hz input is halved, see xa_out) */

#define XA_LEAD 5600u                  /* jitter buffer (296 ms at 18,900 Hz): the virtual clock writes in bursts of a
                                       * game frame, and a slow 3D frame on the DS takes 80-250 ms */
#define XA_REFILL 2048u                /* after an underrun, silence this far ahead so new audio lands behind a cushion */
#define CLK BUS_CLOCK

static u8 *s_page[PAGE_COUNT];
static u32 s_page_bytes, s_page_failed;
static u32 s_page_stamp[PAGE_COUNT], s_stamp;
static u32 s_xa_frames;

typedef struct {
    PcSpuVoice reg;
    u8 keyed;           /* key on and not finished */
    s8 ch;              /* DS channel, -1 none */
    u8 ended;           /* decoder passed a Loop End without Repeat: rest is silence */
    u8 reverb;
    int phase;
    s32 env;
    u32 env_ctr;
    int endx;
    u32 cur, repeat;    /* next block to decode, repeat address */
    s32 old, older;
    s16 dec[28];
    u8 dec_i;           /* next sample in dec, 28 = empty */
    u32 rate;           /* Hz */
    u32 wpos;           /* samples written into the ring since key on */
    u32 rpos;           /* samples the channel has played since key on (estimate) */
    u32 rrem;           /* remainder of rpos in rate * clock ticks */
    u32 end_pos;        /* wpos at which the data ran out (ended) */
    u8 hw_vol, hw_pan;
} Voice;

static Voice s_v[PC_SPU_VOICES];
static s16 s_ring[VOICE_CHANNELS][RING] __attribute__((aligned(32)));
static s8 s_ch_owner[VOICE_CHANNELS];
static u16 s_main_l = 0x3FFF, s_main_r = 0x3FFF;
static u32 s_last_clk;
static int s_inited;
static PcSpuReverb s_reverb;
static u16 s_reverb_regs[32];

static s16 s_xa[2][XA_RING] __attribute__((aligned(32)));
static int16_t s_xa_vol_l = 0x7FFF, s_xa_vol_r = 0x7FFF;
static u32 s_xa_w, s_xa_r, s_xa_rrem;
static u8 s_xa_on;
static u32 s_xa_rate = 37800u;
static u32 s_xa_idle;
u32 g_xa_starves;   /* debug: CD audio underruns (silence padded) */

/* ---- sound RAM ------------------------------------------------------------------------------------------------- */

/* DS budget exhausted: take the page written longest ago that no keyed voice is playing from. Newer data is what the
 * current stage loaded, so it wins over banks from earlier scenes. */
static u8 *page_steal(u32 p) {
    u32 best = PAGE_COUNT, age = 0;
    for (u32 q = 0; q < PAGE_COUNT; q++) {
        if (s_page[q] == NULL || q == p) continue;
        if (s_stamp - s_page_stamp[q] < age) continue;
        int busy = 0;
        for (int i = 0; i < PC_SPU_VOICES && !busy; i++) {
            busy = s_v[i].keyed && ((s_v[i].cur >> PAGE_SHIFT) == q || (s_v[i].repeat >> PAGE_SHIFT) == q);
        }
        if (busy) continue;
        age = s_stamp - s_page_stamp[q];
        best = q;
    }
    if (best == PAGE_COUNT) return NULL;
    s_page[p] = s_page[best];
    s_page[best] = NULL;
    memset(s_page[p], 0, PAGE_SIZE);
    return s_page[p];
}

static u8 *page_get(u32 p, int alloc) {
    if (s_page[p] == NULL && alloc && !isDSiMode() && s_page_bytes + PAGE_SIZE > DS_SPU_BUDGET) {
        int ime = enterCriticalSection();
        u8 *pg = page_steal(p);
        leaveCriticalSection(ime);
        if (pg == NULL) s_page_failed++;
        return pg;
    }
    if (s_page[p] == NULL && alloc) {
        u32 hf = 0;
        nds_get_ram_stats(NULL, NULL, NULL, NULL, NULL, &hf);
        if (hf < HEAP_RESERVE + PAGE_SIZE) {
            s_page_failed++;
            return NULL;
        }
        s_page[p] = (u8 *)malloc(PAGE_SIZE);
        if (s_page[p] == NULL) {
            s_page_failed++;
            return NULL;
        }
        memset(s_page[p], 0, PAGE_SIZE);
        s_page_bytes += PAGE_SIZE;
    }
    return s_page[p];
}

int pc_spu_write(u32 addr, const void *src, u32 n) {
    const u8 *s = (const u8 *)src;
    if (addr >= PC_SPU_RAM_SIZE || n > PC_SPU_RAM_SIZE - addr || (n != 0 && src == NULL)) {
        return -1;
    }
    while (n) {
        u32 p = addr >> PAGE_SHIFT, off = addr & (PAGE_SIZE - 1u);
        u32 k = PAGE_SIZE - off, i;
        u8 *pg;
        if (k > n) k = n;
        pg = s_page[p];
        if (pg == NULL) {
            for (i = 0; i < k && s[i] == 0; i++) {
            }
            if (i < k) pg = page_get(p, 1);
        }
        if (pg != NULL) {
            memcpy(pg + off, s, k);
            s_page_stamp[p] = ++s_stamp;
        }
        s += k;
        addr += k;
        n -= k;
    }
    return 0;
}

int pc_spu_read(u32 addr, void *dst, u32 n) {
    u8 *d = (u8 *)dst;
    if (addr >= PC_SPU_RAM_SIZE || n > PC_SPU_RAM_SIZE - addr || (n != 0 && dst == NULL)) {
        return -1;
    }
    while (n) {
        u32 p = addr >> PAGE_SHIFT, off = addr & (PAGE_SIZE - 1u);
        u32 k = PAGE_SIZE - off;
        if (k > n) k = n;
        if (s_page[p]) memcpy(d, s_page[p] + off, k); else memset(d, 0, k);
        d += k;
        addr += k;
        n -= k;
    }
    return 0;
}

u32 pc_spu_dma_span(u32 n) {
    return (n + PC_SPU_DMA_BLOCK_BYTES - 1u) & ~(PC_SPU_DMA_BLOCK_BYTES - 1u);
}

int pc_spu_dma_write(u32 addr, const void *src, u32 src_len, u32 n) {
    (void)n;
    return pc_spu_write(addr, src, src_len);
}

void pc_spu_ram_clear(void) {
    for (u32 p = 0; p < PAGE_COUNT; p++) {
        if (s_page[p]) memset(s_page[p], 0, PAGE_SIZE);
    }
}

/* ---- ADPCM ----------------------------------------------------------------------------------------------------- */

static const s8 k_f0[5] = {0, 60, 115, 98, 122};
static const s8 k_f1[5] = {0, 0, -52, -55, -60};

/* decode the block at v->cur into v->dec and advance v->cur by the block's flags */
static void decode_block(Voice *v) {
    const u8 *b = NULL;
    u32 a = v->cur & (PC_SPU_RAM_SIZE - 1u) & ~15u;
    u8 *pg = s_page[a >> PAGE_SHIFT];
    u32 hdr, flags, shift, filt, i;
    s32 f0, f1, o = v->old, oo = v->older;
    if (pg) b = pg + (a & (PAGE_SIZE - 1u));
    if (b == NULL) {
        memset(v->dec, 0, sizeof(v->dec));
        v->dec_i = 0;
        v->cur = a + 16u;
        return;
    }
    hdr = b[0];
    flags = b[1];
    shift = hdr & 15u;
    filt = (hdr >> 4) & 7u;
    if (shift > 12u) shift = 9u;
    if (filt > 4u) filt = 4u;
    f0 = k_f0[filt];
    f1 = k_f1[filt];
    for (i = 0; i < 28u; i++) {
        s32 nib = (b[2 + (i >> 1)] >> ((i & 1u) << 2)) & 15;
        s32 s = ((s32)(nib << 28) >> 28) << (12 - shift);
        s += (o * f0 + oo * f1 + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->dec[i] = (s16)s;
        oo = o;
        o = s;
    }
    v->old = o;
    v->older = oo;
    v->dec_i = 0;
    if (flags & PC_SPU_FLAG_START) {
        v->repeat = a;
    }
    if (flags & PC_SPU_FLAG_END) {
        v->endx = 1;
        v->cur = v->repeat;
        if (!(flags & PC_SPU_FLAG_REPEAT)) {
            v->ended = 1;
        }
    } else {
        v->cur = a + 16u;
    }
}

/* ---- envelope (psx-spx "SPU Volume and ADSR Generator") ----------------------------------------------------------- */

static void env_params(const Voice *v, int *exp, int *dec, u32 *shift, s32 *step) {
    u16 a1 = v->reg.adsr1, a2 = v->reg.adsr2;
    switch (v->phase) {
    case PC_SPU_PHASE_ATTACK:
        *exp = (a1 >> 15) & 1; *dec = 0; *shift = (a1 >> 10) & 31u; *step = 7 - (s32)((a1 >> 8) & 3u);
        break;
    case PC_SPU_PHASE_DECAY:
        *exp = 1; *dec = 1; *shift = (a1 >> 4) & 15u; *step = -8;
        break;
    case PC_SPU_PHASE_SUSTAIN:
        *exp = (a2 >> 15) & 1; *dec = (a2 >> 14) & 1; *shift = (a2 >> 8) & 31u;
        *step = *dec ? -8 + (s32)((a2 >> 6) & 3u) : 7 - (s32)((a2 >> 6) & 3u);
        break;
    default:
        *exp = (a2 >> 5) & 1; *dec = 1; *shift = a2 & 31u; *step = -8;
        break;
    }
}

/* advance the envelope by n samples at 44,100 Hz */
static void env_run(Voice *v, u32 n) {
    while (n && v->phase != PC_SPU_PHASE_OFF) {
        int exp, dec;
        u32 shift, period;
        s32 step;
        s32 sus = (s32)(((v->reg.adsr1 & 15u) + 1u) * 0x800u);
        env_params(v, &exp, &dec, &shift, &step);
        if (v->phase == PC_SPU_PHASE_SUSTAIN && ((!dec && v->env >= 0x7FFF) || (dec && v->env <= 0))) {
            return;
        }
        period = shift > 11u ? 1u << (shift - 11u) : 1u;
        step = shift < 11u ? step << (11u - shift) : step;
        if (exp && !dec && v->env > 0x6000) period <<= 2;
        if (exp && dec) step = (step * v->env) >> 15;
        if (v->env_ctr + n < period) {
            v->env_ctr += n;
            return;
        }
        n -= period - v->env_ctr;
        v->env_ctr = 0;
        v->env += step;
        if (v->env > 0x7FFF) v->env = 0x7FFF;
        if (v->env < 0) v->env = 0;
        if (v->phase == PC_SPU_PHASE_ATTACK && v->env >= 0x7FFF) {
            v->phase = PC_SPU_PHASE_DECAY;
        } else if (v->phase == PC_SPU_PHASE_DECAY && v->env <= sus) {
            v->phase = PC_SPU_PHASE_SUSTAIN;
        } else if (v->phase == PC_SPU_PHASE_RELEASE && v->env <= 0) {
            v->phase = PC_SPU_PHASE_OFF;
        }
    }
}

/* ---- channels -------------------------------------------------------------------------------------------------- */

static s32 vol_mag(u16 r) {
    if (r & 0x8000u) return 0x4000;            /* sweep mode: not modelled, a middle level */
    s32 v = (s32)(s16)(u16)(r << 1);
    return v < 0 ? -v : v;
}

static u32 pitch_rate(u16 pitch) {
    u32 p = pitch > PC_SPU_PITCH_MAX ? PC_SPU_PITCH_MAX : pitch;
    u32 hz = (p * 44100u) >> 12;
    return hz > 65000u ? 65000u : hz;
}

static void hw_levels(const Voice *v, u8 *vol, u8 *pan) {
    s32 l = (vol_mag(v->reg.vol_l) * v->env) >> 15;
    s32 r = (vol_mag(v->reg.vol_r) * v->env) >> 15;
    s32 m;
    l = (l * vol_mag(s_main_l)) >> 15;
    r = (r * vol_mag(s_main_r)) >> 15;
    m = l > r ? l : r;
    *vol = (u8)(m >> 8);
    *pan = m == 0 ? 64 : (u8)(64 + ((r - l) * 63) / m);
}

static void chan_release(Voice *v) {
    if (v->ch >= 0) {
        soundKill(v->ch);
        s_ch_owner[(int)v->ch] = -1;
        v->ch = -1;
    }
}

/* write ring samples up to target */
static void fill(Voice *v, s16 *ring, u32 target) {
    u32 start = v->wpos;
    while (v->wpos < target) {
        s16 s = 0;
        if (!v->ended || v->dec_i < 28u) {
            if (v->dec_i >= 28u) decode_block(v);
            s = v->dec[v->dec_i++];
            if (v->ended && v->dec_i >= 28u && v->end_pos == 0) v->end_pos = v->wpos + 1u;
        }
        ring[v->wpos & (RING - 1u)] = s;
        v->wpos++;
    }
    if (target > start) {
        u32 a = start & (RING - 1u), b = target & (RING - 1u);
        if (target - start >= RING || b <= a) {
            DC_FlushRange(ring, RING * 2u);
        } else {
            DC_FlushRange(ring + a, (b - a) * 2u);
        }
    }
}

static u32 lead_of(u32 rate) {
    u32 l = rate / 80u + 64u;              /* 2.5 ticks of play */
    return l > RING - 64u ? RING - 64u : l;
}

/* bus-clock ticks per sample of a channel set to rate Hz: the ARM7 programs the timer with 0x1000000 / rate and the
 * sound timer runs at half the bus clock, so this is exact (the nominal rate is off by up to 0.3%, which would drift
 * the estimate through a whole ring within a minute) */
static inline u32 hw_period(u32 rate) {
    return 2u * (0x1000000u / rate);
}

static void advance(Voice *v, u32 dt) {
    u32 per = hw_period(v->rate);
    u64 t = (u64)dt + v->rrem;
    v->rpos += (u32)(t / per);
    v->rrem = (u32)(t % per);
}

static void spu_tick(void) {
    u32 now = cpuGetTiming();
    u32 dt = now - s_last_clk;
    u32 n44 = (u32)(((u64)dt * 44100u) / CLK);
    s_last_clk = now;
    for (int i = 0; i < PC_SPU_VOICES; i++) {
        Voice *v = &s_v[i];
        if (!v->keyed) continue;
        env_run(v, n44);
        if (v->ch < 0) {
            if (v->phase == PC_SPU_PHASE_OFF) v->keyed = 0;
            continue;
        }
        advance(v, dt);
        if (v->phase == PC_SPU_PHASE_OFF || (v->ended && v->end_pos && v->rpos >= v->end_pos)) {
            if (v->ended) v->env = 0;
            v->phase = PC_SPU_PHASE_OFF;
            v->keyed = 0;
            chan_release(v);
            continue;
        }
        if (v->wpos < v->rpos) v->wpos = v->rpos;  /* fell behind: skip ahead */
        fill(v, s_ring[(int)v->ch], v->rpos + lead_of(v->rate));
        {
            u8 vol, pan;
            hw_levels(v, &vol, &pan);
            if (vol != v->hw_vol) { soundSetVolume(v->ch, vol); v->hw_vol = vol; }
            if (pan != v->hw_pan) { soundSetPan(v->ch, pan); v->hw_pan = pan; }
        }
    }
    /* CD audio */
    if (s_xa_on) {
        u32 per = hw_period(s_xa_rate);
        u64 t = (u64)dt + s_xa_rrem;
        s_xa_r += (u32)(t / per);
        s_xa_rrem = (u32)(t % per);
        s_xa_idle++;
        if ((s32)(s_xa_w - s_xa_r) < 256) {
            /* starving: pad with silence so the loop does not replay old audio */
            u32 to = s_xa_r + XA_REFILL;
            if (s_xa_idle < TICK_HZ / 8u) g_xa_starves++;   /* data came in the last 125 ms: a real underrun */
            if ((s32)(s_xa_w - s_xa_r) < 0) s_xa_w = s_xa_r;
            while ((s32)(to - s_xa_w) > 0) {
                s_xa[0][s_xa_w & (XA_RING - 1u)] = 0;
                s_xa[1][s_xa_w & (XA_RING - 1u)] = 0;
                s_xa_w++;
            }
            DC_FlushRange(s_xa, sizeof(s_xa));
        }
        if (s_xa_idle > TICK_HZ) {
            /* nothing written for a second: the stream ended */
            soundKill(VOICE_CHANNELS);
            soundKill(VOICE_CHANNELS + 1);
            s_xa_on = 0;
            s_xa_w = 0;     /* the next stream buffers from the ring origin again */
            s_xa_r = 0;
        }
    }
}

static void spu_init(void) {
    if (s_inited) return;
    s_inited = 1;
    soundEnable();
    for (int i = 0; i < VOICE_CHANNELS; i++) s_ch_owner[i] = -1;
    for (int i = 0; i < PC_SPU_VOICES; i++) s_v[i].ch = -1;
    s_last_clk = cpuGetTiming();
    timerStart(1, ClockDivider_1024, TIMER_FREQ_1024((int)TICK_HZ), spu_tick); /* signed: an unsigned rate makes the macro divide unsigned (a 1.5 Hz tick) */
}

static int chan_alloc(int voice) {
    for (int c = 0; c < VOICE_CHANNELS; c++) {
        if (s_ch_owner[c] < 0) { s_ch_owner[c] = (s8)voice; return c; }
    }
    /* steal the quietest voice */
    int best = -1;
    s32 lv = 0x7FFFFFFF;
    for (int c = 0; c < VOICE_CHANNELS; c++) {
        Voice *o = &s_v[(int)s_ch_owner[c]];
        s32 l = o->phase == PC_SPU_PHASE_RELEASE ? o->env >> 2 : o->env;
        if (l < lv) { lv = l; best = c; }
    }
    if (best >= 0) {
        Voice *o = &s_v[(int)s_ch_owner[best]];
        soundKill(best);
        o->ch = -1;
        s_ch_owner[best] = (s8)voice;
    }
    return best;
}

static void key_on_voice(int i) {
    Voice *v = &s_v[i];
    int c;
    chan_release(v);
    v->keyed = 1;
    v->ended = 0;
    v->endx = 0;
    v->phase = PC_SPU_PHASE_ATTACK;
    v->env = 0;
    v->env_ctr = 0;
    v->cur = v->reg.start & ~15u;
    v->repeat = v->reg.repeat & ~15u;
    v->old = v->older = 0;
    v->dec_i = 28;
    v->rate = pitch_rate(v->reg.pitch);
    v->wpos = v->rpos = v->rrem = v->end_pos = 0;
    v->hw_vol = 0;
    v->hw_pan = 64;
    if (v->rate == 0) return;
    c = chan_alloc(i);
    if (c < 0) return;
    fill(v, s_ring[c], lead_of(v->rate));
}

/* ---- spu.h ------------------------------------------------------------------------------------------------------- */

void pc_spu_reset(void) {
    spu_init();
    int ime = enterCriticalSection();
    for (int i = 0; i < PC_SPU_VOICES; i++) {
        chan_release(&s_v[i]);
        memset(&s_v[i], 0, sizeof(Voice));
        s_v[i].ch = -1;
    }
    leaveCriticalSection(ime);
    pc_spu_ram_clear();
}

int pc_spu_voice_set(int i, const PcSpuVoice *p) {
    Voice *v;
    int ime;
    if (i < 0 || i >= PC_SPU_VOICES || p == NULL) return -1;
    spu_init();
    v = &s_v[i];
    ime = enterCriticalSection();
    if (p->set & PC_SPU_SET_VOL) { v->reg.vol_l = p->vol_l; v->reg.vol_r = p->vol_r; }
    if (p->set & PC_SPU_SET_START) v->reg.start = p->start;
    if (p->set & PC_SPU_SET_REPEAT) { v->reg.repeat = p->repeat; v->repeat = p->repeat & ~15u; }
    if (p->set & PC_SPU_SET_ADSR) { v->reg.adsr1 = p->adsr1; v->reg.adsr2 = p->adsr2; }
    if (p->set & PC_SPU_SET_PITCH) {
        v->reg.pitch = p->pitch;
        if (v->keyed && v->ch >= 0) {
            u32 now = cpuGetTiming();
            advance(v, now - s_last_clk);     /* settle the played position at the old rate up to now */
            {
                /* keep the tick's next advance (from s_last_clk) from re-counting [s_last_clk, now) at the new rate */
                u32 r = pitch_rate(p->pitch);
                u32 per = hw_period(r);
                u32 span = now - s_last_clk;
                v->rpos -= span / per;
                v->rrem = 0;
                v->rate = r;
            }
            if (v->rate) soundSetFreq(v->ch, (u16)v->rate);
        }
    }
    leaveCriticalSection(ime);
    return 0;
}

void pc_spu_key_on(u32 mask) {
    spu_init();
    for (int i = 0; i < PC_SPU_VOICES; i++) {
        if (mask & (1u << i)) {
            int ime = enterCriticalSection();
            int c;
            key_on_voice(i);
            c = -1;
            for (int k = 0; k < VOICE_CHANNELS; k++) {
                if (s_ch_owner[k] == i) c = k;
            }
            leaveCriticalSection(ime);
            if (c >= 0) {
                /* the FIFO call waits on the ARM7: interrupts on. The tick ignores the voice until ch is set. */
                soundPlaySampleChannel(c, s_ring[c], SoundFormat_16Bit, RING * 2u, (u16)s_v[i].rate, 0, 64, true, 0);
                ime = enterCriticalSection();
                if (s_ch_owner[c] == i) {
                    s_v[i].ch = (s8)c;
                    s_v[i].rpos = 0;
                    s_v[i].rrem = 0;
                }
                leaveCriticalSection(ime);
            }
        }
    }
}

void pc_spu_key_off(u32 mask) {
    int ime = enterCriticalSection();
    for (int i = 0; i < PC_SPU_VOICES; i++) {
        if ((mask & (1u << i)) && s_v[i].keyed && s_v[i].phase != PC_SPU_PHASE_OFF) {
            s_v[i].phase = PC_SPU_PHASE_RELEASE;
            s_v[i].env_ctr = 0;
        }
    }
    leaveCriticalSection(ime);
}

int pc_spu_voice_regs(int i, PcSpuVoice *p) {
    if (i < 0 || i >= PC_SPU_VOICES || p == NULL) return -1;
    *p = s_v[i].reg;
    p->set = PC_SPU_SET_ALL;
    return 0;
}

PcSpuVoiceState pc_spu_voice_state(int i) {
    PcSpuVoiceState st;
    memset(&st, 0, sizeof(st));
    if (i < 0 || i >= PC_SPU_VOICES) return st;
    const Voice *v = &s_v[i];
    st.envx = (u16)(v->keyed ? v->env : 0);
    st.phase = v->keyed ? v->phase : PC_SPU_PHASE_OFF;
    st.endx = v->endx || !v->keyed;
    st.current = v->cur;
    st.repeat = v->repeat;
    st.counter = 0;
    return st;
}

void pc_spu_main_volume(u16 vol_l, u16 vol_r) {
    s_main_l = vol_l;
    s_main_r = vol_r;
}

/* reverb: not rendered; the registers and type are kept for the HLE's reads */
void pc_spu_reverb_set(const PcSpuReverb *p) { if (p) s_reverb = *p; }
PcSpuReverb pc_spu_reverb_get(void) { return s_reverb; }
void pc_spu_reverb_voice(int v, int on) { if (v >= 0 && v < PC_SPU_VOICES) s_v[v].reverb = (u8)(on != 0); }
int pc_spu_reverb_active(void) { return 0; }
void pc_spu_reverb_reg_write(u32 reg, u16 value) {
    if (reg >= PC_SPU_REG_REVERB && reg < PC_SPU_REG_REVERB + 64u) s_reverb_regs[(reg - PC_SPU_REG_REVERB) >> 1] = value;
}
u16 pc_spu_reverb_reg_read(u32 reg) {
    if (reg >= PC_SPU_REG_REVERB && reg < PC_SPU_REG_REVERB + 64u) return s_reverb_regs[(reg - PC_SPU_REG_REVERB) >> 1];
    return 0;
}
int pc_spu_reverb_preset(u32 type, u16 *regs, u16 *mbase) {
    (void)type;
    if (regs) memset(regs, 0, 32 * sizeof(u16));
    if (mbase) *mbase = 0;
    return 0;
}

/* ---- CD audio ---------------------------------------------------------------------------------------------------- */

/* 3/4 of full scale: XA music is mastered hot and the DS mixer clips where the voices add on top */
static inline u8 xa_hw_vol(s32 v) {
    return (u8)((v * 3) >> 10);
}

/* CD audio at its native rate (37,800 or 18,900 Hz, after the CdMix volume matrix) straight from the XA decoder: the DS
 * channels play that rate directly, so no resampler runs on the ARM9. */
static void xa_reverse(s16 *a, u32 lo, u32 hi) {
    while (hi > lo + 1u) {
        s16 t = a[lo];
        a[lo++] = a[--hi];
        a[hi] = t;
    }
}

static void xa_write(const s16 *lr, u32 frames, u32 rate) {
    int ime;
    if (lr == NULL || frames == 0 || rate == 0) return;
    spu_init();
    s_xa_frames += frames;
    ime = enterCriticalSection();
    if (s_xa_on && rate != s_xa_rate) {
        s_xa_rate = rate;
        soundSetFreq(VOICE_CHANNELS, (u16)rate);
        soundSetFreq(VOICE_CHANNELS + 1, (u16)rate);
    }
    s_xa_rate = rate;
    if (s_xa_on && (s32)(s_xa_w - s_xa_r) > (s32)(XA_RING - 512u)) {
        leaveCriticalSection(ime);
        return;     /* far ahead of the player: drop */
    }
    if (s_xa_on && (s32)(s_xa_w - s_xa_r) < 0) s_xa_w = s_xa_r;
    for (u32 f = 0; f < frames; f++) {
        u32 k = s_xa_w & (XA_RING - 1u);
        s_xa[0][k] = lr[2 * f];
        s_xa[1][k] = lr[2 * f + 1];
        s_xa_w++;
    }
    s_xa_idle = 0;
    DC_FlushRange(s_xa, sizeof(s_xa));
    if (!s_xa_on && s_xa_w >= XA_LEAD) {
        s32 l = s_xa_vol_l < 0 ? 0 : s_xa_vol_l, r = s_xa_vol_r < 0 ? 0 : s_xa_vol_r;
        u32 from = (s_xa_w - XA_LEAD) & (XA_RING - 1u);
        /* play from the oldest buffered sample: rotate it to the ring origin the channels start at (in place, by
         * three reversals, so no second ring-sized buffer is needed) */
        for (int side = 0; side < 2; side++) {
            xa_reverse(s_xa[side], 0, from);
            xa_reverse(s_xa[side], from, XA_RING);
            xa_reverse(s_xa[side], 0, XA_RING);
        }
        s_xa_w = XA_LEAD;
        s_xa_r = 0;
        s_xa_rrem = 0;
        DC_FlushRange(s_xa, sizeof(s_xa));
        s_xa_on = 1;
        leaveCriticalSection(ime);
        soundPlaySampleChannel(VOICE_CHANNELS, s_xa[0], SoundFormat_16Bit, XA_RING * 2u, (u16)rate, xa_hw_vol(l), 0, true, 0);
        soundPlaySampleChannel(VOICE_CHANNELS + 1, s_xa[1], SoundFormat_16Bit, XA_RING * 2u, (u16)rate, xa_hw_vol(r), 127, true, 0);
        return;
    }
    leaveCriticalSection(ime);
}

/* 37,800 Hz CD audio is halved to 18,900 Hz (pairs averaged) before it is buffered: the same ring then holds twice the
 * time (433 ms, lead 296 ms), so a slow 3D frame (the virtual clock writes once per game frame, 100-250 ms apart in
 * fights) no longer runs the DS channels dry, and the DS speaker loses nothing audible */
static s32 s_xa_half_l, s_xa_half_r;
static u8 s_xa_half_odd;
static void xa_out(const s16 *stereo, u32 frames, u32 rate, void *user) {
    s16 tmp[2 * 64];
    u32 n = 0;
    (void)user;
    if (stereo == NULL || rate < 30000u) {
        s_xa_half_odd = 0;
        xa_write(stereo, frames, rate);
        return;
    }
    for (u32 f = 0; f < frames; f++) {
        if (!s_xa_half_odd) {
            s_xa_half_l = stereo[2 * f];
            s_xa_half_r = stereo[2 * f + 1];
            s_xa_half_odd = 1;
            continue;
        }
        tmp[2 * n] = (s16)((s_xa_half_l + stereo[2 * f]) >> 1);
        tmp[2 * n + 1] = (s16)((s_xa_half_r + stereo[2 * f + 1]) >> 1);
        s_xa_half_odd = 0;
        if (++n == 64u) {
            xa_write(tmp, n, rate / 2u);
            n = 0;
        }
    }
    if (n) xa_write(tmp, n, rate / 2u);
}

/* SsSetSerialVol: the CD input volume */
unsigned pc_spu_cd_input(const int16_t *lr, unsigned frames, int16_t vol_l, int16_t vol_r) {
    (void)lr;
    s_xa_vol_l = vol_l;
    s_xa_vol_r = vol_r;
    if (s_xa_on) {
        s32 l = vol_l < 0 ? 0 : vol_l, r = vol_r < 0 ? 0 : vol_r;
        soundSetVolume(VOICE_CHANNELS, xa_hw_vol(l));
        soundSetVolume(VOICE_CHANNELS + 1, xa_hw_vol(r));
    }
    return frames;
}

unsigned pc_spu_cd_queued(void) {
    return s_xa_on ? (unsigned)(s_xa_w - s_xa_r) * 2u : 0u;
}

void pc_spu_cd_volume(int16_t *lr) {
    if (lr) { lr[0] = s_xa_vol_l; lr[1] = s_xa_vol_r; }
}

/* ---- sink -------------------------------------------------------------------------------------------------------- */

static void sink_render(void *ctx, u32 nframes) { (void)ctx; (void)nframes; }
static void sink_cd_input(void *ctx, const s16 *lr, u32 nframes) {
    (void)ctx;
    (void)lr;
    (void)nframes;     /* CD audio goes through xa_out at its native rate */
}
static PcXaSink s_xa_sink;
static void sink_seq_tick(void *ctx) { (void)ctx; pc_snd_seq_tick(); }

void nds_audio_init(void) {
    PcSoundSink sink;
    spu_init();
    memset(&sink, 0, sizeof(sink));
    sink.render = sink_render;
    sink.cd_input = sink_cd_input;
    sink.seq_tick = sink_seq_tick;
    pc_sound_set_sink(&sink);
    pc_xa_sink_init(&s_xa_sink, NULL, xa_out, NULL);
    pc_xa_sink_install(&s_xa_sink);
}

void nds_audio_stats(u32 *pages_kib, u32 *failed, u32 *active) {
    u32 a = 0;
    for (int i = 0; i < PC_SPU_VOICES; i++) a += s_v[i].keyed && s_v[i].ch >= 0;
    if (pages_kib) *pages_kib = s_page_bytes >> 10;
    if (failed) *failed = s_xa_frames >> 10;
    if (active) *active = a;
}
