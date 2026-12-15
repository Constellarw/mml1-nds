#include "psyq/libsnd.h"
#include "psyq/libspu.h"
#include "nds_port.h"
#include "runtime.h"
#include "snd.h"

#include <stdint.h>
#include <string.h>

/* Compact Phase-1 NDS audio/SPU/LIBSND implementation:
 * Preserves every Psy-Q API return value, VAB transfer state machine, and
 * 24-voice key shadow within ~9 KiB of BSS (no 512 KiB SPU RAM buffer). */

#define VAB_FORM        0x56414270u
#define VAB_ID_COUNT    16
#define VAB_HEAD_FIXED  (0x20u + 0x800u + 0x200u)
#define VAB_TONE_BLOCK  0x200u
#define VAG_ENTRIES     256
#define SPU_RAM_SIZE    (512u * 1024u)
#define SPU_VOICES      24u
#define VOICE_MASK      ((1u << SPU_VOICES) - 1u)
#define SEQ_ACC_MAX     32
#define SEQ_PER_ACC_MAX 32

typedef struct {
    u8 open;
    u8 done;
    u16 count;
    u32 remaining;
    u32 base;
    u32 offset;
    u16 sizes[VAG_ENTRIES];
} NdsVabMeta;

typedef struct {
    u8 open;
    s16 vab_id;
    s16 count;
    u32 playing_mask;
} NdsSeqAcc;

static PcSndRecord s_records[PC_SND_COUNT];
static PcSndCallObserver s_observer;
static NdsVabMeta s_vabs[VAB_ID_COUNT];
static NdsSeqAcc s_accs[SEQ_ACC_MAX];
static s32 s_reserved_voices;
static s32 s_seq_table_max = 4;
static u32 s_seq_now;
static int s_seq_in_tick;
static u32 s_key_shadow;
static u32 s_pending_off;
static u32 s_pending_on;
static u32 s_total_calls;

static const char *const s_names[PC_SND_COUNT] = {
#define PC_SND_NAME(name) #name,
    PC_SND_FUNCTIONS(PC_SND_NAME)
#undef PC_SND_NAME
};

static u32 le16(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8);
}

static u32 le32(const u8 *p) {
    return le16(p) | (le16(p + 2) << 16);
}

static int ram_span(const u8 *p, u32 n) {
    uintptr_t start = (uintptr_t)ps1ram, at = (uintptr_t)p;
    return at >= start && (at - start) <= PS1_RAM_SIZE && n <= PS1_RAM_SIZE - (at - start);
}

static u32 dma_span(u32 bytes) {
    return (bytes + 63u) & ~63u;
}

const PcSndRecord *pc_snd_record(PcSndFn fn) {
    if ((unsigned)fn >= PC_SND_COUNT) {
        ps1_fatal("pc_snd_record: invalid id %d", (int)fn);
    }
    return &s_records[fn];
}

const char *pc_snd_name(PcSndFn fn) {
    if ((unsigned)fn >= PC_SND_COUNT) {
        ps1_fatal("pc_snd_name: invalid id %d", (int)fn);
    }
    return s_names[fn];
}

s32 pc_snd_find(const char *name) {
    int i;
    if (name == NULL) {
        return -1;
    }
    for (i = 0; i < (int)PC_SND_COUNT; i++) {
        if (strcmp(s_names[i], name) == 0) {
            return i;
        }
    }
    return -1;
}

void pc_snd_note4(PcSndFn fn, s32 a, s32 b, s32 c, s32 d) {
    PcSndRecord *r;
    if ((unsigned)fn >= PC_SND_COUNT) {
        return;
    }
    r = &s_records[fn];
    r->calls++;
    r->arg[0] = a;
    r->arg[1] = b;
    r->arg[2] = c;
    r->arg[3] = d;
    s_total_calls++;
    if (s_observer != NULL) {
        s_observer(fn, a, b, c, d);
    }
}

void pc_snd_note(PcSndFn fn, s32 a, s32 b, s32 c) {
    pc_snd_note4(fn, a, b, c, 0);
}

void pc_snd_observe_calls(PcSndCallObserver observer) {
    s_observer = observer;
}

void pc_snd_spu_reset(void) {
    s_key_shadow = 0;
    s_pending_off = 0;
    s_pending_on = 0;
}

void pc_snd_spu_key_off(u32 mask) {
    mask &= VOICE_MASK;
    s_pending_off |= mask;
    s_pending_on &= ~mask;
}

void pc_snd_spu_key_on(u32 mask) {
    mask &= VOICE_MASK;
    s_pending_on |= mask;
    s_pending_off &= ~mask;
}

void pc_snd_spu_write_keys(u32 off, u32 on) {
    off &= VOICE_MASK;
    on &= VOICE_MASK;
    s_key_shadow &= ~off;
    s_key_shadow |= on;
}

void pc_snd_spu_flush(void) {
    u32 off = s_pending_off, on = s_pending_on;
    s_pending_off = 0;
    s_pending_on = 0;
    pc_snd_spu_write_keys(off, on);
}

u32 pc_snd_spu_pending(void) {
    return s_pending_off | s_pending_on;
}

u32 pc_snd_spu_key_shadow(void) {
    return s_key_shadow;
}

void pc_snd_seq_tick(void) {
    s_seq_in_tick = 1;
    pc_snd_spu_flush();
    s_seq_now++;
    s_seq_in_tick = 0;
}

void pc_snd_seq_flush(void) {
    s_seq_in_tick = 1;
    pc_snd_spu_flush();
    s_seq_in_tick = 0;
}

u32 pc_snd_seq_now(void) {
    return s_seq_now;
}

int pc_snd_seq_in_tick(void) {
    return s_seq_in_tick;
}

s32 pc_snd_reserved_voices(void) {
    return s_reserved_voices;
}

s32 pc_snd_seq_table_max(void) {
    return s_seq_table_max;
}

int pc_snd_seq_open(s32 acc) {
    return acc >= 0 && acc < SEQ_ACC_MAX && s_accs[acc].open;
}

int pc_snd_seq_playing(s32 acc, s32 seq) {
    if (!pc_snd_seq_open(acc) || seq < 0 || seq >= s_accs[acc].count || seq >= SEQ_PER_ACC_MAX) {
        return 0;
    }
    return (s_accs[acc].playing_mask >> (u32)seq) & 1u;
}

int pc_snd_vab_open(s32 id) {
    return id >= 0 && id < VAB_ID_COUNT && s_vabs[id].open;
}

u32 pc_snd_vab_remaining(s32 id) {
    return (pc_snd_vab_open(id) && !s_vabs[id].done) ? s_vabs[id].remaining : 0u;
}

void pc_snd_reset(void) {
    memset(s_records, 0, sizeof(s_records));
    memset(s_vabs, 0, sizeof(s_vabs));
    memset(s_accs, 0, sizeof(s_accs));
    s_reserved_voices = 0;
    s_seq_table_max = 4;
    s_seq_now = 0;
    s_seq_in_tick = 0;
    s_total_calls = 0;
    pc_snd_spu_reset();
}

u32 nds_audio_call_count(void) {
    return s_total_calls;
}

u32 nds_audio_vab_open_count(void) {
    u32 n = 0;
    int i;
    for (i = 0; i < VAB_ID_COUNT; i++) {
        if (s_vabs[i].open) {
            n++;
        }
    }
    return n;
}

/* ---- Psy-Q LIBSND & LIBSPU ------------------------------------------------- */

void SsInit(void) {
    pc_snd_note(PC_SND_SsInit, 0, 0, 0);
}

void SsSetTableSize(void *addr, s16 s_max, s16 t_max) {
    (void)addr;
    pc_snd_note(PC_SND_SsSetTableSize, s_max, t_max, 0);
    if (s_max < 0) s_max = 0;
    if (s_max > SEQ_ACC_MAX) s_max = SEQ_ACC_MAX;
    s_seq_table_max = s_max;
}

void SsSetTickMode(s32 tick_mode) {
    pc_snd_note(PC_SND_SsSetTickMode, tick_mode, 0, 0);
}

void SsSetSerialAttr(s32 s_num, s32 attr, s32 mode) {
    pc_snd_note(PC_SND_SsSetSerialAttr, s_num, attr, mode);
}

void SsSetSerialVol(s32 s_num, s16 l_vol, s16 r_vol) {
    pc_snd_note(PC_SND_SsSetSerialVol, s_num, l_vol, r_vol);
}

void SsStart(void) {
    pc_snd_note(PC_SND_SsStart, 0, 0, 0);
}

void SsSetMVol(s16 l_vol, s16 r_vol) {
    pc_snd_note(PC_SND_SsSetMVol, l_vol, r_vol, 0);
}

void SsSetMono(void) {
    pc_snd_note(PC_SND_SsSetMono, 0, 0, 0);
}

void SsSetStereo(void) {
    pc_snd_note(PC_SND_SsSetStereo, 0, 0, 0);
}

void SsSetRVol(s16 l_vol, s16 r_vol) {
    pc_snd_note(PC_SND_SsSetRVol, l_vol, r_vol, 0);
}

s16 SsUtSetReverbType(s16 type) {
    pc_snd_note(PC_SND_SsUtSetReverbType, type, 0, 0);
    return type;
}

void SsUtReverbOn(void) {
    pc_snd_note(PC_SND_SsUtReverbOn, 0, 0, 0);
}

void SsUtSetReverbDepth(s16 l_depth, s16 r_depth) {
    pc_snd_note(PC_SND_SsUtSetReverbDepth, l_depth, r_depth, 0);
}

s8 SsSetReservedVoice(u8 voices) {
    pc_snd_note(PC_SND_SsSetReservedVoice, voices, 0, 0);
    s_reserved_voices = voices;
    return (s8)voices;
}

s16 SsVabOpenHeadSticky(u8 *addr, s16 vab_id, s32 sb_addr) {
    NdsVabMeta bank;
    u32 ps, vs, hsize, fsize, sum = 0;
    int i;

    pc_snd_note(PC_SND_SsVabOpenHeadSticky, vab_id, sb_addr, 0);
    if (vab_id < 0 || vab_id >= VAB_ID_COUNT || addr == NULL || !ram_span(addr, 0x20u)) {
        return -1;
    }
    fsize = le32(addr + 0x0C);
    if (fsize < 0x20u) {
        return -1;
    }
    ps = le16(addr + 0x12);
    vs = le16(addr + 0x16);
    if (le32(addr) != VAB_FORM || ps == 0u || ps > 128u || vs >= VAG_ENTRIES) {
        return -1;
    }
    hsize = VAB_HEAD_FIXED + VAB_TONE_BLOCK * ps;
    if (fsize < hsize || !ram_span(addr, hsize)) {
        return -1;
    }

    memset(&bank, 0, sizeof(bank));
    for (i = 0; i < VAG_ENTRIES; i++) {
        bank.sizes[i] = (u16)le16(addr + hsize - 2u * VAG_ENTRIES + 2u * (u32)i);
        if ((i == 0 || (u32)i > vs) && bank.sizes[i] != 0u) {
            return -1;
        }
        sum += (u32)bank.sizes[i] * 8u;
    }
    if (sum != fsize - hsize || sb_addr < 0 || (u32)sb_addr >= SPU_RAM_SIZE ||
        dma_span(sum) > SPU_RAM_SIZE - (u32)sb_addr) {
        return -1;
    }

    bank.open = 1;
    bank.done = 0;
    bank.remaining = sum;
    bank.base = (u32)sb_addr;
    bank.offset = 0;
    bank.count = (u16)vs;
    s_vabs[vab_id] = bank;
    return vab_id;
}

s16 SsVabTransBodyPartly(u8 *addr, s32 size, s16 vab_id) {
    NdsVabMeta *v;
    u32 logical, span;

    pc_snd_note(PC_SND_SsVabTransBodyPartly, size, vab_id, 0);
    if (!pc_snd_vab_open(vab_id) || size <= 0) {
        return -1;
    }
    v = &s_vabs[vab_id];
    if (v->done) {
        return -1;
    }
    logical = v->remaining < (u32)size ? v->remaining : (u32)size;
    span = (logical == v->remaining) ? dma_span(logical) : logical;
    if (span > (u32)size || (span != 0u && !ram_span(addr, span))) {
        return -1;
    }
    v->offset += logical;
    v->remaining -= logical;
    if (v->remaining > 0u) {
        return -2;
    }
    v->done = 1;
    return vab_id;
}

s16 SsVabTransCompleted(s32 mode) {
    pc_snd_note(PC_SND_SsVabTransCompleted, mode, 0, 0);
    return 1;
}

void SsVabClose(s16 vab_id) {
    pc_snd_note(PC_SND_SsVabClose, vab_id, 0, 0);
    if (vab_id >= 0 && vab_id < VAB_ID_COUNT) {
        s_vabs[vab_id].open = 0;
        s_vabs[vab_id].done = 0;
        s_vabs[vab_id].remaining = 0;
    }
}

s32 SsUtGetVagAddr(s16 vab, s16 vag) {
    u32 addr;
    int i;

    pc_snd_note(PC_SND_SsUtGetVagAddr, vab, vag, 0);
    if (!pc_snd_vab_open(vab) || vag < 1 || vag > s_vabs[vab].count) {
        return -1;
    }
    addr = s_vabs[vab].base;
    for (i = 0; i < vag; i++) {
        addr += 8u * (u32)s_vabs[vab].sizes[i];
    }
    return (s32)addr;
}

s16 SsUtKeyOffV(s16 vc) {
    pc_snd_note(PC_SND_SsUtKeyOffV, vc, 0, 0);
    if (vc >= 0 && vc < (s16)SPU_VOICES) {
        pc_snd_spu_key_off(1u << (u32)vc);
    }
    return 0;
}

s16 SsUtKeyOnV(s16 vc, s16 vab, s16 prog, s16 tone, s16 note, s16 fine, s16 voll, s16 volr) {
    (void)note;
    (void)fine;
    (void)voll;
    (void)volr;
    pc_snd_note4(PC_SND_SsUtKeyOnV, vc, vab, prog, tone);
    if (vc < 0 || vc >= (s16)SPU_VOICES || !pc_snd_vab_open(vab)) {
        return -1;
    }
    pc_snd_spu_key_on(1u << (u32)vc);
    return vc;
}

void func_80070974(s32 arg0) {
    pc_snd_note(PC_SND_func_80070974, arg0, 0, 0);
}

static s16 alloc_seq_acc(s16 vab_id, s16 count) {
    s32 i;
    if (!pc_snd_vab_open(vab_id) || count <= 0 || count > SEQ_PER_ACC_MAX) {
        return -1;
    }
    for (i = 0; i < s_seq_table_max && i < SEQ_ACC_MAX; i++) {
        if (!s_accs[i].open) {
            s_accs[i].open = 1;
            s_accs[i].vab_id = vab_id;
            s_accs[i].count = count;
            s_accs[i].playing_mask = 0;
            return (s16)i;
        }
    }
    return -1;
}

s16 SsSepOpen(u32 addr, s16 vab_id, s16 seq_num) {
    pc_snd_note(PC_SND_SsSepOpen, (s32)addr, vab_id, seq_num);
    return alloc_seq_acc(vab_id, seq_num);
}

void SsSepPlay(s16 access_num, s16 seq_num, s8 play_mode, s16 l_count) {
    pc_snd_note4(PC_SND_SsSepPlay, access_num, seq_num, play_mode, l_count);
    (void)play_mode;
    (void)l_count;
}

void SsSepClose(s16 access_num) {
    pc_snd_note(PC_SND_SsSepClose, access_num, 0, 0);
    if (access_num >= 0 && access_num < SEQ_ACC_MAX) {
        s_accs[access_num].open = 0;
        s_accs[access_num].playing_mask = 0;
    }
}

s16 SsSeqOpen(u32 addr, s16 vab_id) {
    pc_snd_note(PC_SND_SsSeqOpen, (s32)addr, vab_id, 0);
    return alloc_seq_acc(vab_id, 1);
}

void SsSeqPlay(s16 access_num, s8 play_mode, s16 l_count) {
    pc_snd_note(PC_SND_SsSeqPlay, access_num, play_mode, l_count);
}

void SsSeqClose(s16 access_num) {
    pc_snd_note(PC_SND_SsSeqClose, access_num, 0, 0);
    if (access_num >= 0 && access_num < SEQ_ACC_MAX) {
        s_accs[access_num].open = 0;
        s_accs[access_num].playing_mask = 0;
    }
}

s16 SsIsEos(s16 access_num, s16 seq_num) {
    pc_snd_note(PC_SND_SsIsEos, access_num, seq_num, 0);
    /* Phase-1 audio backend does not stall callers waiting on EOS */
    return 0;
}

void func_80070114(s32 voice) {
    pc_snd_note(PC_SND_func_80070114, voice, 0, 0);
    if (voice >= 0 && voice < SEQ_ACC_MAX) {
        s_accs[voice].playing_mask = 0;
    }
}

void _SsSndPlay_8007013c(s32 voice, s32 seq) {
    pc_snd_note(PC_SND__SsSndPlay_8007013c, voice, seq, 0);
    if (voice >= 0 && voice < SEQ_ACC_MAX && seq >= 0 && seq < SEQ_PER_ACC_MAX) {
        s_accs[voice].playing_mask &= ~(1u << (u32)seq);
    }
}

void func_80070634(s16 voice, s16 l, s16 r) {
    pc_snd_note(PC_SND_func_80070634, voice, l, r);
}

void func_80070694(s16 voice, s16 x, s16 l, s16 r) {
    pc_snd_note4(PC_SND_func_80070694, voice, x, l, r);
}

void SpuSetEnv(void *env) {
    (void)env;
    pc_snd_note(PC_SND_SpuSetEnv, 0, 0, 0);
}

void SpuSetKey(s32 on_off, u32 voice_bit) {
    pc_snd_note(PC_SND_SpuSetKey, on_off, (s32)voice_bit, 0);
    if (on_off == 1) {
        pc_snd_spu_write_keys(0, voice_bit);
    } else if (on_off == 0) {
        pc_snd_spu_write_keys(voice_bit, 0);
    }
}

void SpuSetKeyOnWithAttr(const SpuVoiceAttrRecord *attr) {
    u32 voices;
    if (attr == NULL) {
        return;
    }
    voices = attr->voice & VOICE_MASK;
    pc_snd_note(PC_SND_SpuSetKeyOnWithAttr, (s32)attr->voice, (s32)attr->mask, 0);
    if (voices != 0u) {
        s_key_shadow |= voices;
        s_pending_off &= ~voices;
        s_pending_on &= ~voices;
    }
}

s32 SpuGetKeyStatus(s32 voice_bit) {
    u32 mask = (u32)voice_bit & VOICE_MASK;
    int v;
    pc_snd_note(PC_SND_SpuGetKeyStatus, voice_bit, 0, 0);
    if (mask == 0u) {
        return -1;
    }
    for (v = 0; ((mask >> (u32)v) & 1u) == 0u; v++) {
    }
    return ((s_key_shadow >> (u32)v) & 1u) ? 1 : 0;
}
