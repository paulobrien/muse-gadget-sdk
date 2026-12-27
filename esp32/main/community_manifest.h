// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* The signed prefix pins the entire channel, including the specific partition table. */
#define COMMUNITY_POLICY "muse-ota-v1|preview|wifi-conversation|" CONFIG_MUSE_BOARD_ID \
    "|4294c3a9a4ee2882eeb99ef3a01bed674130eb8fdacac390ef4c5e4576a3afe7|"
#define COMMUNITY_BASE "https://muse-gadget-flasher.pages.dev/"
typedef struct {
    uint8_t policy[sizeof(COMMUNITY_POLICY)-1];
    char version[32];
    uint8_t length[4];
    uint8_t sha[32];
    uint8_t signature[64];
} community_manifest_t;

static inline uint32_t community_length(const community_manifest_t *m)
{
    const uint8_t *p = m->length;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Strict canonical X.Y.Z+g01234567. Source hashes never break version ties. */
static inline bool community_version(const char *s, uint32_t *number)
{
    uint32_t value = 0;
    for (int i = 0; i < 3; i++) {
        unsigned part = 0;
        if (*s < '0' || *s > '9' || (*s == '0' && s[1] >= '0' && s[1] <= '9')) return false;
        while (*s >= '0' && *s <= '9') {
            part = 10 * part + (*s++ - '0');
            if (part > 999) return false;
        }
        if (*s++ != (i < 2 ? '.' : '+')) return false;
        value = value * 1000 + part;
    }
    if (*s++ != 'g') return false;
    for (int i = 0; i < 8; i++, s++) {
        if (!(*s >= '0' && *s <= '9') && !(*s >= 'a' && *s <= 'f')) return false;
    }
    *number = value;
    return !*s;
}

static inline bool community_policy(const community_manifest_t *m, const char *running, bool *newer)
{
    uint32_t current, next, bytes = community_length(m);
    if (memcmp(m->policy, COMMUNITY_POLICY, sizeof(m->policy)) ||
        !bytes || bytes > 0x400000 || bytes % 4096 || m->version[31] ||
        !community_version(m->version, &next) || !community_version(running, &current)) return false;
    for (size_t i = strlen(m->version); i < sizeof(m->version); i++) if (m->version[i]) return false;
    *newer = next > current;
    return next > current || !strcmp(m->version, running);
}
