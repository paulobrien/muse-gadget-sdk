/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_motion.h"
#include "muse_motion_core.h"
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C || (CONFIG_MUSE_BOARD_WAVESHARE_S3_18 && CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION)
#include "boards/qmi8658_motion.h"
#if MUSE_SQUARE_FIFO
#include "boards/s3_18_motion.h"
#endif
#endif
#include "muse_board.h"
#include "muse_settings.h"
#if CONFIG_MUSE_SCREEN_ROTATION
#include "muse_rotation.h"
#endif
#include "esp_log.h"
#include <stdatomic.h>
#include <stdio.h>

static muse_motion_core_t s_core;
static bool s_requested, s_polled;
static atomic_bool s_active, s_quiet;
static atomic_int s_pose;
static atomic_int s_x, s_y, s_z;
static uint32_t s_last_poll, s_last_sample;
static bool s_was_asleep;
static atomic_uint s_wakes;
static atomic_uint s_detection_ms;
#if CONFIG_MUSE_SCREEN_ROTATION
static muse_tilt_t s_tilt = { .edge = -1 };
static atomic_int s_edge = -1;
static atomic_uint s_turn = MUSE_PANEL_UPRIGHT;
static bool s_gestures_asked, s_auto_asked;   /* each switch as last seen, for the retry after a fault */
int muse_motion_edge(void) { return atomic_load(&s_edge); }
unsigned muse_display_turn(void) { return atomic_load(&s_turn); }
void muse_display_set_turn(unsigned turn) { atomic_store(&s_turn, turn); }
#endif

void muse_motion_xy(int *x, int *y)
{
    *x = atomic_load(&s_x);
    *y = atomic_load(&s_y);
}

bool muse_motion_active(void) { return atomic_load(&s_active); }
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_SCREEN_ROTATION
#include "muse_clock.h"
#include "muse_daily.h"
static atomic_bool s_scheduled;
static bool scheduled(uint32_t now)
{
    static uint32_t sampled;
    if (!muse_settings_quiet_hours()) return false;
    if (sampled && now - sampled < 1000) return atomic_load(&s_scheduled);
    sampled = now;
    struct tm local;
    return muse_clock_local(&local) && muse_quiet_interval(local.tm_hour,
                   muse_settings_quiet_hour(false), muse_settings_quiet_hour(true));
}
bool muse_motion_quiet(void) { return atomic_load(&s_quiet) || atomic_load(&s_scheduled); }
unsigned muse_motion_wake_count(void) { return atomic_load(&s_wakes); }
#else
bool muse_motion_quiet(void) { return atomic_load(&s_quiet); }
#endif
#if MUSE_ROUND_WOM
static atomic_uint s_arms, s_irqs, s_checks, s_drift, s_fallback;
static atomic_bool s_armed;
static bool s_holding;
static muse_motion_sample_t s_anchor;
static uint32_t s_still_since;

static bool near_anchor(muse_motion_sample_t a, int limit)
{
    int64_t x = a.x - s_anchor.x, y = a.y - s_anchor.y, z = a.z - s_anchor.z;
    return x*x + y*y + z*z < limit*limit;
}

/* Fail closed to the original polling path for this boot. Reset only
 * the IMU if an I2C error interrupted the command handshake. */
static void failed(esp_err_t err);
static void resume_polling(uint32_t now, unsigned reason)
{
    atomic_store(&s_armed, false);
    s_holding = false;
    s_last_sample = now;
    s_polled = false;
    if (muse_qmi8658_disarm() != ESP_OK) {
        reason = 4;
        if (muse_board->motion_enable(true) != ESP_OK) failed(ESP_FAIL);
    }
    if (reason) atomic_store(&s_fallback, reason);
}

static void try_standby(muse_motion_sample_t a, uint32_t now, bool eligible)
{
    if (!eligible || atomic_load(&s_fallback) || !s_core.have_reference ||
        s_core.moving || s_core.settling || s_core.lowering || s_core.rising ||
        s_core.rise_pending || s_core.bad || s_core.woke || s_core.rebase) {
        s_holding = false;
        return;
    }
    if (!s_holding || !near_anchor(a, 65)) {
        s_anchor = a;
        s_still_since = now;
        s_holding = true;
        return;
    }
    if (now - s_still_since < 1500) return;
    if (muse_qmi8658_arm() != ESP_OK) {
        resume_polling(now, 1);
        return;
    }
    atomic_fetch_add(&s_arms, 1);
    atomic_store(&s_armed, true);
}
#endif

#if MUSE_SQUARE_FIFO
static atomic_bool s_fifo;
static atomic_uint s_batches, s_samples, s_fifo_error;
static uint32_t s_window, s_received;
#endif

uint32_t muse_motion_poll_ms(void)
{
#if MUSE_SQUARE_FIFO
    if (atomic_load(&s_fifo) && muse_state_asleep()) return 150;
#endif
#if MUSE_ROUND_WOM
    if (atomic_load(&s_armed)) return 1000;
#endif
#if CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
    if (!muse_state_asleep()) return 20;
#endif
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_SCREEN_ROTATION
    if (atomic_load(&s_scheduled)) return muse_state_asleep() ? 250 : 100;
#endif
    return muse_settings_lift_wake() ? 50 : muse_state_asleep() ? 250 : 100;
}

static void clear_state(void)
{
#if CONFIG_MUSE_SCREEN_ROTATION
    s_tilt.edge = -1;
    atomic_store(&s_edge, -1);
#endif
    muse_motion_reset(&s_core);
    atomic_store(&s_quiet, false);
    atomic_store(&s_pose, MUSE_POSE_UNKNOWN);
    atomic_store(&s_x, 0);
    atomic_store(&s_y, 0);
    atomic_store(&s_z, 0);
}

static void failed(esp_err_t err)
{
    atomic_store(&s_active, false);
    clear_state();
    (void)muse_board->motion_enable(false);
    ESP_LOGW("muse_motion", "motion disabled (%s); toggle gestures off/on to retry", esp_err_to_name(err));
}

static bool classify_sample(muse_motion_sample_t a, uint32_t now)
{
    s_last_sample = now;
    atomic_store(&s_x, a.x);
    atomic_store(&s_y, a.y);
    atomic_store(&s_z, a.z);
#if CONFIG_MUSE_SCREEN_ROTATION
    atomic_store(&s_edge, muse_stable_edge(&s_tilt, muse_up_edge(a.x, a.y, a.z), now));
#endif
    bool wake = muse_motion_update(&s_core, a, now);
    atomic_store(&s_pose, s_core.pose);
    atomic_store(&s_quiet, muse_settings_face_down_quiet() && s_core.pose == MUSE_POSE_DOWN);
    return wake;
}

#if MUSE_SQUARE_FIFO
/* The input task owns FIFO and direct sampling. A full sensor reset clears
 * read mode and the command handshake even after a partially completed read. */
static void end_batching(unsigned fault)
{
    atomic_store(&s_fifo, false);
    if (fault) {
        atomic_store(&s_fifo_error, fault);
        clear_state();
    }
    s_polled = false;
    esp_err_t err = muse_board->motion_enable(true);
    if (err != ESP_OK) failed(err);
}

static bool read_batch(uint32_t now)
{
    if (now - s_last_poll < muse_motion_poll_ms()) return false;
    s_last_poll = now;
    unsigned count;
    muse_motion_sample_t samples[MUSE_FIFO_MAX];
    esp_err_t err = muse_qmi8658_fifo_read(samples, &count);
    uint32_t elapsed = now - s_last_sample;
    if (err == ESP_ERR_NOT_FINISHED && elapsed < 300) return false;
    if (err != ESP_OK || elapsed > 500 || elapsed < count) {
        end_batching(err == ESP_ERR_NOT_FINISHED ? 2 : 3);
        return false;
    }
    atomic_fetch_add(&s_batches, 1);
    atomic_fetch_add(&s_samples, count);
    s_received += count;
    uint32_t window = now - s_window;
    if (window >= 2000) {
        /* Fault on a stalled or mismatched ODR even if some reads succeed. */
        if (s_received * 1000 < 16 * window || s_received * 1000 > 26 * window) {
            end_batching(4);
            return false;
        }
        s_window = now;
        s_received = 0;
    }
    /* Anchor the newest sample at the poll. Preserve 21 Hz spacing unless
     * the previous poll was too close. Use elapsed deltas across wrap. */
    /* Four samples span three intervals. Compressing all four into a
     * 150 ms poll would put successive samples below the 40 ms lift dwell. */
    unsigned intervals = count - 1;
    uint32_t span = (intervals * 1000 + 10) / 21;
    if (span >= elapsed) span = elapsed - 1;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t at = now;
        if (intervals) at -= ((intervals - i) * span + intervals / 2) / intervals;
        if (classify_sample(muse_s3_18_axes(samples[i]), at)) {
            atomic_fetch_add(&s_wakes, 1);
            atomic_store(&s_detection_ms, now - s_core.moved_ms);
            end_batching(0);
            return true;
        }
    }
    return false;
}
#endif

bool muse_motion_tick(uint32_t now)
{
    bool asleep = muse_state_asleep();
    if (asleep && !s_was_asleep) {
        /* A movement made before pressing Sleep must not immediately undo
         * that explicit action. Start the next pickup from the current pose. */
        s_core.moving = s_core.settling = false;
        s_core.rising = s_core.rise_pending = s_core.rise_woke = false;
        s_core.woke = false;
        if (s_core.have_reference) s_core.rebase = true;
    }
    s_was_asleep = asleep;
    bool lift = muse_settings_lift_wake();
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_SCREEN_ROTATION
    bool silent = scheduled(now);
    atomic_store(&s_scheduled, silent);
    lift = lift && !silent;
#endif
    bool gestures = lift || muse_settings_face_down_quiet(), wanted = gestures, retry = false;
#if CONFIG_MUSE_SCREEN_ROTATION
    /* Auto keeps the sensor on while awake beside the gestures. After a fault, a switch turned back on retries it
     * as without Auto: both gestures off then one on, or Orientation off Auto and back. */
    bool turning = muse_settings_rotation() == MUSE_ROTATE_AUTO;
    retry = s_requested && !muse_motion_active() && ((gestures && !s_gestures_asked) || (turning && !s_auto_asked));
    s_gestures_asked = gestures;
    s_auto_asked = turning;
    wanted |= !asleep && turning;
#endif
    muse_motion_sample_t a;
#if MUSE_ROUND_WOM
    bool standby = asleep && lift && wanted;
    bool parked = atomic_load(&s_armed);
    bool event = false;
    if (!standby) {
        s_holding = false;
        if (parked) resume_polling(now, 0);
        parked = false;
    }
    if (parked) {
        if (!muse_qmi8658_pending() && now - s_last_poll < 1000) return false;
        s_last_poll = now;
        if (muse_qmi8658_check(&event) != ESP_OK) {
            resume_polling(now, 2);
            return false;
        }
        bool pin = muse_qmi8658_pending();
        if (pin) atomic_fetch_add(&s_irqs, 1);
        else atomic_fetch_add(&s_checks, 1);
        /* Keep the settled gravity reference across an intentional gap
         * only. An unacknowledged line or missed interrupt stops rearming. */
        if (pin || event) {
            muse_motion_sample_t first;
            bool fresh = muse_board->motion_read(&first) == ESP_OK;
            resume_polling(now, pin == event ? 0 : 3);
            if (!muse_motion_active()) return false;
            s_core.last_ms = now;
            if (fresh) {
                a = first;
                goto classify;
            }
            return false;
        }
        /* WoM can suppress data-ready until the host exits that mode.
         * Use a fresh sample for slow drift only when one is available. */
        esp_err_t sample = muse_board->motion_read(&a);
        if (sample == ESP_ERR_NOT_FINISHED) return false;
        if (sample != ESP_OK) {
            resume_polling(now, 2);
            return false;
        }
        if (near_anchor(a, 95)) return false;
        atomic_fetch_add(&s_drift, 1);
        resume_polling(now, 0);
        if (!muse_motion_active()) return false;
        s_core.last_ms = now;
        goto classify;
    }
#endif
#if MUSE_SQUARE_FIFO
    if (atomic_load(&s_fifo)) {
        if (asleep && lift && wanted && !retry) return read_batch(now);
        end_batching(0);
    }
#endif
    if (wanted != s_requested || retry) {
        s_requested = wanted;
        clear_state();
        s_polled = false;
        if (!muse_board->motion_enable || !muse_board->motion_read) return false;
        esp_err_t err = muse_board->motion_enable(wanted);
        atomic_store(&s_active, wanted && err == ESP_OK);
        s_last_sample = now;
        if (err != ESP_OK) failed(err);
    }
    if (!muse_motion_active()) return false;
    /* Lift wake follows the 21 Hz sensor at 20 Hz; quiet-only keeps its
     * slower cadence. The input wait uses this same interval. */
    uint32_t interval = muse_motion_poll_ms();
    if (s_polled && (uint32_t)(now - s_last_poll) < interval) return false;
    s_polled = true;
    s_last_poll = now;
    esp_err_t err = muse_board->motion_read(&a);
    if (err == ESP_ERR_NOT_FINISHED && (uint32_t)(now - s_last_sample) < 1000) return false;
    if (err != ESP_OK) {
        failed(err);
        return false;
    }
#if MUSE_ROUND_WOM
classify:
    s_last_poll = now;
    s_polled = true;
#endif
    bool wake = classify_sample(a, now);
#if MUSE_SQUARE_FIFO
    if (asleep && lift && !wake && s_core.have_reference && !s_core.moving && !s_core.settling &&
        !s_core.rising && !s_core.lowering && !s_core.rise_pending && !s_core.rebase && !s_core.bad &&
        !s_core.woke && !atomic_load(&s_fifo_error)) {
        if (muse_qmi8658_fifo_start() != ESP_OK) end_batching(1);
        else {
            s_window = now;
            s_received = 0;
            atomic_store(&s_fifo, true);
        }
    }
#endif
#if MUSE_ROUND_WOM
    try_standby(a, now, standby && !wake);
#endif
    wake = wake && lift;
    if (wake && asleep) {
        atomic_fetch_add(&s_wakes, 1);
        atomic_store(&s_detection_ms, (uint32_t)(now - s_core.moved_ms));
    }
    return wake;
}

void muse_motion_status(void)
{
    static const char *const poses[] = { "unknown", "face_up", "face_down", "upright" };
    /* Diagnostic fields are individual snapshots, not a synchronized frame. */
    printf("@motion {\"active\":%s,\"lift_wake\":%s,\"face_down_quiet\":%s,\"quiet\":%s,"
           "\"pose\":\"%s\",\"accel_mg\":[%d,%d,%d],\"asleep\":%s,\"wakes\":%u,\"detect_ms\":%u",
           muse_motion_active() ? "true" : "false", muse_settings_lift_wake() ? "true" : "false",
           muse_settings_face_down_quiet() ? "true" : "false", muse_motion_quiet() ? "true" : "false",
           poses[atomic_load(&s_pose)], atomic_load(&s_x), atomic_load(&s_y), atomic_load(&s_z),
           muse_state_asleep() ? "true" : "false", atomic_load(&s_wakes), atomic_load(&s_detection_ms));
#if CONFIG_MUSE_SCREEN_ROTATION
    printf(",\"angle\":%u,\"edge\":%d,\"upright\":%d,\"rotation\":%d",
           90 * muse_display_turn(), muse_motion_edge(), muse_settings_upright(), muse_settings_rotation());
#endif
#if MUSE_ROUND_WOM
    printf(",\"armed\":%s,\"arms\":%u,\"irqs\":%u,\"checks\":%u,\"drift\":%u,\"fallback\":%u",
           atomic_load(&s_armed) ? "true" : "false", atomic_load(&s_arms),
           atomic_load(&s_irqs), atomic_load(&s_checks), atomic_load(&s_drift), atomic_load(&s_fallback));
#endif
#if MUSE_SQUARE_FIFO
    printf(",\"fifo\":%s,\"batches\":%u,\"samples\":%u,\"fifo_error\":%u",
           atomic_load(&s_fifo) ? "true" : "false", atomic_load(&s_batches),
           atomic_load(&s_samples), atomic_load(&s_fifo_error));
#endif
    puts("}");
    fflush(stdout);
}
