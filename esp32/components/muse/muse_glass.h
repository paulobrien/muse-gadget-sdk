// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* One mirrored quadrant, plus an angular palette. No framebuffer, heap
 * traffic per frame or floating point in the display flush callback. */
enum { GLASS_ROWS = 233, GLASS_INSET = 6, GLASS_DEPTH = 16,
       GLASS_ANGLES = 128, GLASS_PIXELS = 7200, GLASS_WAVE = 188, GLASS_HALF = 9 };
typedef enum { GLASS_OFF, GLASS_HOME, GLASS_LISTEN, GLASS_BUSY, GLASS_REPLY,
               GLASS_NOTE, GLASS_SAVED } glass_mode_t;
typedef struct {
    uint16_t start, end, offset;
} glass_row_t;
typedef struct {
    int w, h, wave_y;
    glass_mode_t mode;
    glass_row_t rows[GLASS_ROWS];
    uint16_t samples[GLASS_PIXELS];
    uint16_t lut[GLASS_ANGLES][GLASS_DEPTH];
    uint16_t ribbon[GLASS_WAVE][2*GLASS_HALF+1];
    int8_t sine[256];
    int tilt_x, tilt_y;
    unsigned level;
    uint32_t ms;
} muse_glass_t;
bool muse_glass_init(muse_glass_t *g, int w, int h, int radius);
void muse_glass_frame(muse_glass_t *g, glass_mode_t mode, uint32_t ms, unsigned level,
                      int x_mg, int y_mg, uint32_t primary, uint32_t secondary, int wave_y);
void muse_glass_paint(const muse_glass_t *g, void *base, int stride, int x, int y, int width, int height, bool swapped);
bool muse_glass_wave(glass_mode_t mode);
