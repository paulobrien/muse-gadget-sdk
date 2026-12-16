/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

/* At 16 kHz, 64 samples give a 4 ms envelope bin. Keep the last 200 ms
 * of speaker levels and running statistics, never the microphone PCM. */
enum { ECHO_BINS = 51, ECHO_WINDOW = 500 };
typedef struct {
    unsigned count;
    float speaker[ECHO_BINS], sx[ECHO_BINS], sxx[ECHO_BINS], sxy[ECHO_BINS];
    float sy, syy;
} muse_echo_probe_t;

static inline void muse_echo_reset(muse_echo_probe_t *p)
{
    memset(p, 0, sizeof(*p));
}

static inline float muse_echo_level(const int16_t *samples)
{
    int sum = 0;
    for (int i = 0; i < 64; ++i) {
        int v = samples[i];
        sum += v < 0 ? -v : v;
    }
    return sum / 64.0f;
}

/* Feed the same speaker/microphone chunk pair as the software AEC.
 * -1 while collecting, 0 for a weak or ambiguous result, otherwise ms.
 * The score measures similarity, not probability or echo suppression. */
static inline int muse_echo_feed(muse_echo_probe_t *p, const int16_t *out,
                                 const int16_t *mic, unsigned *score)
{
    for (int j = 0; j < 320; j += 64) {
        unsigned pos = p->count % ECHO_BINS;
        p->speaker[pos] = muse_echo_level(out + j);
        if (++p->count < ECHO_BINS) continue;
        float y = muse_echo_level(mic + j);
        p->sy += y;
        p->syy += y * y;
        for (unsigned lag = 0; lag < ECHO_BINS; ++lag) {
            float x = p->speaker[pos];
            p->sx[lag] += x;
            p->sxx[lag] += x * x;
            p->sxy[lag] += x * y;
            pos = pos ? pos - 1 : ECHO_BINS - 1;
        }
    }
    if (p->count < ECHO_WINDOW + ECHO_BINS - 1) return -1;
    float vy = p->syy - p->sy * p->sy / ECHO_WINDOW;
    float peak = 0;
    int best = 0;
    for (int i = 0; i < ECHO_BINS; ++i) {
        float vx = p->sxx[i] - p->sx[i] * p->sx[i] / ECHO_WINDOW;
        float xy = p->sxy[i] - p->sx[i] * p->sy / ECHO_WINDOW;
        float r = vx > 64 * ECHO_WINDOW && vy > 4 * ECHO_WINDOW ? xy / sqrtf(vx * vy) : 0;
        p->sxy[i] = r;
        if (r > peak) { peak = r; best = i; }
    }
    /* Reject a second comparable peak a chunk or more away. A peak at
     * the search boundary cannot establish an in-range reference. */
    int ms = peak >= 0.6f && best >= 5 && best < ECHO_BINS - 1 ? 4 * best : 0;
    for (int i = 0; i < ECHO_BINS; ++i) {
        if ((i <= best - 5 || i >= best + 5) && p->sxy[i] >= peak - 0.08f) ms = 0;
    }
    *score = peak >= 1 ? 100 : (unsigned)(peak * 100 + 0.5f);
    muse_echo_reset(p);
    return ms;
}
