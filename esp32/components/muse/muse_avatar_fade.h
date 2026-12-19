/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once
#include <stdint.h>

// Fade to black with weight 0..256. The six green bits between red and
// blue cannot isolate those two products across an eight-bit shift.
static inline uint16_t muse_avatar_fade_rgb565(uint16_t pixel, unsigned weight) {
    unsigned red = ((pixel >> 11) * weight) >> 8;
    unsigned green = (((pixel >> 5) & 63u) * weight) >> 8;
    unsigned blue = ((pixel & 31u) * weight) >> 8;
    return (uint16_t)((red << 11) | (green << 5) | blue);
}
