// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string.h>
#include "muse_rotation.h"

/* A horizontal page redraw on the 466 px round CO5300. LVGL hands us
 * full-width logical strips. Trim only columns wholly outside the glass,
 * allowing two pixels for bezel alignment. Windows remain even on both axes. */
enum { MUSE_SLIDE_DIAMETER = 466 };
static inline int muse_slide_inset(int top, int bottom)
{
    const int r = MUSE_SLIDE_DIAMETER / 2;
    int dy = top > r ? top - r : bottom < r ? r - bottom : 0;
    int lo = 0, hi = r / 2;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        int dx = r - 2 * mid;
        if (dx * dx + dy * dy >= (r + 2) * (r + 2)) lo = mid;
        else hi = mid - 1;
    }
    return lo * 2;
}

/* The trimmed source still has the original stride. Quarter turns
 * trim physical rows, so only the starting row needs adjusting. */
static inline void muse_slide_copy(uint16_t *out, const uint16_t *src,
                                   int height, int inset, int first, int n, unsigned turn)
{
    const int w = MUSE_SLIDE_DIAMETER;
    /* Pack a 2x2 transpose into two aligned word reads and writes. */
    if ((turn & 1) && !((height | first | inset | n) & 1) &&
        !(((uintptr_t)src | (uintptr_t)out) & 3)) {
        typedef uint32_t word_t __attribute__((may_alias));
        const int x = turn == 1 ? first + inset : w - first - inset - n;
        for (int y = 0; y < height; y += 2) {
            const word_t *r = (const word_t *)(src + y * w + x);
            word_t *d = (word_t *)(out + (turn == 1 ? height - 2 - y : y));
            for (int j = 0; j < n / 2; ++j) {
                uint32_t a = r[j], b = r[j + w / 2];
                if (turn == 1) {
                    d[j * height] = (b & 65535) | (a << 16);
                    d[j * height + height / 2] = (b >> 16) | (a & 0xffff0000u);
                } else {
                    int k = (n / 2 - 1 - j) * height;
                    d[k] = (a >> 16) | (b & 0xffff0000u);
                    d[k + height / 2] = (a & 65535) | (b << 16);
                }
            }
        }
        return;
    }
    if (turn & 1) {
        muse_rotate_piece(out, src, w, height, first + inset, n, turn);
        return;
    }
    const int span = w - inset * 2;
    for (int i = 0; i < n; ++i) {
        int y = turn ? height - 1 - (first + i) : first + i;
        const uint16_t *row = src + y * w + inset;
        if (turn) {
            for (int j = 0; j < span; ++j) out[j] = row[span - 1 - j];
        } else {
            memcpy(out, row, span * sizeof(*out));
        }
        out += span;
    }
}
