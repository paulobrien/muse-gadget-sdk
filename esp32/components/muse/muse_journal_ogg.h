// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "muse_journal_store.h"
#include <string.h>

/* One second at most, even for a full flash queue. All packets are shorter
 * than 255 bytes so each uses exactly one Ogg lacing byte. */
enum { J_OGG_HEADER = 27, J_OGG_PAGE = J_OGG_HEADER + J_HZ * (1 + J_PACKET) };
_Static_assert(J_PACKET == 25 && J_HZ == 50, "20 ms mono CELT packets");

static inline void journal_le32(uint8_t *dst, uint32_t n)
{
    for (int i = 0; i < 4; ++i) dst[i] = (uint8_t)(n >> (8*i));
}

static inline void journal_ogg_crc(uint8_t *p, size_t n)
{
    /* Ogg uses the non-reflected polynomial, with zero initial and final XOR. */
    uint32_t crc = 0;
    for (size_t i = 0; i < n; ++i) {
        crc ^= (uint32_t)p[i] << 24;
        for (int b = 0; b < 8; ++b)
            crc = (crc << 1) ^ ((crc >> 31) ? 0x04c11db7u : 0);
    }
    journal_le32(p+22, crc);
}

/* Granule positions count decoded samples at 48 kHz. The recorder stores
 * neither preroll nor a flush packet. Preserve exactly the local replay span. */
static inline size_t journal_ogg_page(uint8_t *p, uint32_t serial, unsigned seq,
                                      unsigned frames, const uint8_t *packets)
{
    static const uint8_t head[] = "OpusHead\1\1\0\0\x80\x3e\0\0\0\0\0";
    static const uint8_t tags[] = "OpusTags\4\0\0\0Muse\0\0\0\0";
    if (!frames || frames > J_MAX || seq >= 2 + (frames+J_HZ-1)/J_HZ) return 0;
    memset(p, 0, J_OGG_HEADER);
    memcpy(p, "OggS", 4);
    journal_le32(p+14, serial);
    journal_le32(p+18, seq);
    size_t size;
    if (seq < 2) {
        p[5] = seq == 0 ? 2 : 0;
        p[26] = 1;
        p[27] = seq == 0 ? sizeof(head)-1 : sizeof(tags)-1;
        memcpy(p+28, seq == 0 ? head : tags, p[27]);
        size = 28 + p[27];
    } else {
        unsigned first = (seq-2)*J_HZ;
        unsigned count = frames-first < J_HZ ? frames-first : J_HZ;
        if (!packets) return 0;
        for (unsigned i=0; i<count; ++i)
            if (packets[i*J_PACKET] != 0xb8) return 0;
        p[5] = first+count == frames ? 4 : 0;
        journal_le32(p+6, (first+count)*960u);
        p[26] = (uint8_t)count;
        memset(p+27, J_PACKET, count);
        memcpy(p+27+count, packets, count*J_PACKET);
        size = J_OGG_HEADER + count*(1+J_PACKET);
    }
    journal_ogg_crc(p, size);
    return size;
}
