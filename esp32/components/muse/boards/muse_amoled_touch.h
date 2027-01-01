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

#pragma once

#include <stdatomic.h>
#include <stdio.h>
#include "esp_timer.h"
#include "muse_lcd_touch_read.h"
#include "muse_press_order.h"
#include "muse_ui.h"

/* A single IRQ-backed panel read through muse_lcd_touch_read. Its state is the LVGL task's: the flush callback and
 * LVGL's own read of the panel. A read outside LVGL's (the input task's, while LVGL is paused) is the adapter's.
 * Preserve the adapter's normal read path, including mirror and lost-press handling. */
static lv_timer_t *s_input_timer;
static bool s_dark;
static void (*s_touch_begin)(void);
static atomic_uint s_early, s_downs;
static lv_indev_read_cb_t s_adapter_read;
static bool s_pressed, s_pending, s_sampled, s_far_due, s_last_due;
static lv_point_t s_first, s_far, s_last;   /* where it went down, the farthest it got from there, its last point */
static uint32_t s_first_seq;
static int64_t s_first_us;

/* How far a point is from the touch's first, on either axis (as muse_swipe.h's slop and LVGL's scroll limit). */
static int32_t touch_reach(lv_point_t p)
{
    int32_t dx = p.x > s_first.x ? p.x - s_first.x : s_first.x - p.x;
    int32_t dy = p.y > s_first.y ? p.y - s_first.y : s_first.y - p.y;
    return dx > dy ? dx : dy;
}

static bool touch_same(lv_point_t a, lv_point_t b)
{
    return a.x == b.x && a.y == b.y;
}

/* The adapter coalesces interrupts. Sample it between strips while LVGL
 * is drawing, so a fast drag doesn't start halfway across the screen and
 * a fast swipe keeps its movement: the first point, the farthest from it
 * (a swipe that came back still went past the slop), and the last one.
 * No IRQ means this only checks a semaphore. Never dispatch UI events
 * inside a flush, or consume a second report before delivering the first:
 * a lift or a failed read ends the sampling, and the adapter's next read,
 * LVGL's, reports it. A lost press waiting for its lift is LVGL's to read. */
static void touch_between_strips(lv_event_t *event)
{
    if (s_dark || lv_indev_active() || s_muse_lcd_touch.gone || (s_pending ? s_sampled : s_pressed)) return;
    lv_indev_t *input = lv_event_get_user_data(event);
    lv_indev_data_t sample = {0};
    uint32_t seq = muse_link_prompt_seq();
    s_adapter_read(input, &sample);
    bool finger = sample.state == LV_INDEV_STATE_PRESSED;
    if (s_pending) {
        if (finger && !s_muse_lcd_touch.unsure && seq == s_first_seq) {
            s_last = sample.point;
            if (touch_reach(s_last) > touch_reach(s_far)) s_far = s_last;
        } else {
            s_sampled = true;
        }
        return;
    }
    if (!finger) return;
    s_first = s_far = s_last = sample.point;
    s_first_seq = seq;
    s_first_us = esp_timer_get_time();
    s_pending = true;
    s_sampled = false;
    lv_timer_ready(s_input_timer);
}

/* LVGL's read: a touch taken between strips first, its first point, then
 * the farthest and the last if it moved, each once (points only: every
 * lift is the adapter's, which keeps the last point it read), then the
 * adapter's reads. Each read first gives the UI's swipe tracker LVGL's
 * sample from the read before, as its timer can't inside one. A touch
 * taken under an earlier showing of the prompt is held out to its lift for
 * every reader, as a lost press (no finger, and no lift for pairing). One
 * not read within 100 ms is read afresh, as the adapter alone would. */
static void touch_read(lv_indev_t *input, lv_indev_data_t *data)
{
    if (lv_indev_active() != input) {
        s_adapter_read(input, data);
        return;
    }
    (void)muse_ui_touch_swiped();   /* the swipe tracker: LVGL's sample from the read before */
    bool held = s_pending || s_far_due || s_last_due;
    bool stale = held && s_first_seq != muse_link_prompt_seq();
    if (held && !stale && !s_dark && esp_timer_get_time() - s_first_us < 100000) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point = s_pending ? s_first : s_far_due ? s_far : s_last;
        data->continue_reading = true;  /* the next sample now */
        if (s_pending) {
            atomic_fetch_add(&s_early, 1);
            s_far_due = !touch_same(s_far, s_first);   /* none if it never moved (no last then either) */
            s_last_due = !touch_same(s_last, s_far);
        } else if (s_far_due) {
            s_far_due = false;
        } else {
            s_last_due = false;
        }
        s_pending = false;
    } else {
        s_pending = s_far_due = s_last_due = false;
        s_adapter_read(input, data);
        if (stale && data->state == LV_INDEV_STATE_PRESSED) {
            muse_input_touch_unread();
            muse_lcd_touch_lose();
            data->state = LV_INDEV_STATE_RELEASED;
        }
    }
    bool down = data->state == LV_INDEV_STATE_PRESSED;
    if (down && !s_pressed) {
        atomic_fetch_add(&s_downs, 1);
        if (s_touch_begin && !s_dark) s_touch_begin();
    }
    s_pressed = down;
}

static void touch_capture(lv_display_t *display, lv_indev_t *input, esp_lcd_touch_handle_t panel,
                          void (*begin)(void))
{
    if (!input || panel->config.int_gpio_num == GPIO_NUM_NC) return;
    s_adapter_read = lv_indev_get_read_cb(input);
    s_input_timer = lv_indev_get_read_timer(input);
    if (!s_adapter_read || !s_input_timer) return;
    s_touch_begin = begin;
    lv_indev_set_read_cb(input, touch_read);
    if (LV_DEF_REFR_PERIOD > 8) lv_timer_set_period(s_input_timer, 8);
    lv_display_add_event_cb(display, touch_between_strips, LV_EVENT_FLUSH_START, input);
}

static void touch_pause(bool sleep)
{
    s_dark = sleep;
    s_pending = s_far_due = s_last_due = false;
    if (s_input_timer && LV_DEF_REFR_PERIOD > 8) lv_timer_set_period(s_input_timer, sleep ? LV_DEF_REFR_PERIOD : 8);
}

static void touch_counters(void)
{
    printf(",\"touch_down\":%u,\"touch_early\":%u", atomic_load(&s_downs), atomic_load(&s_early));
}
