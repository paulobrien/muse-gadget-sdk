// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include <string.h>

/* Each row is a circular window in tileview coordinates. Reuse only
 * the intersection with the immediately preceding view. */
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

/* The cache and layer never alias. Copy only the requested columns.
 * A row wraps at most once even while dragging back the other way. */
static inline void slide_move(uint16_t *cache, uint16_t *buf, int x, int y_count,
                              slide_span_t s, int save)
{
    if (s.count <= 0) return;
    int off = (x + s.x) % SLIDE_W;
    int first = s.count < SLIDE_W - off ? s.count : SLIDE_W - off;
    int rest = s.count - first;
    for (int y = 0; y < y_count; ++y) {
        uint16_t *c = cache + y*SLIDE_W, *b = buf + y*SLIDE_W + s.x;
        if (save) {
            memcpy(c + off, b, first*2);
            if (rest) memcpy(c, b + first, rest*2);
        } else {
            memcpy(b, c + off, first*2);
            if (rest) memcpy(b + first, c, rest*2);
        }
    }
}
