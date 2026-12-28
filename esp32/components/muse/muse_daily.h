// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Equal endpoints disable the interval. Unknown time never silences audio. */
static inline bool muse_quiet_interval(int hour, unsigned start, unsigned end)
{
    if (hour < 0 || hour >= 24 || start >= 24 || end >= 24 || start == end) return false;
    unsigned h = (unsigned)hour;
    return start < end ? h >= start && h < end : h >= start || h < end;
}

static inline bool muse_daily_due(int64_t now, int64_t last, bool enabled, bool usb, bool awake)
{
    return enabled && usb && awake && now >= 60000000LL &&
           (!last || (now >= last && now - last >= 86400000000LL));
}
