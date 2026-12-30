// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdatomic.h>
#include <stdio.h>
#include "esp_timer.h"
#include "muse_press_order.h"

/* One adapter per board, accessed on the LVGL task. Only install on
 * IRQ-driven panels. The board retains control of its power registers. */
static lv_timer_t *s_input_timer;
static void (*s_touch_begin)(void);
static bool s_dark;
static atomic_uint s_early, s_downs;
static lv_indev_read_cb_t s_adapter_read;
static bool s_pressed, s_pending;
static lv_point_t s_first;
static uint32_t s_first_seq;
static int64_t s_first_us;

/* The adapter coalesces interrupts. Sample it between strips while LVGL
 * is drawing, so a fast drag doesn't start halfway across the screen.
 * No IRQ means this only checks a semaphore. Never dispatch UI events
 * inside a flush, or consume a second report before delivering the first. */
static void touch_between_strips(lv_event_t *event)
{
    if (s_dark || s_pressed || s_pending || lv_indev_active()) return;
    lv_indev_t *input = lv_event_get_user_data(event);
    lv_indev_data_t sample = {0};
    uint32_t seq = muse_link_prompt_seq();
    s_adapter_read(input, &sample);
    if (sample.state != LV_INDEV_STATE_PRESSED) return;
    s_first = sample.point;
    s_first_seq = seq;
    s_first_us = esp_timer_get_time();
    s_pending = true;
    lv_timer_ready(lv_indev_get_read_timer(input));
}

static void touch_read(lv_indev_t *input, lv_indev_data_t *data)
{
    bool pending = s_pending;
    s_pending = false;
    if (pending && !s_dark && s_first_seq == muse_link_prompt_seq() &&
        esp_timer_get_time() - s_first_us < 100000) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point = s_first;
        data->continue_reading = true;  /* consume the latest move or lift now */
        atomic_fetch_add(&s_early, 1);
    } else {
        s_adapter_read(input, data);
        if (pending && data->state == LV_INDEV_STATE_PRESSED) lv_indev_wait_release(input);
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
    lv_timer_set_period(s_input_timer, 8);
    lv_display_add_event_cb(display, touch_between_strips, LV_EVENT_FLUSH_START, input);
}

static void touch_pause(bool sleep)
{
    s_dark = sleep;
    s_pending = false;
    if (s_input_timer) lv_timer_set_period(s_input_timer, sleep ? LV_DEF_REFR_PERIOD : 8);
}

static void touch_counters(void)
{
    printf(",\"touch_down\":%u,\"touch_early\":%u", atomic_load(&s_downs), atomic_load(&s_early));
}
