#include "cd_exe.h"

#include "psyq/libcd.h"
#include "runtime.h"
#include "sha1.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXE_MIN_SIZE (PC_EXE_HEADER_SIZE + 4)
#define EXE_MAX_SIZE (4u << 20)

static void set_err(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void set_err(char *err, size_t n, const char *fmt, ...) {
    va_list ap;

    if (err != NULL && n != 0) {
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
}

static u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}

static int ascii_strcasecmp(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        int da = ascii_lower((unsigned char)*a++);
        int db = ascii_lower((unsigned char)*b++);
        if (da != db) {
            return da - db;
        }
    }
    return ascii_lower((unsigned char)*a) - ascii_lower((unsigned char)*b);
}

static int in_ram(u32 addr, u32 size) {
    return addr - PS1_KSEG0_BASE < PS1_RAM_SIZE && size <= PS1_RAM_SIZE - (addr - PS1_KSEG0_BASE);
}

int pc_exe_parse(const u8 *file, u32 size, PcExeHeader *h, char *err, size_t err_size) {
    if (size < EXE_MIN_SIZE || memcmp(file, "PS-X EXE", 8) != 0) {
        set_err(err, err_size, "not a PS-X EXE (size %u, no \"PS-X EXE\" magic)", (unsigned)size);
        return -1;
    }
    h->pc0 = le32(file + 0x10);
    h->gp0 = le32(file + 0x14);
    h->text_addr = le32(file + 0x18);
    h->text_size = le32(file + 0x1C);
    h->bss_addr = le32(file + 0x28);
    h->bss_size = le32(file + 0x2C);
    h->sp = le32(file + 0x30);
    if (h->text_size == 0 || h->text_size > size - PC_EXE_HEADER_SIZE) {
        set_err(err, err_size, "text size %u overflows file (%u bytes)", (unsigned)h->text_size,
                (unsigned)(size - PC_EXE_HEADER_SIZE));
        return -1;
    }
    if ((h->text_addr & 3u) != 0 || !in_ram(h->text_addr, h->text_size)) {
        set_err(err, err_size, "text 0x%08X + 0x%X outside RAM or unaligned",
                (unsigned)h->text_addr, (unsigned)h->text_size);
        return -1;
    }
    if (h->bss_size != 0 && !in_ram(h->bss_addr, h->bss_size)) {
        set_err(err, err_size, "bss 0x%08X + 0x%X outside RAM", (unsigned)h->bss_addr, (unsigned)h->bss_size);
        return -1;
    }
    return 0;
}

int pc_exe_choose_bss(const PcExeHeader *h, u32 linked_start, u32 linked_end, PcExeBss *out, char *err, size_t err_size) {
    if (h->bss_size != 0) {
        out->addr = h->bss_addr;
        out->size = h->bss_size;
        out->source = "header";
        return 0;
    }
    if (linked_end <= linked_start || !in_ram(linked_start, linked_end - linked_start)) {
        set_err(err, err_size, "invalid linked bss 0x%08X..0x%08X", (unsigned)linked_start, (unsigned)linked_end);
        return -1;
    }
    out->addr = linked_start;
    out->size = linked_end - linked_start;
    out->source = "linked";
    return 0;
}

void pc_exe_load(const u8 *file, const PcExeHeader *h, const PcExeBss *bss) {
    memcpy(ps1_to_host(h->text_addr), file + PC_EXE_HEADER_SIZE, h->text_size);
    memset(ps1_to_host(bss->addr), 0, bss->size);
}

int pc_exe_verify(const u8 *file, const PcExeHeader *h, const PcExeBss *bss, u32 *bad_addr) {
    const u8 *ram = (const u8 *)ps1_to_host(h->text_addr);
    const u8 *src = file + PC_EXE_HEADER_SIZE;
    u32 i;

    for (i = 0; i < h->text_size; i++) {
        u32 a = h->text_addr + i;
        u8 want = (a - bss->addr < bss->size) ? 0u : src[i];

        if (ram[i] != want) {
            *bad_addr = a;
            return -1;
        }
    }
    ram = (const u8 *)ps1_to_host(bss->addr);
    for (i = 0; i < bss->size; i++) {
        if (ram[i] != 0u) {
            *bad_addr = bss->addr + i;
            return -1;
        }
    }
    return 0;
}

int pc_exe_boot_load(const char *name, const char *want_sha1, u32 linked_bss_start, u32 linked_bss_end, PcExeLoad *out, char *err,
                     size_t err_size) {
    u8 *buf = NULL;
    u32 bad;

    if (CdInit() != 1) {
        set_err(err, err_size, "CdInit failed");
        return -1;
    }
    if (pc_cd_iso_read_image_file(NULL, name, EXE_MIN_SIZE, EXE_MAX_SIZE, &out->file, &buf, err, err_size) != 0) {
        return -1;
    }
    pc_sha1_hex_of(buf, out->file.size, out->sha1);
    if (want_sha1 != NULL && ascii_strcasecmp(want_sha1, out->sha1) != 0) {
        set_err(err, err_size, "%s SHA-1 mismatch (%s != %s)", name, out->sha1, want_sha1);
        free(buf);
        return -1;
    }
    if (pc_exe_parse(buf, out->file.size, &out->header, err, err_size) != 0) {
        free(buf);
        return -1;
    }
    if (pc_exe_choose_bss(&out->header, linked_bss_start, linked_bss_end, &out->bss, err, err_size) != 0) {
        free(buf);
        return -1;
    }
    pc_exe_load(buf, &out->header, &out->bss);
    if (pc_exe_verify(buf, &out->header, &out->bss, &bad) != 0) {
        free(buf);
        ps1_fatal("EXE verify mismatch at 0x%08X", (unsigned)bad);
    }
    free(buf);
    return 0;
}
