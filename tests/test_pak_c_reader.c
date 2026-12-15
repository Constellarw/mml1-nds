#include "cd_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pc_cd_attach_image(PcCdImage *image) { (void)image; }

/* Host C verification harness for src/nds/cd_nds.c pak reader against raw BIN. */
int main(int argc, char **argv) {
    char err[PC_CD_ERR_SIZE] = {0};
    PcCdImage *pak;
    FILE *bin_f;
    u32 count, i;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <file.pak> <raw.bin>\n", argv[0]);
        return 2;
    }

    pak = pc_cd_image_open(argv[1], err, sizeof(err));
    if (pak == NULL) {
        fprintf(stderr, "pc_cd_image_open failed: %s\n", err);
        return 1;
    }

    bin_f = fopen(argv[2], "rb");
    if (bin_f == NULL) {
        perror("fopen bin");
        pc_cd_image_close(pak);
        return 1;
    }

    count = pc_cd_image_sector_count(pak);
    for (i = 0; i < count; i++) {
        u8 got[PC_CD_SECTOR_SIZE];
        u8 want[PC_CD_SECTOR_SIZE];
        if (fread(want, 1, PC_CD_SECTOR_SIZE, bin_f) != PC_CD_SECTOR_SIZE) {
            fprintf(stderr, "short BIN read at LBA %u\n", (unsigned)i);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
        if (pc_cd_image_read(pak, (s32)i, got, err, sizeof(err)) != 0) {
            fprintf(stderr, "pc_cd_image_read(%u) failed: %s\n", (unsigned)i, err);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
        /* Check header MSF/mode bytes [12..15] and Form2 subheader/raw or Form1 user data */
        if (memcmp(got + 12, want + 12, 4) != 0) {
            fprintf(stderr, "MSF/Mode mismatch at LBA %u\n", (unsigned)i);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
        if (memcmp(got + PC_CD_OFF_SUBHEADER, want + PC_CD_OFF_SUBHEADER, 8) != 0) {
            fprintf(stderr, "Subheader mismatch at LBA %u\n", (unsigned)i);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
        if (memcmp(got + PC_CD_OFF_DATA, want + PC_CD_OFF_DATA, 2048) != 0) {
            fprintf(stderr, "Form1 user data mismatch at LBA %u\n", (unsigned)i);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
        /* If raw Form2/XA sector (non-zero subheader/mode), compare entire 2352 bytes */
        if ((want[18] & 0x64u) != 0u && memcmp(got, want, PC_CD_SECTOR_SIZE) != 0) {
            fprintf(stderr, "Raw XA/Form2 full sector mismatch at LBA %u\n", (unsigned)i);
            fclose(bin_f);
            pc_cd_image_close(pak);
            return 1;
        }
    }

    fclose(bin_f);
    pc_cd_image_close(pak);
    printf("PASS pak_c_reader: %u sectors verified byte-for-byte\n", (unsigned)count);
    return 0;
}
