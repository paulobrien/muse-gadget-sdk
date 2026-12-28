// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"

#if CONFIG_MUSE_COMMUNITY_OTA
/* Only Settings may initiate downloads. The serial console is read-only. */
typedef enum {
    UPDATE_IDLE, UPDATE_CHECKING, UPDATE_CURRENT, UPDATE_READY, UPDATE_INSTALLING,
    UPDATE_REBOOT, UPDATE_POWER, UPDATE_NETWORK, UPDATE_BUSY, UPDATE_FAILED,
    UPDATE_INVALID, UPDATE_EXPIRED, UPDATE_STORAGE, UPDATE_DOWNLOAD_FAILED
} muse_update_state_t;

muse_update_state_t muse_update_state(void);
void muse_update_check(void);
void muse_update_poll(void);
bool muse_update_available(void);
void muse_update_install(void);
void muse_update_status(void);
void muse_update_message(char *buf, size_t cap);
bool muse_update_hold(void);
#endif
