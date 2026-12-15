#include "nds_port.h"
#include "mcd.h"
#include "pc_card.h"

#include "nds_sdk.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#define NDS_CARD_PATH "fat:/mml1/slot1.mcd"
#define NDS_CARD_DIR  "fat:/mml1"

static u8 *s_card_img;
static u32 s_last_gen;
static int s_fat_available;

static void write_back_card(void) {
    FILE *f;

    if (!s_fat_available || s_card_img == NULL) {
        return;
    }
    mkdir(NDS_CARD_DIR, 0777);
    f = fopen(NDS_CARD_PATH, "wb");
    if (f == NULL) {
        return;
    }
    (void)fwrite(s_card_img, 1, MCD_SIZE, f);
    fclose(f);
}

static void on_card_call_end(void) {
    const CardModel *m = pc_card_model();
    if (m->slot[0].generation != s_last_gen) {
        s_last_gen = m->slot[0].generation;
        write_back_card();
    }
}

void nds_card_init(void) {
    FILE *f;
    size_t got = 0;

    pc_card_reset();
    if (s_card_img == NULL) {
        s_card_img = (u8 *)malloc(MCD_SIZE);
    }
    if (s_card_img == NULL) {
        return;
    }

    s_fat_available = (nds_cd_init_storage() & 1) != 0;
    if (s_fat_available) {
        f = fopen(NDS_CARD_PATH, "rb");
        if (f != NULL) {
            got = fread(s_card_img, 1, MCD_SIZE, f);
            fclose(f);
        }
    }
    if (got != MCD_SIZE) {
        mcd_make_fresh(s_card_img);
    }

    pc_card_attach(0, s_card_img);
    s_last_gen = pc_card_model()->slot[0].generation;
    pc_card_set_call_hooks(NULL, on_card_call_end);
}

void nds_card_flush(void) {
    on_card_call_end();
}
