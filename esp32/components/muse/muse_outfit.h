/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "muse_avatar_render.h"

typedef struct { uint32_t main, second; } muse_outfit_t;
muse_outfit_t muse_outfit_sample(const muse_avatar_pixels_t *image, const uint8_t *alpha);
uint32_t muse_outfit_map(muse_outfit_t pair, uint32_t legacy);
