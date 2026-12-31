// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>

/* UI only. The 1.75C sample with a 4100 mV target plateaus at 95.
 * Keep 0..20 unchanged, including all the low-battery thresholds. */
static inline int muse_gauge_display(int raw, bool limited, bool relative)
{
    if (!limited || !relative || raw <= 20) return raw;
    if (raw >= 95) return 100;
    return 20 + ((raw-20)*80 + 37)/75;
}
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
bool muse_round_limited(void);
#endif
