// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include <string.h>

/* A strip has one extra row of storage. The view starts x % width
 * pixels into it. On every row, the tail lost to a horizontal shift
 * becomes the newly exposed edge of the neighbouring row. */
enum { SLIDE_W = 466, SLIDE_H = 76, SLIDE_GROUPS = (SLIDE_W+SLIDE_H-1)/SLIDE_H };

typedef struct {
    uint16_t *pixels;
    unsigned pass;
    int x;
} slide_rows_t;

typedef struct { int x, count; } slide_span_t;

static inline slide_span_t slide_exposed(const slide_rows_t *r, unsigned pass, int x)
{
    int delta = x - r->x;
    if (r->pass && r->pass + 1 == pass && r->x / SLIDE_W == x / SLIDE_W) {
        if (delta > 0 && delta < SLIDE_W) return (slide_span_t){SLIDE_W - delta, delta};
        if (delta < 0 && delta > -SLIDE_W) return (slide_span_t){0, -delta};
    }
    return (slide_span_t){0, SLIDE_W};
}
