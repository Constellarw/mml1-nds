#include "cd_image.h"
#include "cd_drive.h"
#include "nds_port.h"

#ifdef __NDS__
#include "nds_sdk.h"
#endif

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fat.h>
#ifndef NDS_CD_FASTSEEK
#define NDS_CD_FASTSEEK 1
#endif
/* FatFs walks the cluster chain from the start of the file on every backward seek: on a ~480 MB image that was
 * hundreds of FAT sector reads (get_fat / move_window in the long route's 10-13 vblank frames, at each XA stream
 * start). The lookup cache (FatFs fast seek) maps any offset to its cluster directly. */
#ifndef NDS_CD_IOBUF
#define NDS_CD_IOBUF 8192u
#endif
static void cd_fast_seek(FILE *fp) {
#if defined(__NDS__) && NDS_CD_IOBUF
    (void)setvbuf(fp, NULL, _IOFBF, (size_t)NDS_CD_IOBUF);
#endif
#if NDS_CD_FASTSEEK
    (void)fatInitLookupCacheFile(fp, 8u * 1024u);
#else
    (void)fp;
#endif
}

/* Compact NDS CD reader supporting:
 *   1) sparse-LBA mml1_ds.pak v1 archives ("MML1PAK\0")
 *   2) raw 2352-byte Mode2 BIN files (optionally via CUE)
 * Fits comfortably inside 4 MB DS RAM with a small 4-sector cache. */

#define PAK_MAGIC      "MML1PAK\0"
#define PAK_VERSION    1u
#define PAK_HDR_SIZE   32u
#define PAK_ENTRY_SIZE 20u
#define PAK_FLAG_RAW   1u
#define SECTOR_CACHE   4u
#ifndef NDS_CD_READAHEAD
#define NDS_CD_READAHEAD 0
#endif

typedef struct {
    u32 lba_start;
    u32 lba_count;
    uint64_t file_offset;
    u32 flags;
} PakRange;

typedef struct {
    s32 lba;
    u32 age;
    u8 valid;
    u8 data[PC_CD_SECTOR_SIZE];
} SectorSlot;

struct PcCdImage {
    FILE *fp;
    int is_pak;
    u32 sector_count;
    u32 default_sector_size;
    u32 range_count;
    PakRange *ranges;
    SectorSlot cache[SECTOR_CACHE];
    u32 cache_clock;
};

static const u8 k_sync[12] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

u32 g_cd_reads;
static int s_storage_probed;
static int s_fat_ok;
static int s_nitro_ok;
static NdsDiscSource s_source_kind;
static char s_source_path[128];

static void set_err(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void set_err(char *err, size_t n, const char *fmt, ...) {
    va_list ap;
    if (err != NULL && n != 0) {
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
}

static u32 rd_le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static uint64_t rd_le64(const u8 *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static int file_size_uint64_t(FILE *f, uint64_t *out_size) {
    long cur, end;
    cur = ftell(f);
    if (cur < 0 || fseek(f, 0, SEEK_END) != 0) {
        return -1;
    }
    end = ftell(f);
    if (end < 0 || fseek(f, cur, SEEK_SET) != 0) {
        return -1;
    }
    *out_size = (uint64_t)end;
    return 0;
}

static int seek_uint64_t(FILE *f, uint64_t off) {
    /* FatFs / newlib fseek takes signed long; PS1 CD images <= 750 MB fit within 2 GiB. */
    if (off > 0x7FFFFFFFUL) {
        return -1;
    }
    return fseek(f, (long)off, SEEK_SET);
}

static int ends_with_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lsf = strlen(suffix);
    size_t i;
    if (ls < lsf) {
        return 0;
    }
    s += ls - lsf;
    for (i = 0; i < lsf; i++) {
        char a = s[i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

int pc_cd_bcd_valid(u8 b) {
    return (b >> 4) <= 9 && (b & 0xFu) <= 9;
}

u8 pc_cd_to_bcd(u32 n) {
    return (u8)(((n / 10u) << 4) | (n % 10u));
}

s32 pc_cd_from_bcd(u8 b) {
    return (s32)((b >> 4) * 10 + (b & 0xFu));
}

s32 pc_cd_msf_to_lba(u8 mm, u8 ss, u8 ff) {
    return ((s32)mm * 60 + (s32)ss) * 75 + (s32)ff - PC_CD_PREGAP;
}

int pc_cd_lba_to_msf(s32 lba, u8 *mm, u8 *ss, u8 *ff) {
    s32 abs_f = lba + PC_CD_PREGAP;
    if (abs_f < 0 || abs_f >= 100 * 60 * 75) {
        return -1;
    }
    if (ff) *ff = (u8)(abs_f % 75);
    if (ss) *ss = (u8)((abs_f / 75) % 60);
    if (mm) *mm = (u8)(abs_f / (75 * 60));
    return 0;
}

static void fill_mode2_form1_frame(s32 lba, u8 *out) {
    u8 mm = 0, ss = 0, ff = 0;

    memcpy(out, k_sync, sizeof(k_sync));
    (void)pc_cd_lba_to_msf(lba, &mm, &ss, &ff);
    out[12] = pc_cd_to_bcd(mm);
    out[13] = pc_cd_to_bcd(ss);
    out[14] = pc_cd_to_bcd(ff);
    out[15] = 0x02; /* Mode 2 */
    memset(out + 16, 0, 8);
    memset(out + 24 + 2048, 0, PC_CD_SECTOR_SIZE - (24 + 2048));
}

int pc_cd_cue_parse(const char *text, PcCdCue *out, char *err, size_t err_size) {
    const char *p = text;
    int seen_file = 0, seen_track = 0, seen_index = 0;
    int line_no = 0;

    if (text == NULL || out == NULL) {
        set_err(err, err_size, "NULL argument to pc_cd_cue_parse");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    while (*p != '\0') {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char buf[640];
        char *s;

        line_no++;
        if (len >= sizeof(buf)) {
            len = sizeof(buf) - 1;
        }
        memcpy(buf, p, len);
        buf[len] = '\0';
        while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
            buf[--len] = '\0';
        }
        s = buf;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s != '\0' && strncmp(s, "REM", 3) != 0) {
            if (strncmp(s, "FILE ", 5) == 0 && !seen_file) {
                char *q1 = strchr(s, '"');
                char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                size_t nlen;
                if (q1 == NULL || q2 == NULL || q2 == q1 + 1) {
                    set_err(err, err_size, "cue line %d: invalid FILE syntax", line_no);
                    return -1;
                }
                nlen = (size_t)(q2 - (q1 + 1));
                if (nlen >= sizeof(out->file)) {
                    nlen = sizeof(out->file) - 1;
                }
                memcpy(out->file, q1 + 1, nlen);
                out->file[nlen] = '\0';
                seen_file = 1;
            } else if (strstr(s, "MODE2/2352") != NULL) {
                seen_track = 1;
            } else if (strncmp(s, "INDEX 01", 8) == 0) {
                seen_index = 1;
            }
        }
        p = eol ? eol + 1 : p + len;
    }
    if (!seen_file || !seen_track || !seen_index) {
        set_err(err, err_size, "incomplete MODE2/2352 CUE sheet");
        return -1;
    }
    return 0;
}

static PcCdImage *open_pak(FILE *fp, char *err, size_t err_size) {
    u8 hdr[PAK_HDR_SIZE];
    u32 ver, ssz, total_lbas, rcount;
    u32 i;
    PakRange *ranges = NULL;
    PcCdImage *img;

    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        set_err(err, err_size, "short header reading mml1_ds.pak");
        fclose(fp);
        return NULL;
    }
    if (memcmp(hdr, PAK_MAGIC, 8) != 0) {
        set_err(err, err_size, "invalid mml1_ds.pak magic");
        fclose(fp);
        return NULL;
    }
    ver = rd_le32(hdr + 0x08);
    ssz = rd_le32(hdr + 0x0C);
    total_lbas = rd_le32(hdr + 0x10);
    rcount = rd_le32(hdr + 0x14);
    if (ver != PAK_VERSION || (ssz != 2048u && ssz != PC_CD_SECTOR_SIZE) || total_lbas == 0 || rcount > 65536u) {
        set_err(err, err_size, "unsupported pak v%u (sector=%u, lbas=%u, ranges=%u)",
                (unsigned)ver, (unsigned)ssz, (unsigned)total_lbas, (unsigned)rcount);
        fclose(fp);
        return NULL;
    }
    if (rcount > 0) {
        ranges = (PakRange *)malloc((size_t)rcount * sizeof(PakRange));
        if (ranges == NULL) {
            set_err(err, err_size, "out of memory allocating %u pak ranges", (unsigned)rcount);
            fclose(fp);
            return NULL;
        }
        for (i = 0; i < rcount; i++) {
            u8 ent[PAK_ENTRY_SIZE];
            if (fread(ent, 1, sizeof(ent), fp) != sizeof(ent)) {
                set_err(err, err_size, "truncated pak range table");
                free(ranges);
                fclose(fp);
                return NULL;
            }
            ranges[i].lba_start = rd_le32(ent + 0x00);
            ranges[i].lba_count = rd_le32(ent + 0x04);
            ranges[i].file_offset = rd_le64(ent + 0x08);
            ranges[i].flags = rd_le32(ent + 0x10);
            if (ranges[i].lba_start > total_lbas || ranges[i].lba_count > total_lbas - ranges[i].lba_start) {
                set_err(err, err_size, "pak range %u out of disc bounds", (unsigned)i);
                free(ranges);
                fclose(fp);
                return NULL;
            }
        }
    }

    img = (PcCdImage *)calloc(1, sizeof(*img));
    if (img == NULL) {
        free(ranges);
        fclose(fp);
        set_err(err, err_size, "out of memory for PcCdImage");
        return NULL;
    }
    img->fp = fp;
    img->is_pak = 1;
    img->sector_count = total_lbas;
    img->default_sector_size = ssz;
    img->range_count = rcount;
    img->ranges = ranges;
    return img;
}

static PcCdImage *open_raw_bin(FILE *fp, const char *path, char *err, size_t err_size) {
    uint64_t sz = 0;
    PcCdImage *img;

    if (file_size_uint64_t(fp, &sz) != 0 || sz < PC_CD_SECTOR_SIZE || (sz % PC_CD_SECTOR_SIZE) != 0) {
        set_err(err, err_size, "%s: size %llu not a whole multiple of 2352", path, (unsigned long long)sz);
        fclose(fp);
        return NULL;
    }
    img = (PcCdImage *)calloc(1, sizeof(*img));
    if (img == NULL) {
        fclose(fp);
        set_err(err, err_size, "out of memory for PcCdImage");
        return NULL;
    }
    img->fp = fp;
    img->is_pak = 0;
    img->sector_count = (u32)(sz / PC_CD_SECTOR_SIZE);
    img->default_sector_size = PC_CD_SECTOR_SIZE;
    return img;
}

PcCdImage *pc_cd_image_open(const char *path, char *err, size_t err_size) {
    FILE *fp;
    u8 magic[8];

    if (path == NULL || path[0] == '\0') {
        set_err(err, err_size, "empty disc path");
        return NULL;
    }
    if (ends_with_ci(path, ".cue")) {
        char cue_txt[1024];
        size_t n;
        PcCdCue cue;
        char bin_path[640];
        const char *slash;

        fp = fopen(path, "rb");
        if (fp == NULL) {
            set_err(err, err_size, "cannot open CUE: %s", path);
            return NULL;
        }
        n = fread(cue_txt, 1, sizeof(cue_txt) - 1, fp);
        fclose(fp);
        cue_txt[n] = '\0';
        if (pc_cd_cue_parse(cue_txt, &cue, err, err_size) != 0) {
            return NULL;
        }
        slash = strrchr(path, '/');
        if (slash != NULL && cue.file[0] != '/') {
            size_t dlen = (size_t)(slash - path + 1);
            if (dlen + strlen(cue.file) >= sizeof(bin_path)) {
                set_err(err, err_size, "resolved BIN path too long");
                return NULL;
            }
            memcpy(bin_path, path, dlen);
            strcpy(bin_path + dlen, cue.file);
        } else {
            snprintf(bin_path, sizeof(bin_path), "%s", cue.file);
        }
        fp = fopen(bin_path, "rb");
        if (fp == NULL) {
            set_err(err, err_size, "cannot open the image %s", bin_path);
            return NULL;
        }
        cd_fast_seek(fp);
        return open_raw_bin(fp, bin_path, err, err_size);
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        set_err(err, err_size, "cannot open disc image %s", path);
        return NULL;
    }
    cd_fast_seek(fp);
    if (fread(magic, 1, sizeof(magic), fp) == sizeof(magic) && memcmp(magic, PAK_MAGIC, sizeof(magic)) == 0) {
        rewind(fp);
        return open_pak(fp, err, err_size);
    }
    rewind(fp);
    return open_raw_bin(fp, path, err, err_size);
}

void pc_cd_image_close(PcCdImage *image) {
    if (image == NULL) {
        return;
    }
    if (image->fp != NULL) {
        fclose(image->fp);
    }
    free(image->ranges);
    free(image);
}

u32 pc_cd_image_sector_count(const PcCdImage *image) {
    return image ? image->sector_count : 0u;
}

u32 pc_cd_image_track_count(const PcCdImage *image) {
    return image ? 1u : 0u;
}

int pc_cd_image_track(const PcCdImage *image, u32 track, u32 *start, u32 *frames) {
    if (image == NULL || track != 1u) {
        return -1;
    }
    if (start) *start = 0u;
    if (frames) *frames = image->sector_count;
    return 0;
}

#ifndef NDS_XA_PREDICT
#define NDS_XA_PREDICT 1
#endif
/* XA interleave prediction: while a stream plays (the drive handed the decoder a sector in the last 32 reads), once two
 * sectors of the wanted (file, channel) were read exactly 'stride' LBAs apart, the LBAs strictly between the last one
 * and the next are the other channels' sectors: the drive's filter drops them, so they are not read at all; only the
 * header / subheader bytes the drive looks at are written (another channel of the same file, audio + real-time). */
extern u8 g_xa_want_file, g_xa_want_chan;
extern u32 g_xa_want_read;
extern u32 g_cd_reads;
u32 g_xa_pred_hits, g_xa_pred_bad, g_xa_pred_learn;
static s32 s_xp_last = -1000, s_xp_stride;
static u8 s_xp_file, s_xp_chan;
static u8 s_xp_hdr[PC_CD_OFF_SUBHEADER + 8u];
static void xa_predict_learn(s32 lba, const u8 *raw) {
    const u8 *sub = raw + PC_CD_OFF_SUBHEADER;
    int ours = raw[PC_CD_OFF_HEADER + 3] == 2 && (sub[2] & 0x44u) == 0x44u &&
               sub[0] == g_xa_want_file && sub[1] == g_xa_want_chan && g_cd_reads - g_xa_want_read < 32u;
#ifdef NDS_XA_PREDICT_VERIFY
    if (s_xp_stride > 0 && sub[0] == s_xp_file && lba > s_xp_last && lba - s_xp_last < s_xp_stride) {
        /* verify build: this sector would have been predicted as another channel */
        if (ours || raw[PC_CD_OFF_HEADER + 3] != 2 || (sub[2] & 0x44u) != 0x44u) g_xa_pred_bad++; else g_xa_pred_hits++;
        return;
    }
#endif
    if (!ours) return;
    if (sub[0] == s_xp_file && sub[1] == s_xp_chan && lba - s_xp_last >= 2 && lba - s_xp_last <= 32) {
        if (s_xp_stride != lba - s_xp_last) g_xa_pred_learn++;
        s_xp_stride = lba - s_xp_last;
    } else {
        s_xp_stride = 0;
    }
    s_xp_last = lba;
    s_xp_file = sub[0];
    s_xp_chan = sub[1];
    memcpy(s_xp_hdr, raw, sizeof(s_xp_hdr));
}
static int xa_predict_other(s32 lba, u8 *out) {
#if NDS_XA_PREDICT && !defined(NDS_XA_PREDICT_VERIFY)
    s32 d = lba - s_xp_last;
    if (s_xp_stride <= 0 || g_cd_reads - g_xa_want_read >= 32u || g_xa_want_file != s_xp_file ||
        g_xa_want_chan != s_xp_chan) {
        return 0;
    }
    if (d <= 0 || d >= s_xp_stride) {
        if (d > s_xp_stride || d <= 0) s_xp_stride = 0;   /* left the pattern (a seek): read and learn again */
        return 0;
    }
    g_cd_reads++;
    g_xa_pred_hits++;
    memcpy(out, s_xp_hdr, sizeof(s_xp_hdr));
    {
        u8 mm = 0, ss = 0, ff = 0;
        pc_cd_lba_to_msf(lba, &mm, &ss, &ff);
        out[PC_CD_OFF_HEADER + 0] = pc_cd_to_bcd(mm);
        out[PC_CD_OFF_HEADER + 1] = pc_cd_to_bcd(ss);
        out[PC_CD_OFF_HEADER + 2] = pc_cd_to_bcd(ff);
    }
    out[PC_CD_OFF_SUBHEADER + 1] = out[PC_CD_OFF_SUBHEADER + 5] = (u8)(s_xp_chan ^ 1u);
    out[PC_CD_OFF_SUBHEADER + 2] = out[PC_CD_OFF_SUBHEADER + 6] = (u8)(out[PC_CD_OFF_SUBHEADER + 2] & ~0x81u);  /* no EOR / EOF */
    return 1;
#else
    (void)lba; (void)out;
    return 0;
#endif
}

static const PakRange *find_pak_range(const PcCdImage *image, u32 lba) {
    long lo = 0, hi = (long)image->range_count - 1;
    while (lo <= hi) {
        long mid = lo + (hi - lo) / 2;
        const PakRange *r = &image->ranges[mid];
        if (lba < r->lba_start) {
            hi = mid - 1;
        } else if (lba >= r->lba_start + r->lba_count) {
            lo = mid + 1;
        } else {
            return r;
        }
    }
    return NULL;
}

#ifdef NDS_SD_DEBUG
u32 g_sd_ticks[2];   /* debug: bus ticks in CD image reads (0) and SPU swap reads/writes (1) */
static int pc_cd_image_read_impl(PcCdImage *image, s32 lba, u8 *out, char *err, size_t err_size);
int pc_cd_image_read(PcCdImage *image, s32 lba, u8 *out, char *err, size_t err_size) {
    u32 t0 = cpuGetTiming();
    int rc = pc_cd_image_read_impl(image, lba, out, err, err_size);
    g_sd_ticks[0] += cpuGetTiming() - t0;
    return rc;
}
static int pc_cd_image_read_impl(PcCdImage *image, s32 lba, u8 *out, char *err, size_t err_size) {
#else
int pc_cd_image_read(PcCdImage *image, s32 lba, u8 *out, char *err, size_t err_size) {
#endif
    u32 i;
    u32 oldest_idx = 0;
    u32 oldest_age = 0xFFFFFFFFu;
    SectorSlot *slot;

    if (image == NULL || out == NULL) {
        set_err(err, err_size, "NULL argument to pc_cd_image_read");
        return -1;
    }
    if (lba < 0 || (u32)lba >= image->sector_count) {
        set_err(err, err_size, "LBA %d outside [0, %u)", (int)lba, (unsigned)image->sector_count);
        return -1;
    }

    for (i = 0; i < SECTOR_CACHE; i++) {
        if (image->cache[i].valid && image->cache[i].lba == lba) {
            image->cache[i].age = ++image->cache_clock;
            memcpy(out, image->cache[i].data, PC_CD_SECTOR_SIZE);
            return 0;
        }
        if (!image->cache[i].valid) {
            oldest_idx = i;
            oldest_age = 0;
            break;
        }
        if (image->cache[i].age < oldest_age) {
            oldest_age = image->cache[i].age;
            oldest_idx = i;
        }
    }

    slot = &image->cache[oldest_idx];
    if (!image->is_pak) {
        uint64_t off = (uint64_t)(u32)lba * (uint64_t)PC_CD_SECTOR_SIZE;
        if (seek_uint64_t(image->fp, off) != 0 || fread(slot->data, 1, PC_CD_SECTOR_SIZE, image->fp) != PC_CD_SECTOR_SIZE) {
            set_err(err, err_size, "BIN read error at LBA %d", (int)lba);
            return -1;
        }
    } else {
        const PakRange *r = find_pak_range(image, (u32)lba);
        if (r == NULL) {
            /* Sparse omitted sector: synthesize zeroed Mode 2 Form 1 sector with valid MSF header */
            fill_mode2_form1_frame(lba, slot->data);
            memset(slot->data + PC_CD_OFF_DATA, 0, 2048);
        } else {
            int raw = (r->flags & PAK_FLAG_RAW) != 0 || image->default_sector_size == PC_CD_SECTOR_SIZE;
            u32 rec_sz = raw ? PC_CD_SECTOR_SIZE : 2048u;
            uint64_t off = r->file_offset + (uint64_t)((u32)lba - r->lba_start) * (uint64_t)rec_sz;

            if (seek_uint64_t(image->fp, off) != 0) {
                set_err(err, err_size, "PAK seek error at LBA %d", (int)lba);
                return -1;
            }
            if (raw && xa_predict_other(lba, out)) {
                return 0;   /* no SD access: an interleaved sector of another channel, from the stream's stride */
            }
            if (raw) {
                /* header first: an XA audio sector of another (file, channel) than the stream playing would be dropped
                 * by the drive's filter, so its 2328 data bytes are not read (XA interleaves 8 channels: 7 of 8
                 * sectors, ~300 KB/s of SD reads on a slow flashcard while Roll talks) */
                extern u8 g_xa_want_file, g_xa_want_chan;
                extern u32 g_xa_want_read;
                const u32 hdr = PC_CD_OFF_SUBHEADER + 8u;
                if (fread(slot->data, 1, hdr, image->fp) != hdr) {
                    set_err(err, err_size, "PAK raw read error at LBA %d", (int)lba);
                    return -1;
                }
                g_cd_reads++;
                xa_predict_learn(lba, slot->data);
                if ((slot->data[PC_CD_OFF_SUBHEADER + 2] & 0x04u) && g_cd_reads - g_xa_want_read < 32u &&
                    (slot->data[PC_CD_OFF_SUBHEADER] != g_xa_want_file || slot->data[PC_CD_OFF_SUBHEADER + 1] != g_xa_want_chan)) {
                    memset(slot->data + hdr, 0, PC_CD_SECTOR_SIZE - hdr);
                    memcpy(out, slot->data, PC_CD_SECTOR_SIZE);
                    slot->valid = 0;   /* never cached: another filter may want it */
                    return 0;
                }
                if (fread(slot->data + hdr, 1, PC_CD_SECTOR_SIZE - hdr, image->fp) != PC_CD_SECTOR_SIZE - hdr) {
                    set_err(err, err_size, "PAK raw read error at LBA %d", (int)lba);
                    return -1;
                }
            } else {
                fill_mode2_form1_frame(lba, slot->data);
                if (fread(slot->data + PC_CD_OFF_DATA, 1, 2048u, image->fp) != 2048u) {
                    set_err(err, err_size, "PAK form1 read error at LBA %d", (int)lba);
                    return -1;
                }
#if NDS_CD_READAHEAD
                {
                    /* read ahead: the next sectors of the range come from the same file position, so the other cache
                     * slots take them with sequential reads (no seek per sector; the drive model reads sequentially) */
                    u32 k, n;
                    for (n = 1; n < SECTOR_CACHE && (u32)lba + n < r->lba_start + r->lba_count; n++) {
                        SectorSlot *ra = NULL;
                        u32 ra_age = 0xFFFFFFFFu;
                        for (k = 0; k < SECTOR_CACHE; k++) {
                            SectorSlot *c = &image->cache[k];
                            if (c == slot) continue;
                            if (!c->valid) { ra = c; break; }
                            if (c->age < ra_age) { ra_age = c->age; ra = c; }
                        }
                        if (ra == NULL) break;
                        fill_mode2_form1_frame(lba + (s32)n, ra->data);
                        if (fread(ra->data + PC_CD_OFF_DATA, 1, 2048u, image->fp) != 2048u) {
                            ra->valid = 0;
                            break;
                        }
                        ra->lba = lba + (s32)n;
                        ra->age = ++image->cache_clock;
                        ra->valid = 1;
                    }
                }
#endif
            }
        }
    }

    slot->lba = lba;
    slot->age = ++image->cache_clock;
    slot->valid = 1;
    memcpy(out, slot->data, PC_CD_SECTOR_SIZE);
    return 0;
}

static int file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        fclose(f);
        return 1;
    }
    return 0;
}

int nds_cd_init_storage(void) {
    if (!s_storage_probed) {
        s_storage_probed = 1;
#ifdef __NDS__
        s_fat_ok = fatInitDefault() ? 1 : 0;
        s_nitro_ok = nitroFSInit(NULL) ? 1 : 0;
#else
        s_fat_ok = 1;
        s_nitro_ok = 0;
#endif
        s_source_kind = NDS_DISC_NONE;
        s_source_path[0] = '\0';

        if (s_fat_ok && file_exists("fat:/mml1/mml1_ds.pak")) {
            s_source_kind = NDS_DISC_PAK;
            snprintf(s_source_path, sizeof(s_source_path), "fat:/mml1/mml1_ds.pak");
        } else if (s_fat_ok && file_exists("fat:/mml1/MML.bin")) {
            s_source_kind = NDS_DISC_RAW_BIN;
            snprintf(s_source_path, sizeof(s_source_path), "fat:/mml1/MML.bin");
        } else if (s_fat_ok && file_exists("fat:/mml1/mml1.bin")) {
            s_source_kind = NDS_DISC_RAW_BIN;
            snprintf(s_source_path, sizeof(s_source_path), "fat:/mml1/mml1.bin");
        } else if (s_nitro_ok && file_exists("nitro:/mml1_ds.pak")) {
            s_source_kind = NDS_DISC_PAK;
            snprintf(s_source_path, sizeof(s_source_path), "nitro:/mml1_ds.pak");
        }
    }
    return (s_fat_ok ? 1 : 0) | (s_nitro_ok ? 2 : 0);
}

int nds_cd_has_disc(void) {
    (void)nds_cd_init_storage();
    return s_source_kind != NDS_DISC_NONE;
}

NdsDiscSource nds_cd_source_kind(void) {
    (void)nds_cd_init_storage();
    return s_source_kind;
}

const char *nds_cd_source_path(void) {
    (void)nds_cd_init_storage();
    return s_source_path;
}

int nds_cd_open_default(char *err, size_t err_size) {
    PcCdImage *img;

    (void)nds_cd_init_storage();
    if (s_source_kind == NDS_DISC_NONE) {
        set_err(err, err_size, "no disc found on fat:/mml1/ or nitro:/");
        return -1;
    }
    img = pc_cd_image_open(s_source_path, err, err_size);
    if (img == NULL) {
        return -1;
    }
    pc_cd_attach_image(img);
    return 0;
}
