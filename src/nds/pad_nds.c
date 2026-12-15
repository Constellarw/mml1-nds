#include "nds_port.h"
#include "pad.h"

#include "nds_sdk.h"

static u16 s_pad_mask;
static int s_l2_held;
static int s_r2_held;
static u16 s_script_mask;   /* autopilot builds: the press script's buttons, ORed in */

static u16 nds_pad_source(void) {
    return s_pad_mask;
}

void nds_pad_init(void) {
    s_pad_mask = 0;
    s_l2_held = 0;
    s_r2_held = 0;
    pc_pad_reset();
    pc_pad_set_source(nds_pad_source);
}

void nds_pad_poll(void) {
    u32 keys;
    u16 mask = 0;

    scanKeys();
    keys = keysHeld();

    if (keys & KEY_SELECT) mask |= PC_PAD_SELECT;
    if (keys & KEY_START)  mask |= PC_PAD_START;
    if (keys & KEY_UP)     mask |= PC_PAD_UP;
    if (keys & KEY_RIGHT)  mask |= PC_PAD_RIGHT;
    if (keys & KEY_DOWN)   mask |= PC_PAD_DOWN;
    if (keys & KEY_LEFT)   mask |= PC_PAD_LEFT;
    if (keys & KEY_L)      mask |= PC_PAD_L1;
    if (keys & KEY_R)      mask |= PC_PAD_R1;
    if (keys & KEY_X)      mask |= PC_PAD_TRIANGLE;
    if (keys & KEY_A)      mask |= PC_PAD_CIRCLE;
    if (keys & KEY_B)      mask |= PC_PAD_CROSS;
    if (keys & KEY_Y)      mask |= PC_PAD_SQUARE;

    s_l2_held = 0;
    s_r2_held = 0;
    if (keys & KEY_TOUCH) {
        touchPosition touch;
        touchRead(&touch);
        if (touch.px < 128) {
            mask |= PC_PAD_L2;
            s_l2_held = 1;
        } else {
            mask |= PC_PAD_R2;
            s_r2_held = 1;
        }
    }

    mask |= s_script_mask;
    s_pad_mask = mask;
    pc_pad_set_mask(mask);
}

void nds_pad_set_script_mask(u16 mask) {
    s_script_mask = mask;
    s_pad_mask = (u16)(s_pad_mask | mask);
    pc_pad_set_mask(s_pad_mask);
}

int nds_pad_l2_held(void) {
    return s_l2_held;
}

int nds_pad_r2_held(void) {
    return s_r2_held;
}
