// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_18 && CONFIG_LV_USE_QRCODE && !CONFIG_MUSE_GADGET_BLE_STANDALONE
#define MUSE_PHONE_PORTAL 1
typedef enum {
    PORTAL_IDLE, PORTAL_REQUEST, PORTAL_SCAN, PORTAL_READY, PORTAL_JOIN,
    PORTAL_SAVED, PORTAL_FAILED, PORTAL_CANCELLED, PORTAL_EXPIRED, PORTAL_BUSY,
    PORTAL_UNAVAILABLE, PORTAL_STORAGE, PORTAL_TEST_OK
} muse_portal_state_t;
typedef struct {
    muse_portal_state_t state;
    unsigned remaining;
    char ssid[21], key[17];
} muse_portal_view_t;

// Display only. The temporary AP key must not enter logs or the console.
void muse_portal_view(muse_portal_view_t *view);
bool muse_portal_start(bool diagnostic);
void muse_portal_cancel(void);
bool muse_portal_active(void);
bool muse_portal_pending(void);
bool muse_portal_cancelled(void);
const char *muse_portal_status(void);
// Run synchronously on the Wi-Fi keeper, never the LVGL or Bluetooth task.
void muse_portal_run(bool busy);
#else
#define MUSE_PHONE_PORTAL 0
#endif
