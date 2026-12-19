// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "muse_motion_core.h"

/* On the 1.8 V2, screen-up reads -Z and the top edge reads +X.
 * Map the IMU to display coordinates before both lift and tilt detection.
 * Swap X/Y as well as reversing Z to keep the axes right-handed. */
static inline muse_motion_sample_t muse_s3_18_axes(muse_motion_sample_t raw)
{
    return (muse_motion_sample_t){ raw.y, raw.x, (int16_t)-raw.z };
}
