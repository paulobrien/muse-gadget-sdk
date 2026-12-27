// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "muse_update.h"
#if CONFIG_MUSE_COMMUNITY_OTA
#include "esp_partition.h"
bool community_requested(const char *url);
bool community_header(const char *version, const uint8_t *head);
bool community_progress(size_t written, size_t next);
bool community_verified(const esp_partition_t *target, size_t written, void *buf, size_t cap);
#endif
