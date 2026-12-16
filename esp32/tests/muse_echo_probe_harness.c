/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include "muse_echo_probe.h"

static unsigned seed = 1;
static int noise(void)
{
    seed = 1664525u * seed + 1013904223u;
    return (int)(seed >> 17) - 16384;
}

static int trial(int lag, int periodic, int silence)
{
    muse_echo_probe_t p = {0};
    int16_t out[320], mic[320], history[ECHO_BINS] = {0};
    unsigned score = 0;
    int result = -1;
    for (int chunk = 0; chunk < 110; ++chunk) {
        for (int j = 0; j < 5; ++j) {
            int k = chunk * 5 + j;
            history[k % ECHO_BINS] = silence ? 0 : periodic ? 500 * (k % 12) : noise();
            for (int i = j*64; i < (j+1)*64; ++i) {
                out[i] = history[k % ECHO_BINS];
                mic[i] = lag < 0 ? noise() : history[(k+ECHO_BINS-lag) % ECHO_BINS] / 4 + noise()/64;
            }
        }
        result = muse_echo_feed(&p, out, mic, &score);
        if (chunk < 109) assert(result == -1);
    }
    assert(p.count == 0);
    if (result) assert(score > 90 && score <= 100);
    return result;
}

int main(void)
{
    for (int lag = 5; lag < ECHO_BINS-1; lag++) assert(trial(lag,0,0) == lag*4);
    assert(!trial(0,0,0) && !trial(4,0,0) && !trial(50,0,0));
    assert(!trial(11,1,0) && !trial(20,0,1) && !trial(-1,0,0));
    return 0;
}
