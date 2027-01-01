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

/* muse_amoled_touch.h on the panel's own read path: esp_lvgl_adapter 0.6.4's interrupt-mode read with the build's
 * fix (esp_lv_adapter_touch_read.c, which test_amoled_touch.py makes from tests/vectors/esp_lvgl_adapter and
 * cmake/esp_lvgl_adapter_fix.cmake), muse_lcd_touch_read as its custom read, and LVGL 9.6's read loop; then what
 * reads the samples: the UI's tap and swipe, pairing's order and the BLE touch sink (mg_ui.c). One case a run. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- ESP-IDF and FreeRTOS ---- */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FINISHED 0x10C
#define GPIO_NUM_NC (-1)
#define CONFIG_ESP_LCD_TOUCH_MAX_POINTS 5
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
typedef struct { bool given; } sem_t_;
typedef sem_t_ *SemaphoreHandle_t;
static BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t ticks)
{
    (void)ticks;
    bool given = s->given;
    s->given = false;
    return given ? pdTRUE : pdFALSE;
}
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }

/* ---- the panel: a finger on the glass, the interrupt each report raises, and its driver's reads (no IO frame to
 * judge: muse_lcd_touch_report.h goes by the read's result) ---- */
typedef struct esp_lcd_panel_io_t esp_lcd_panel_io_t;
typedef esp_lcd_panel_io_t *esp_lcd_panel_io_handle_t;
struct esp_lcd_panel_io_t {
    esp_err_t (*rx_param)(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size);
};
typedef struct { uint16_t x, y, strength; uint8_t track_id; } esp_lcd_touch_point_data_t;
typedef struct esp_lcd_touch_s { esp_lcd_panel_io_handle_t io; struct { int int_gpio_num; } config; } esp_lcd_touch_t;
typedef esp_lcd_touch_t *esp_lcd_touch_handle_t;
static esp_lcd_panel_io_t panel_io;
static esp_lcd_touch_t panel = { &panel_io, { 21 } };
static sem_t_ panel_irq;
static struct { bool down, failing; int x, y; } glass;
static int panel_reads;
static uint8_t taken;
static esp_lcd_touch_point_data_t taken_point;
static esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t tp)
{
    (void)tp;
    panel_reads++;
    if (glass.failing) return ESP_FAIL;
    taken = glass.down;
    taken_point = (esp_lcd_touch_point_data_t){ .x = (uint16_t)glass.x, .y = (uint16_t)glass.y };
    return ESP_OK;
}
static esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points, uint8_t *count,
                                        uint8_t max_count)
{
    (void)tp;
    (void)max_count;
    *count = taken;
    if (taken) points[0] = taken_point;
    taken = 0;   /* get_xy clears them once taken */
    return ESP_OK;
}
static void finger_at(int x, int y) { glass.down = true; glass.x = x; glass.y = y; panel_irq.given = true; }
static void lift(void) { glass.down = false; panel_irq.given = true; }

/* ---- LVGL 9.6 ---- */
typedef int32_t lv_coord_t;
typedef struct { lv_coord_t x, y; } lv_point_t;
typedef enum { LV_INDEV_STATE_RELEASED = 0, LV_INDEV_STATE_PRESSED } lv_indev_state_t;
typedef struct { lv_point_t point; lv_indev_state_t state; bool continue_reading; } lv_indev_data_t;
typedef struct lv_indev_t lv_indev_t;
typedef void (*lv_indev_read_cb_t)(lv_indev_t *indev, lv_indev_data_t *data);
typedef struct { uint32_t period; bool ready; } lv_timer_t;
typedef struct { int unused; } lv_display_t;
typedef struct { void *user_data; } lv_event_t;
typedef void (*lv_event_cb_t)(lv_event_t *e);
#define LV_DEF_REFR_PERIOD 15
#define LV_EVENT_FLUSH_START 7
struct lv_indev_t {
    lv_indev_read_cb_t read_cb;
    lv_timer_t timer;
    void *driver_data;
    bool wait_until_release;
    lv_point_t last_raw_point;
};
static lv_indev_t *indev_act;   /* the input device LVGL is reading now */
static lv_indev_t *lv_indev_active(void) { return indev_act; }
static void lv_indev_wait_release(lv_indev_t *indev) { indev->wait_until_release = true; }
static lv_indev_read_cb_t lv_indev_get_read_cb(lv_indev_t *indev) { return indev->read_cb; }
static void lv_indev_set_read_cb(lv_indev_t *indev, lv_indev_read_cb_t cb) { indev->read_cb = cb; }
static lv_timer_t *lv_indev_get_read_timer(lv_indev_t *indev) { return &indev->timer; }
static void *lv_indev_get_driver_data(lv_indev_t *indev) { return indev->driver_data; }
static void lv_timer_ready(lv_timer_t *t) { t->ready = true; }
static void lv_timer_set_period(lv_timer_t *t, uint32_t ms) { t->period = ms; }
static void *lv_event_get_user_data(lv_event_t *e) { return e->user_data; }
static lv_event_cb_t flush_start;
static void *flush_user;
static void lv_display_add_event_cb(lv_display_t *display, lv_event_cb_t cb, int code, void *user_data)
{
    if (display && code == LV_EVENT_FLUSH_START) {
        flush_start = cb;
        flush_user = user_data;
    }
}

/* ---- pairing's order (muse_press_order.h) ---- */
#include "muse_press_order.h"
static uint32_t showing;   /* the pairing prompt's showings */
uint32_t muse_link_prompt_seq(void) { return showing; }
static bool touch_unread, touch_failed;
static int lost_outside;   /* presses ended as lost outside LVGL's own read */
void muse_input_touch_unread(void) { touch_unread = true; }
void muse_input_touch_read_failed(bool failed) { touch_failed = failed; }
void muse_input_touch_mark_lost(void) { lost_outside++; }

bool muse_ui_touch_swiped(void);   /* the UI's swipe tracker, below */

#include "muse_lcd_touch_read.h"
#include "esp_lv_adapter_touch_read.c"
#include "muse_amoled_touch.h"
#include "muse_swipe.h"
#include "mg_ui.h"
#include "mgcommands.h"

static const char *running;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s: line %d: %s\n", running, __LINE__, #cond);      \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

/* ---- what reads the samples ---- */

/* The UI: LVGL ignores a press waiting for release until a read with no finger, which ends it with no click
 * (lv_indev.c); Confirm takes a tap that went down and lifted on its generous hit area (muse_ui.c's on_pair_ok), never
 * a swipe (muse_swipe.h). muse_ui.c's tracker takes LVGL's point at the touch-down, at the lift (its own point), on a
 * timer between LVGL's reads while it's down (swipe_tick: never inside one read, however many samples it has) and
 * whenever something asks (muse_ui_touch_swiped). */
static const lv_point_t CONFIRM = { 233, 330 };
#define CONFIRM_REACH 60
static bool on_confirm(lv_point_t p)
{
    return abs(p.x - CONFIRM.x) <= CONFIRM_REACH && abs(p.y - CONFIRM.y) <= CONFIRM_REACH;
}
static struct {
    bool down;
    lv_point_t start, at;
    muse_swipe_t swipe;
    int presses, confirms, swipes, lost;
} ui;
bool muse_ui_touch_swiped(void)
{
    if (ui.down) muse_swipe_sample(&ui.swipe, true, ui.at.x, ui.at.y);
    return ui.swipe.swiped;
}
static void ui_sample(lv_indev_t *indev, const lv_indev_data_t *d)
{
    bool pressed = d->state == LV_INDEV_STATE_PRESSED;
    if (indev->wait_until_release) {
        if (pressed) return;
        indev->wait_until_release = false;
        if (ui.down) {
            ui.down = false;
            ui.lost++;   /* PRESS_LOST: no click */
        }
        return;
    }
    if (pressed) {
        ui.at = d->point;
        if (!ui.down) {
            ui.down = true;
            ui.start = d->point;
            ui.presses++;
            ui.swipe.down = false;
            muse_swipe_sample(&ui.swipe, true, d->point.x, d->point.y);
        }
    } else if (ui.down) {
        ui.down = false;
        ui.at = d->point;
        muse_swipe_sample(&ui.swipe, true, d->point.x, d->point.y);
        muse_swipe_sample(&ui.swipe, false, 0, 0);
        if (ui.swipe.swiped) {
            ui.swipes++;
        } else if (on_confirm(ui.start) && on_confirm(d->point)) {
            ui.confirms++;
        }
    }
}

/* Pairing (muse_input_touch_sample): a sample after a failed read or muse_input_touch_unread counts for nothing; any
 * other with no finger is a lift. One with the finger still on the glass would let a press from before a prompt
 * confirm it. The BLE touch sink, on a shareable face: muse_touch.c's feed into mg_ble_touch's mg_touch_feed_held. */
static int lifts, lifts_on_glass;
static mg_touch_track_t ble;
static int ble_downs, ble_ups;
static mg_touch_event_t ble_last;
static lv_indev_read_cb_t board_read;   /* muse_touch_attach's: the board's read */
static void muse_touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    board_read(indev, data);
    bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    if (touch_unread || touch_failed) {
        touch_unread = false;
    } else if (!pressed) {
        lifts++;
        lifts_on_glass += glass.down;
    }
    mg_touch_event_t ev;
    if (mg_touch_feed_held(&ble, false, pressed, (uint16_t)data->point.x, (uint16_t)data->point.y,
                           (uint32_t)(now_us / 1000), &ev)) {
        ble_last = ev;
        ble_downs += ev.action == mg_touch_down;
        ble_ups += ev.action == mg_touch_up;
    }
}

static esp_lv_adapter_touch_ctx_t adapter;
static lv_indev_t indev;
static lv_display_t display;

/* The panel's input device as the boards make it: the adapter's read, the board's capture over it, then
 * muse_touch's. */
static void start(void)
{
    adapter.handle = &panel;
    adapter.scale.x = adapter.scale.y = 1.0f;
    adapter.cbs.custom_touch_read = muse_lcd_touch_read;
    adapter.with_irq = true;
    adapter.touch_sem = &panel_irq;
    adapter.last_state = LV_INDEV_STATE_RELEASED;
    indev.read_cb = lvgl_touch_read;
    indev.timer.period = LV_DEF_REFR_PERIOD;
    indev.driver_data = &adapter;
    (void)touch_counters;
    touch_capture(&display, &indev, &panel, NULL);
    board_read = indev.read_cb;
    indev.read_cb = muse_touch_read_cb;
}

/* LVGL's read of the panel (its read timer, or a showing's arming read): each read starts from the last point, and
 * LVGL reads again at once while the read asks to (continue_reading). */
static void lvgl_read(void)
{
    (void)muse_ui_touch_swiped();   /* the tracker's timer, before this read */
    indev.timer.ready = false;
    indev_act = &indev;
    bool more = true;
    for (int n = 0; more; n++) {
        CHECK(n < 8);
        lv_indev_data_t d = { .point = indev.last_raw_point };
        indev.read_cb(&indev, &d);
        more = d.continue_reading;
        indev.last_raw_point = d.point;
        ui_sample(&indev, &d);
    }
    indev_act = NULL;
}

/* A strip of a refresh on its way to the panel (LV_EVENT_FLUSH_START): LVGL's task, between its reads. */
static void strip(void)
{
    lv_event_t e = { flush_user };
    if (flush_start) flush_start(&e);
}

/* ---- cases ---- */

/* A swipe that starts on Confirm and lifts during the refresh it began in: LVGL gets it down where it went down, its
 * movement, and its lift where the finger left (the adapter keeps the last point it read), so it stays a swipe and
 * Confirm takes no tap. The BLE sink's lift is there too. */
static void swipe_lifts_during_the_refresh(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    CHECK(indev.timer.ready);   /* LVGL reads as soon as the refresh is out */
    finger_at(CONFIRM.x + 40, CONFIRM.y);   /* past the slop, still on the hit area */
    strip();
    lift();
    strip();
    strip();
    now_us += 20000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down);
    CHECK(ui.start.x == CONFIRM.x && ui.at.x == CONFIRM.x + 40);
    CHECK(ui.swipes == 1 && ui.confirms == 0);
    CHECK(ble_downs == 1 && ble_ups == 1 && ble_last.x == CONFIRM.x + 40);
    CHECK(lifts == 1 && lifts_on_glass == 0);
}

/* The same swipe lifting after the refresh's last strip, before LVGL's next read. */
static void swipe_lifts_before_the_next_read(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    finger_at(CONFIRM.x, CONFIRM.y - 45);
    strip();
    strip();
    lift();
    now_us += 10000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down);
    CHECK(ui.start.y == CONFIRM.y && ui.at.y == CONFIRM.y - 45);
    CHECK(ui.swipes == 1 && ui.confirms == 0);
    CHECK(ble_downs == 1 && ble_ups == 1 && ble_last.y == CONFIRM.y - 45);
    CHECK(lifts_on_glass == 0);
}

/* A swipe from Confirm that went past the slop and came back inside it before it lifted, all during one refresh:
 * LVGL gets its farthest point too, between its first and its last, and the UI's swipe tracker takes it, so it stays
 * a swipe (past the slop is for good: muse_swipe.h) and Confirm takes no tap. It lifts where the finger left. */
static void swipe_out_and_back(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    finger_at(CONFIRM.x + MUSE_SWIPE_SLOP_PX + 8, CONFIRM.y);   /* past the slop */
    strip();
    finger_at(CONFIRM.x + MUSE_SWIPE_SLOP_PX / 2, CONFIRM.y);   /* back inside it */
    strip();
    lift();
    strip();
    now_us += 20000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down);
    CHECK(ui.start.x == CONFIRM.x && ui.at.x == CONFIRM.x + MUSE_SWIPE_SLOP_PX / 2);
    CHECK(ui.swipes == 1 && ui.confirms == 0);
    CHECK(ble_downs == 1 && ble_ups == 1 && ble_last.x == CONFIRM.x + MUSE_SWIPE_SLOP_PX / 2);
    CHECK(lifts == 1 && lifts_on_glass == 0);
}

/* The same, up and back, lifting after the refresh's last strip, before LVGL's next read. */
static void swipe_up_and_back(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    finger_at(CONFIRM.x, CONFIRM.y - MUSE_SWIPE_SLOP_PX - 8);
    strip();
    finger_at(CONFIRM.x, CONFIRM.y - MUSE_SWIPE_SLOP_PX / 3);
    strip();
    lift();
    now_us += 10000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down);
    CHECK(ui.start.y == CONFIRM.y && ui.at.y == CONFIRM.y - MUSE_SWIPE_SLOP_PX / 3);
    CHECK(ui.swipes == 1 && ui.confirms == 0);
    CHECK(ble_downs == 1 && ble_ups == 1 && ble_last.y == CONFIRM.y - MUSE_SWIPE_SLOP_PX / 3);
    CHECK(lifts_on_glass == 0);
}

/* A tap on Confirm that wobbles inside the slop during one refresh still confirms. */
static void tap_that_wobbles(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    finger_at(CONFIRM.x + MUSE_SWIPE_SLOP_PX - 4, CONFIRM.y - MUSE_SWIPE_SLOP_PX / 2);
    strip();
    finger_at(CONFIRM.x + MUSE_SWIPE_SLOP_PX / 4, CONFIRM.y);
    strip();
    lift();
    strip();
    now_us += 10000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down && ui.confirms == 1 && ui.swipes == 0);
    CHECK(ble_downs == 1 && ble_ups == 1);
    CHECK(lifts == 1 && lifts_on_glass == 0);
}

/* A tap on Confirm inside one refresh is delivered, down then up, and confirms. */
static void tap_inside_one_refresh(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    lift();
    strip();
    now_us += 10000;
    lvgl_read();
    CHECK(ui.presses == 1 && !ui.down && ui.confirms == 1 && ui.swipes == 0);
    CHECK(ble_downs == 1 && ble_ups == 1);
    CHECK(lifts == 1 && lifts_on_glass == 0);
}

/* A fast drag starts where it went down, not halfway across the screen, and goes on from the adapter's reads. */
static void drag_starts_where_it_went_down(void)
{
    start();
    finger_at(70, 220);
    strip();
    finger_at(155, 220);
    strip();
    now_us += 10000;
    lvgl_read();
    CHECK(ui.presses == 1 && ui.down && ui.start.x == 70 && ui.at.x == 155);
    finger_at(190, 220);
    now_us += 8000;
    lvgl_read();
    CHECK(ui.at.x == 190);
    lift();
    now_us += 8000;
    lvgl_read();
    CHECK(!ui.down && ui.at.x == 190 && ui.swipes == 1);
    CHECK(ble_downs == 1 && ble_ups == 1);
}

/* A finger down before the pairing prompt went on show is held out until it lifts, for every reader: no press for
 * LVGL, none for the BLE sink, and no lift for pairing while it's still on the glass. Its real lift counts; the
 * next tap confirms. While it waits for its lift nothing reads the panel between strips. */
static void finger_from_before_the_prompt(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    showing++;   /* the prompt goes on show: its arming read is LVGL's */
    lvgl_read();
    CHECK(ui.presses == 0);
    CHECK(ble_downs == 0);
    CHECK(lifts_on_glass == 0);
    int reads = panel_reads;
    strip();
    strip();
    CHECK(panel_reads == reads);
    for (int i = 1; i <= 3; i++) {
        finger_at(CONFIRM.x + i, CONFIRM.y);
        now_us += 8000;
        lvgl_read();
    }
    CHECK(ui.presses == 0 && ble_downs == 0 && lifts == 0 && lifts_on_glass == 0);
    lift();
    now_us += 8000;
    lvgl_read();
    CHECK(lifts == 1 && lifts_on_glass == 0 && ble_ups == 0);
    finger_at(CONFIRM.x, CONFIRM.y);
    now_us += 8000;
    lvgl_read();
    lift();
    now_us += 8000;
    lvgl_read();
    CHECK(ui.presses == 1 && ui.confirms == 1);
    CHECK(ble_downs == 1 && ble_ups == 1);
    CHECK(lifts_on_glass == 0 && lost_outside == 0);
}

/* A touch taken between strips that LVGL reads only 100 ms or more later, the finger still down: read afresh, as
 * the adapter alone would (a press, late, where the finger is now), and the same press for every reader. */
static void late_press_still_held(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    now_us += 150000;   /* a refresh, or a hold of LVGL, that long */
    finger_at(CONFIRM.x + 3, CONFIRM.y);
    lvgl_read();
    CHECK(!indev.wait_until_release);
    CHECK(ui.presses == 1 && ui.down && ui.start.x == CONFIRM.x + 3);
    CHECK(ble_downs == 1 && ble_ups == 0);
    lift();
    now_us += 8000;
    lvgl_read();
    CHECK(!ui.down && ui.confirms == 1);
    CHECK(ble_downs == 1 && ble_ups == 1);
    CHECK(lifts == 1 && lifts_on_glass == 0);
}

/* A tap taken between strips and already lifted when LVGL reads 100 ms later is gone, as without the capture. */
static void late_tap_already_lifted(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    lift();
    now_us += 100000;
    lvgl_read();
    CHECK(ui.presses == 0 && ble_downs == 0 && ble_ups == 0);
    CHECK(lifts_on_glass == 0);
}

/* Reads that fail after the touch was taken are no lift: the finger lifts unread, the press ends as lost inside
 * LVGL's read (no tap), pairing takes no lift, and the BLE sink's touch still ends. */
static void failed_reads_are_no_lift(void)
{
    start();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    glass.failing = true;
    strip();
    strip();
    strip();   /* never three failed reads outside LVGL's: a press ends as lost inside it (no click) */
    lift();
    for (int i = 0; i < 4; i++) {
        now_us += 8000;
        lvgl_read();
    }
    CHECK(ui.presses == 1 && !ui.down && ui.lost == 1 && ui.confirms == 0);
    CHECK(lifts == 0 && lost_outside == 0);
    CHECK(ble_downs == 1 && ble_ups == 1);
}

/* A read outside LVGL's own (the input task's while LVGL is paused for a call's video) is the adapter's: the finger
 * where it is now, nothing replayed, nothing waiting for release. */
static void read_outside_lvgl(void)
{
    start();
    finger_at(70, 220);
    strip();
    finger_at(90, 220);
    lv_indev_data_t d = { .point = { 0, 0 } };
    indev.read_cb(&indev, &d);
    CHECK(d.state == LV_INDEV_STATE_PRESSED && d.point.x == 90 && !d.continue_reading);
    CHECK(!indev.wait_until_release);
}

/* The screen going off drops a touch not yet delivered, and nothing is taken while it's off. */
static void sleep_drops_a_pending_touch(void)
{
    start();
    CHECK(indev.timer.period == 8);
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    touch_pause(true);
    CHECK(indev.timer.period == LV_DEF_REFR_PERIOD);
    lift();
    strip();
    finger_at(CONFIRM.x, CONFIRM.y);
    strip();
    lift();
    touch_pause(false);
    CHECK(indev.timer.period == 8);
    lvgl_read();
    CHECK(ui.presses == 0 && ble_downs == 0);
}

/* A panel with no interrupt line keeps the adapter's read alone. */
static void no_interrupt_line(void)
{
    panel.config.int_gpio_num = GPIO_NUM_NC;
    start();
    CHECK(board_read == lvgl_touch_read && !flush_start && indev.timer.period == LV_DEF_REFR_PERIOD);
}

static const struct {
    const char *name;
    void (*run)(void);
} CASES[] = {
    { "swipe_lifts_during_the_refresh", swipe_lifts_during_the_refresh },
    { "swipe_lifts_before_the_next_read", swipe_lifts_before_the_next_read },
    { "swipe_out_and_back", swipe_out_and_back },
    { "swipe_up_and_back", swipe_up_and_back },
    { "tap_that_wobbles", tap_that_wobbles },
    { "tap_inside_one_refresh", tap_inside_one_refresh },
    { "drag_starts_where_it_went_down", drag_starts_where_it_went_down },
    { "finger_from_before_the_prompt", finger_from_before_the_prompt },
    { "late_press_still_held", late_press_still_held },
    { "late_tap_already_lifted", late_tap_already_lifted },
    { "failed_reads_are_no_lift", failed_reads_are_no_lift },
    { "read_outside_lvgl", read_outside_lvgl },
    { "sleep_drops_a_pending_touch", sleep_drops_a_pending_touch },
    { "no_interrupt_line", no_interrupt_line },
};

int main(int argc, char **argv)
{
    for (size_t i = 0; argc == 2 && i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        if (!strcmp(argv[1], CASES[i].name)) {
            running = CASES[i].name;
            CASES[i].run();
            printf("PASS %s\n", running);
            return 0;
        }
    }
    fprintf(stderr, "usage: %s CASE\n", argv[0]);
    return 2;
}
