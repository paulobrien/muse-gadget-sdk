// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif

/* RGB565, one polar quadrant. Bits 6..13 are the direction, 0..5 the depth
 * in units of 5/8 of a reference pixel. The two surfaces of the lens move independently. */
enum { GLASS_ROWS = 233, GLASS_INSET = 5, GLASS_DEPTH = 28, GLASS_ROUND_DEPTH = 21,
       GLASS_ANGLES = 1024, GLASS_WAVE = 204, GLASS_HALF = 15,
#if CONFIG_MUSE_AMOLED_BT_VOICE && !CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
       GLASS_PIXELS = 8448    /* 8236 samples at 368 x 448 */
#else
       GLASS_PIXELS = 11200
#endif
};
/* 368 x 448. Leave six unlit pixels beyond the inner reflection, even
 * when the speaker grows. Reserve a separate row for the page dots. */
enum { GLASS_RECT_SAFE = GLASS_INSET + GLASS_DEPTH + 6,
       GLASS_RECT_FOOT = GLASS_RECT_SAFE + 14,
       GLASS_RECT_KEY_Y = 92 };
typedef enum { GLASS_OFF, GLASS_HOME, GLASS_LISTEN, GLASS_BUSY, GLASS_REPLY,
               GLASS_NOTE, GLASS_SAVED } glass_mode_t;
typedef struct { uint16_t start, end, offset; } glass_row_t;
typedef struct {
    int w, h, wave_y;
    glass_mode_t mode;
    glass_row_t rows[GLASS_ROWS];
    uint16_t samples[GLASS_PIXELS];
    uint16_t film[128*80];
    bool panel_order, ribbon_only;
    uint16_t rays[GLASS_ANGLES][2];
    uint16_t ribbon[GLASS_WAVE][2*GLASS_HALF+1];
    int16_t sine[1024];
    int tilt_x, tilt_y, follow_x, follow_y, anchor_x, anchor_y;
    unsigned level;
    uint32_t ms, moving_ms, primary, secondary, phase;
} muse_glass_t;
bool muse_glass_init(muse_glass_t *g, int w, int h, int radius);
void muse_glass_frame(muse_glass_t *g, glass_mode_t mode, uint32_t ms, unsigned level,
                      int x_mg, int y_mg, uint32_t primary, uint32_t secondary, int wave_y);
void muse_glass_paint(const muse_glass_t *g, void *base, int stride, int x, int y, int width, int height, bool swapped);
bool muse_glass_wave(glass_mode_t mode);
unsigned muse_glass_period(muse_glass_t *g, uint32_t now, int x, int y, bool powered);
