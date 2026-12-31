// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum { PH_BYTES = 4 + 3*90*12, NOTE_TEXT_MAX = 320 };

static inline bool ph_valid(const uint8_t *data, size_t bytes)
{
    if (bytes < 4 || data[0] != 1) return false;
    for (unsigned i=1; i<=3; ++i)
        if (data[i] < 16 || data[i] > 90) return false;
    if (bytes != 4u + 12u*(data[1]+data[2]+data[3])) return false;
    for (unsigned i=4; i<bytes; i+=12) {
        int norm=0;
        for (unsigned j=0; j<12; ++j) {
            int v=(int8_t)data[i+j];
            norm += v*v;
        }
        if (norm > 10500 || norm < 9500) return false;
    }
    return true;
}

bool muse_personal_console(const char *line);
bool muse_personal_read(uint8_t *data, size_t *bytes);
