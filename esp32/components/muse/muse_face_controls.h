// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <math.h>
#include <stdbool.h>

/* Centre-relative speaker position. Mirror x for the battery badge.
 * Include the pressed radius so the speaker stays inside the ring. */
typedef struct { int x, y; } muse_control_pos_t;

static inline muse_control_pos_t muse_speaker_position(int w, int h, bool round_face,
                                                       int inner, int radius, bool mirrored)
{
    if (mirrored && w == 368 && h == 448) {
        /* 56 px corner, 8 px mic band. The held button has radius 31. */
        return (muse_control_pos_t){60 - w / 2, 42 - h / 2};
    }
    if (!round_face) {
        return (muse_control_pos_t){-w / 2 + 8 + radius, -h / 2 + 8 + radius};
    }
    /* Lift the pair clear of the upper side-button hint on a round face. */
    int y = mirrored && w == 466 ? -130 : mirrored ? -inner * 11 / 16 : -inner * 5 / 8;
    int d = inner - radius - 4;
    int square = d * d - y * y;
    return (muse_control_pos_t){square > 0 ? -(int)sqrtf((float)square) : 0, y};
}
