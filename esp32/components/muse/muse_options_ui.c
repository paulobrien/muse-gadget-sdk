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

#include "muse_theme_lvgl.h"
#include "muse_options_ui.h"
#include "muse_options.h"
#include "muse_state.h"
#include <stdint.h>
#include <math.h>

static lv_obj_t *s_overlay, *s_panel, *s_open, *s_count;
static const lv_font_t *s_font;
static muse_options_t *s_view;
static uint32_t s_seen_generation, s_seen_revision;
static bool s_expanded;
static lv_point_t s_press_point;
static bool s_dragged;
static volatile bool s_shown;   /* read by the boards' touch-hold detectors */

bool muse_options_ui_open(void)
{
    return s_shown;
}

static void open_options(lv_event_t *e)
{
    (void)e;
    s_expanded = true;
    muse_state_poke();
}

uint32_t muse_options_ui_generation(void)
{
    return s_shown && s_expanded ? s_seen_generation : 0;
}

void muse_options_ui_back(uint32_t generation)
{
    if (!generation || generation != muse_options_ui_generation()) return;
    s_dragged = true;
    s_expanded = false;
    muse_state_poke();
    muse_state_nudge();
}

static void back_clicked(lv_event_t *e)
{
    (void)e;
    muse_options_ui_back(muse_options_ui_generation());
}

static void outside_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_overlay) back_clicked(e);
}

static void select_option(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING && code != LV_EVENT_CLICKED) return;
    lv_indev_t *input = lv_event_get_indev(e);
    if (code == LV_EVENT_PRESSED) {
        s_dragged = false;
        if (input) lv_indev_get_point(input, &s_press_point);
        return;
    }
    if (code == LV_EVENT_PRESSING && input) {
        lv_point_t point;
        lv_indev_get_point(input, &point);
        int dx = point.x - s_press_point.x, dy = point.y - s_press_point.y;
        if (dx * dx + dy * dy > 100) s_dragged = true;
        return;
    }
    /* A list that fits has no scroll object to consume a drag. Still require
     * a stationary tap, rather than selecting its row on release. */
    if (code != LV_EVENT_CLICKED || s_dragged || !muse_options_ui_generation()) return;
    int index = (int)(intptr_t)lv_event_get_user_data(e);
    if (muse_options_request(s_view->generation, index)) s_expanded = false;
    muse_state_poke();
    muse_state_nudge();
}

/* Use the same surface and accent keys as Settings so the palette can
 * change in place, including while a question is on screen. */
static void style_button(lv_obj_t *button, bool selected)
{
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    muse_theme_set_style_bg_color(button, lv_color_hex(selected ? 0x51329a : 0x2e2552), 0);
    muse_theme_set_style_bg_color(button, lv_color_hex(0x51329a), LV_STATE_PRESSED);
}

static lv_obj_t *label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_width(obj, lv_pct(100));
    lv_label_set_long_mode(obj, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(obj, s_font, 0);
    muse_theme_set_style_text_color(obj, lv_color_hex(0xf2efff), 0);
    return obj;
}

void muse_options_ui_start(int width, int height, bool round, const lv_font_t *font)
{
    s_view = lv_malloc_zeroed(sizeof(*s_view));
    if (!s_view) return;
    s_font = font;
    s_open = lv_button_create(lv_layer_top());
    lv_obj_set_size(s_open, LV_SIZE_CONTENT, 36);
    lv_obj_align(s_open, LV_ALIGN_TOP_MID, 0, height > 300 ? 54 : 22);
    lv_obj_add_event_cb(s_open, open_options, LV_EVENT_CLICKED, NULL);
    style_button(s_open, false);
    lv_obj_set_style_pad_ver(s_open, 0, 0);
    /* A percent-width child in a content-width button creates a sizing cycle
     * and collapses the control to a small blank square on the device. */
    lv_obj_t *open_label = label(s_open, "Options");
    lv_obj_set_width(open_label, LV_SIZE_CONTENT);
    lv_obj_center(open_label);
    lv_obj_add_flag(s_open, LV_OBJ_FLAG_HIDDEN);

    /* A separate top-layer object owns touches; its gestures never bubble to
     * the face's volume, avatar, microphone or tile handlers. Sleep is above it. */
    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, lv_pct(100), lv_pct(100));
    muse_theme_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_overlay, outside_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_t *card = lv_obj_create(s_overlay);
    int panel_w = width * 78 / 100, panel_h = height * 72 / 100;
    if (round) {
        /* Every corner, including the scrollbar, must fit within the circle.
         * Rounded card corners alone do not make a wide rectangle fit. Leave
         * ten pixels for the bezel, antialiasing and integer centering. */
        int diameter = (width < height ? width : height) - 20;
        float diagonal = hypotf((float)panel_w, (float)panel_h);
        if (diagonal > diameter) {
            panel_w = (int)(panel_w * diameter / diagonal);
            panel_h = (int)(panel_h * diameter / diagonal);
        }
    }
    lv_obj_set_size(card, panel_w, panel_h);
    lv_obj_center(card);
    muse_theme_set_style_bg_color(card, lv_color_hex(0x1a1530), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    muse_theme_set_style_border_color(card, lv_color_hex(0xa77dff), 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_outline_width(card, 0, 0);
    lv_obj_set_style_clip_corner(card, true, 0);
    s_panel = card;
    if (panel_w >= 250 && panel_h >= 200) {
        /* The choices can be below the fold. Keep their count and Back
         * visible while only the question and answers scroll. */
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_t *back = lv_button_create(card);
        lv_obj_set_size(back, 104, 44);
        lv_obj_align(back, LV_ALIGN_TOP_LEFT, 6, 6);
        lv_obj_set_style_pad_all(back, 0, 0);
        style_button(back, false);
        lv_obj_t *caption = label(back, LV_SYMBOL_LEFT " Back");
        lv_obj_set_width(caption, LV_SIZE_CONTENT);
        lv_obj_center(caption);
        lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);

        s_count = label(card, "");
        muse_theme_set_style_text_color(s_count, lv_color_hex(0xa77dff), 0);
        lv_obj_set_width(s_count, LV_SIZE_CONTENT);
        lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -14, (56 - lv_font_get_line_height(font)) / 2);
        s_panel = lv_obj_create(card);
        lv_obj_remove_style_all(s_panel);
        lv_obj_set_size(s_panel, lv_pct(100), panel_h - 58);
        lv_obj_align(s_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_pad_row(s_panel, 10, 0);
    }
    lv_obj_set_style_pad_all(s_panel, 12, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_panel, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_panel, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_remove_flag(s_panel, LV_OBJ_FLAG_SCROLL_CHAIN_VER | LV_OBJ_FLAG_GESTURE_BUBBLE);
}

void muse_options_ui_tick(bool available)
{
    if (!s_overlay) return;
    bool have = muse_options_snapshot(s_view);
    if (have && s_view->generation != s_seen_generation) {
        s_seen_generation = s_view->generation;
        s_expanded = s_view->status == MUSE_OPTIONS_READY;
    }
    if (!have) s_expanded = false;
    if (s_view->revision != s_seen_revision) {
        s_seen_revision = s_view->revision;
        lv_obj_clean(s_panel);
        if (have) {
            if (s_count) lv_label_set_text_fmt(s_count, "%d %s", s_view->count, s_view->count == 1 ? "choice" : "choices");
            lv_obj_t *question = label(s_panel, s_view->question[0] ? s_view->question : "Choose an option");
            lv_obj_set_style_text_line_space(question, 4, 0);
            for (int i = 0; i < s_view->count; ++i) {
                lv_obj_t *button = lv_button_create(s_panel);
                lv_obj_set_width(button, lv_pct(100));
                lv_obj_set_height(button, LV_SIZE_CONTENT);
                lv_obj_set_style_min_height(button, 44, 0);
                style_button(button, i == s_view->selected);
                label(button, s_view->labels[i]);
                lv_obj_add_event_cb(button, select_option, LV_EVENT_ALL, (void *)(intptr_t)i);
                if (s_view->status != MUSE_OPTIONS_READY) lv_obj_add_state(button, LV_STATE_DISABLED);
            }
            const char *status = s_view->detail;
            if (!status[0]) {
                status = s_view->status == MUSE_OPTIONS_SELECTED ? "Answer selected"
                         : s_view->status == MUSE_OPTIONS_QUEUED || s_view->status == MUSE_OPTIONS_SENDING ? "Sending answer..."
                         : s_view->status == MUSE_OPTIONS_READY ? "" : "Continue in the Muse app";
            }
            if (status[0]) label(s_panel, status);
            lv_obj_scroll_to_y(s_panel, 0, LV_ANIM_OFF);
        }
    }
    bool unanswered = have && s_view->status == MUSE_OPTIONS_READY;
    if (!unanswered) s_expanded = false;
    lv_obj_set_flag(s_open, LV_OBJ_FLAG_HIDDEN, !unanswered || !available || s_expanded);
    s_shown = have && available && s_expanded;
    lv_obj_set_flag(s_overlay, LV_OBJ_FLAG_HIDDEN, !s_shown);
}
