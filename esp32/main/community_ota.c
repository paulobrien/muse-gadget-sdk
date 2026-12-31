// SPDX-License-Identifier: Apache-2.0
#include "sdkconfig.h"
#if CONFIG_MUSE_COMMUNITY_OTA
#if !CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT || !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE || \
    !CONFIG_HOMEHUB_OTA_ENABLED || CONFIG_HOMEHUB_OTA_BOOT || \
    (CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_SQUARE_BT_VOICE) || CONFIG_MUSE_GADGET_BLE_SMP
#error "Community releases require signed, rollback-capable Wi-Fi updates in the running app"
#endif
#include "community_ota.h"
#include "community_keys.h"
#include "community_manifest.h"
#include "app.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_image_id.h"
#include "muse_journal.h"
#include "muse_link.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"
#include "muse_daily.h"
#include "muse_settings.h"
#include "muse_passcode.h"
#include "psa/crypto.h"
#include <stdatomic.h>
#include <stdio.h>

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_18
#define FEED COMMUNITY_BASE "s3-18.ota"
#define FLASH_CODE 4
#elif CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
#define FEED COMMUNITY_BASE "s3-175c.ota"
#define FLASH_CODE 5
#else
#error "Unknown community target"
#endif

/* The LVGL task owns Check and Install. Only the checking task writes the
 * offer, then publishes READY. No subsequent check can replace it in use. */
static atomic_int phase;
static atomic_uint percent;
static atomic_bool available;
static int64_t last_check;  /* LVGL task only. No recurring timers or wakeups. */
static community_manifest_t offer;
static int64_t expires;
static char image_url[sizeof(COMMUNITY_BASE) + 68];
static _Atomic(TaskHandle_t) dispatching;

static bool authentic(const community_manifest_t *m)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t key = 0;
    const psa_algorithm_t alg = PSA_ALG_ECDSA(PSA_ALG_SHA_256);
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&a, alg);
    psa_status_t rc = psa_import_key(&a, community_feed_key, sizeof(community_feed_key), &key);
    psa_reset_key_attributes(&a);
    if (rc != PSA_SUCCESS) return false;
    rc = psa_verify_message(key, alg, (const uint8_t *)m, offsetof(community_manifest_t, signature),
                            m->signature, sizeof(m->signature));
    psa_destroy_key(key);
    return rc == PSA_SUCCESS;
}

static muse_update_state_t preflight(bool install)
{
    if (install && !muse_state_power().usb) return UPDATE_POWER;
    if (!muse_wifi_connected() || muse_link_state() != MUSE_LINK_ONLINE) return UPDATE_NETWORK;
    if (muse_voice_in_call() || muse_state_mode(NULL) != MUSE_MODE_IDLE || muse_state_asleep()) return UPDATE_BUSY;
#if CONFIG_MUSE_SQUARE_BT_VOICE
    if (muse_voice_phone_busy()) return UPDATE_BUSY;
#endif
#if CONFIG_MUSE_LONG_NOTES
    journal_view_t notes;
    muse_journal_view(&notes);
    if (notes.action) return UPDATE_BUSY;
#endif
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t state;
    if (!running || !target || running->size != 0x400000 || target->size != 0x400000 ||
        !((running->address == 0x20000 && target->address == 0x420000) ||
          (running->address == 0x420000 && target->address == 0x20000)) ||
        esp_ota_get_state_partition(running, &state) != ESP_OK || state != ESP_OTA_IMG_VALID)
        return UPDATE_STORAGE;
    return UPDATE_IDLE;
}

static muse_update_state_t fetch(void)
{
    esp_http_client_config_t cfg = {
        .url = FEED, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 12000,
        .disable_auto_redirect = true, .user_agent = "MuseCommunity/1"
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return UPDATE_FAILED;
    uint8_t data[sizeof(offer)+1];
    size_t n = 0;
    bool complete = false;
    if (esp_http_client_open(client, 0) == ESP_OK && esp_http_client_fetch_headers(client) >= 0 &&
        esp_http_client_get_status_code(client) == 200) {
        int64_t deadline = esp_timer_get_time() + 15000000;
        while (n < sizeof(data) && esp_timer_get_time() < deadline) {
            int got = esp_http_client_read(client, (char *)data+n, sizeof(data)-n);
            if (got <= 0) break;
            n += got;
        }
        complete = esp_http_client_is_complete_data_received(client);
    }
    esp_http_client_cleanup(client);
    if (!complete) return UPDATE_FAILED;
    if (n != sizeof(offer)) return UPDATE_INVALID;
    memcpy(&offer, data, n);
    bool newer;
    if (!authentic(&offer) || !community_policy(&offer, esp_app_get_description()->version, &newer))
        return UPDATE_INVALID;
    if (!newer) return UPDATE_CURRENT;
    strcpy(image_url, COMMUNITY_BASE);
    char *p = image_url + strlen(image_url);
    for (size_t i = 0; i < sizeof(offer.sha); ++i) p += sprintf(p, "%02x", offer.sha[i]);
    strcpy(p, ".bin");
    expires = esp_timer_get_time() + 120000000;
    return UPDATE_READY;
}

static void check_task(void *arg)
{
    muse_update_state_t state = preflight(false);
    if (state == UPDATE_IDLE) state = fetch();
    if (state == UPDATE_CURRENT || state == UPDATE_READY) atomic_store(&available, state == UPDATE_READY);
    atomic_store(&phase, state);
    vTaskDelete(NULL);
}

muse_update_state_t muse_update_state(void)
{
    return atomic_load(&phase);
}

bool muse_update_hold(void)
{
    muse_update_state_t s = muse_update_state();
    return s == UPDATE_INSTALLING || s == UPDATE_REBOOT;
}

void muse_update_check(void)
{
    if (muse_update_hold() || muse_update_state() == UPDATE_CHECKING) return;
    last_check = esp_timer_get_time();
    atomic_store(&phase, UPDATE_CHECKING);
    if (xTaskCreate(check_task, "release", 12288, NULL, 4, NULL) != pdPASS)
        atomic_store(&phase, UPDATE_FAILED);
}

bool muse_update_available(void)
{
    return atomic_load(&available);
}

void muse_update_poll(void)
{
    int64_t now = esp_timer_get_time();
    muse_update_state_t state = muse_update_state();
    if (state == UPDATE_READY && now >= expires) {
        atomic_store(&phase, UPDATE_EXPIRED);
        return;
    }
    if (muse_update_hold() || state == UPDATE_READY || state == UPDATE_CHECKING ||
        !muse_settings_auto_check() || muse_passcode_locked()) return;
    if (muse_daily_due(now, last_check, true, muse_state_power().usb, !muse_state_asleep()) &&
        preflight(false) == UPDATE_IDLE) muse_update_check();
}

static void finished(const ota_event_t *event, void *user)
{
    atomic_store(&phase, event->result == OTA_RESULT_APPLIED ? UPDATE_REBOOT : UPDATE_DOWNLOAD_FAILED);
}

void muse_update_install(void)
{
    if (muse_update_state() != UPDATE_READY) return;
    muse_update_state_t state = preflight(true);
    if (esp_timer_get_time() >= expires) state = UPDATE_EXPIRED;
    if (state != UPDATE_IDLE) {
        atomic_store(&phase, state);
        return;
    }
    atomic_store(&percent, 0);
    atomic_store(&phase, UPDATE_INSTALLING);
    atomic_store(&dispatching, xTaskGetCurrentTaskHandle());
    bool started = app_start_remote_ota(image_url, false, finished, NULL);
    atomic_store(&dispatching, NULL);
    if (!started) atomic_store(&phase, UPDATE_BUSY);
}

/* Disallow arbitrary URLs and force requests, including older setup paths. */
bool community_requested(const char *url)
{
    return atomic_load(&dispatching) == xTaskGetCurrentTaskHandle() &&
           muse_update_state() == UPDATE_INSTALLING && url && !strcmp(url, image_url);
}

bool community_header(const char *version, const uint8_t *head)
{
    muse_image_info_t info;
    return preflight(true) == UPDATE_IDLE && !memcmp(version, offer.version, 32) &&
           (head[3] >> 4) == FLASH_CODE &&
           muse_image_check(head, MUSE_IMAGE_HEAD_BYTES, true, &info) == MUSE_IMAGE_OK &&
           info.flags == muse_board_desc.flags;
}

bool community_progress(size_t written, size_t next)
{
    uint32_t length = community_length(&offer);
    if (written > length || next > length-written) return false;
    unsigned value = written * 100 / length;
    if (value != atomic_load(&percent)) {
        atomic_store(&percent, value);
        muse_state_poke();
    }
    return true;
}

/* Read back the exact signed file, including its signature sector. The SDK
 * still runs esp_ota_end before selecting this inactive slot. */
bool community_verified(const esp_partition_t *target, size_t written, void *buf, size_t cap)
{
    if (written != community_length(&offer) || !cap) return false;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) return false;
    for (size_t i = 0; i < written; ) {
        size_t n = written-i < cap ? written-i : cap;
        if (esp_partition_read(target, i, buf, n) != ESP_OK || psa_hash_update(&op, buf, n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return false;
        }
        i += n;
        if (!(i % 65536)) vTaskDelay(1);
    }
    uint8_t digest[32];
    size_t got;
    psa_status_t result = psa_hash_finish(&op, digest, sizeof(digest), &got);
    psa_hash_abort(&op);
    return result == PSA_SUCCESS && got == sizeof(digest) && !memcmp(digest, offer.sha, got) &&
           preflight(true) == UPDATE_IDLE;
}

void muse_update_status(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    bool valid = p && esp_ota_get_state_partition(p, &state) == ESP_OK && state == ESP_OTA_IMG_VALID;
    printf("@update {\"state\":%d,\"percent\":%u,\"slot\":%lu,\"valid\":%s,\"usb\":%s}\n",
           (int)muse_update_state(), atomic_load(&percent), (unsigned long)(p ? p->address : 0),
           valid ? "true" : "false", muse_state_power().usb ? "true" : "false");
}

void muse_update_message(char *buf, size_t cap)
{
    static const char *const messages[] = {
        [UPDATE_IDLE] = "Wi-Fi updates",
        [UPDATE_CHECKING] = "Checking for updates...",
        [UPDATE_CURRENT] = "Up to date",
        [UPDATE_REBOOT] = "Verified. Restarting...",
        [UPDATE_POWER] = "Connect USB power and retry",
        [UPDATE_NETWORK] = "Connect to Wi-Fi and Muse",
        [UPDATE_BUSY] = "Wait until idle and retry",
        [UPDATE_FAILED] = "Check failed. Try again",
        [UPDATE_INVALID] = "Release rejected",
        [UPDATE_EXPIRED] = "Check again to install",
        [UPDATE_STORAGE] = "Check boot slot and layout",
        [UPDATE_DOWNLOAD_FAILED] = "Update stopped. Check power and Wi-Fi"
    };
    muse_update_state_t s = muse_update_state();
    if (s == UPDATE_READY) {
        snprintf(buf, cap, "Version %s\nConnect USB power. Installation restarts Muse.", offer.version);
    } else if (s == UPDATE_INSTALLING) {
        snprintf(buf, cap, "Installing %u%%\nKeep USB connected", atomic_load(&percent));
    } else {
        snprintf(buf, cap, "%s", messages[s]);
    }
}
#endif
