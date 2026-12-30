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

/*
 * Waveshare ESP32-S3-Touch-AMOLED-1.8: ESP32-S3R8 with 16 MB flash, 368x448
 * AMOLED with touch (SH8601 and FT3168, or CO5300 and CST820 on the V2; the
 * BSP detects which), one ES8311 for speaker and mic, AXP2101 PMU, TCA9554 IO
 * expander. BOOT (GPIO0) talks; PWR (on the PMU) is the power button, which
 * also turns the board back on.
 *
 * Pins are the BSP's (waveshare/esp32_s3_touch_amoled_1_8). The expander's
 * part comes from Waveshare's examples (waveshareteam/ESP32-S3-Touch-AMOLED-1.8,
 * examples/arduino/examples/02_Drawing_board) and xiaozhi-esp32's board
 * (main/boards/waveshare/esp32-s3-touch-amoled-1.8): EXIO0-2 are the panel and
 * touch reset and power lines, pulsed low at start.
 */
#include "bsp/esp-bsp.h"    /* first: the BSP's display.h doesn't include esp_err.h itself */
#include "bsp/display.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdatomic.h>
#include <stdio.h>
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_REALTIME_VOICE
#include "esp_codec_dev_defaults.h"
#include "muse_amoled_i2s.h"
#endif
#include "muse_board.h"
#include "muse_lcd_touch_read.h"
#include "muse_lvgl_hold.h"   /* every pause bounded (muse_lvgl_hold.h) */
#include "muse_lcd_bands.h"
#include "muse_mem.h"
#include "muse_pmu.h"
#include "muse_press_order.h"
#if CONFIG_MUSE_MOTION_GESTURES
#include "qmi8658_motion.h"
#include "s3_18_motion.h"

static esp_err_t motion_enable(bool enable)
{
    return muse_qmi8658_enable(bsp_i2c_get_handle(), enable);
}

static esp_err_t motion_read(muse_motion_sample_t *out)
{
    esp_err_t err = muse_qmi8658_read(out);
    if (err == ESP_OK) *out = muse_s3_18_axes(*out);
    return err;
}
#endif

static const char *TAG = "board";

#define BOOT_GPIO GPIO_NUM_0
#define PMU_KEY_EVERY 2         /* poll the PMU over I2C every 20 ms while awake */
#define PMU_REST_MS 200         /* longest wait for a latched power-key event */
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_ENHANCED_UI
/* Bound the time a single LVGL band owns the bus and keep room for
 * the current avatar pack when the panel shadow and wake engine coexist. */
#if CONFIG_MUSE_UI_THEME && CONFIG_MUSE_OUTFIT_COLORS && CONFIG_MUSE_LONG_NOTES && \
    CONFIG_MUSE_SCREEN_ROTATION && CONFIG_MUSE_MOTION_GESTURES
#include "muse_slide_rows.h"
/* Seven full-width strips. Keep the internal DMA buffers unchanged. */
#define DRAW_BUF_LINES SLIDE_H
_Static_assert(BSP_LCD_H_RES == SLIDE_W && BSP_LCD_V_RES == SLIDE_SCREEN_H, "1.8 slide geometry");
#else
#define DRAW_BUF_LINES 32
#endif
#else
#define DRAW_BUF_LINES 112
#endif
#if CONFIG_MUSE_WAKEWORD_ENABLE && CONFIG_MUSE_LONG_NOTES
/* Four full rows per DMA buffer still fit the video converter's row group.
 * DMA buffers are independent of the PSRAM band height. */
#define LCD_CHUNK_BYTES (BSP_LCD_H_RES * 4 * 2)
#else
#define LCD_CHUNK_BYTES (BSP_LCD_H_RES * 8 * 2)
#endif
#define EXIO_RESET (IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1 | IO_EXPANDER_PIN_NUM_2)

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static muse_gpio_button_t s_boot;

/* Only the V2 has the CST820. Its DisAutoSleep byte is volatile. Save
 * the controller's own setting and give it back before display standby.
 * If it already went to sleep, retry on the next successful touch report. */
#define CST820_DIS_AUTO_SLEEP 0xfe
static bool s_cst, s_retry;
static atomic_bool s_restore;
static atomic_uint s_fast;
static void touch_speed(bool awake)
{
    if (!s_cst) return;
    s_retry = false;
    if (awake) {
        uint8_t original = 0xff;
        if (esp_lcd_panel_io_rx_param(s_tp->io, CST820_DIS_AUTO_SLEEP, &original, 1) != ESP_OK) {
            s_retry = true;
            return;
        }
        if (original != 0) {
            atomic_store(&s_fast, original == 1);
            return;
        }
        s_restore = true;
    } else if (!s_restore) {
        return;
    }
    uint8_t value = awake, check = 0xff;
    for (int i = 0; i < 2; ++i) {
        if (esp_lcd_panel_io_tx_param(s_tp->io, CST820_DIS_AUTO_SLEEP, &value, 1) == ESP_OK &&
            esp_lcd_panel_io_rx_param(s_tp->io, CST820_DIS_AUTO_SLEEP, &check, 1) == ESP_OK && check == value) {
            s_restore = awake;
            atomic_store(&s_fast, awake);
            return;
        }
    }
    ESP_LOGW(TAG, "Touch sleep setting unconfirmed");
}

static void retry_touch_speed(void)
{
    if (s_retry) touch_speed(true);
}

#include "muse_amoled_touch.h"

void muse_amoled_touch_status(void)
{
    printf(",\"cst\":%u,\"fast_touch\":%u,\"touch_override\":%u",
           (unsigned)s_cst, atomic_load(&s_fast), (unsigned)atomic_load(&s_restore));
    touch_counters();
}

/* The expander's pins are inputs after power-on, which leaves the panel and
 * touch out of reset, but a restart of the ESP32 alone doesn't reset them. */
static esp_err_t reset_panel_and_touch(void)
{
    esp_io_expander_handle_t exio = bsp_io_expander_init();
    ESP_RETURN_ON_FALSE(exio, ESP_FAIL, TAG, "io expander");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_dir(exio, EXIO_RESET, IO_EXPANDER_OUTPUT), TAG, "exio dir");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_level(exio, EXIO_RESET, 0), TAG, "exio low");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(esp_io_expander_set_level(exio, EXIO_RESET, 1), TAG, "exio high");
    vTaskDelay(pdMS_TO_TICKS(300));   /* the touch controller answers I2C again */
    return ESP_OK;
}

/* V2 only. The vendor identifies CST820 at 0x15 (V1 FT3168 at 0x38).
 * Verify touch, the ES8311 and the QMI8658 before and after trimming.
 * No periodic probing or changes to charging, RTCLDO or DCDC5. */
static bool v2_peripherals_ready(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    return i2c_master_probe(bus, 0x15, 50) == ESP_OK &&
           i2c_master_probe(bus, 0x18, 50) == ESP_OK &&
           i2c_master_probe(bus, 0x6b, 50) == ESP_OK;
}

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, BOOT_GPIO), TAG, "boot button");
    ESP_RETURN_ON_ERROR(reset_panel_and_touch(), TAG, "panel reset");
    if (muse_pmu_init(bsp_i2c_get_handle(), true) != ESP_OK) {
        ESP_LOGW(TAG, "no PMU: PWR button and battery unavailable");
        return ESP_OK;
    }
    /* DCDC1 feeds VCC3V3 and ALDO1 feeds A3V3. Leave the shared
     * VSYS/DCDC5 switch node as found. The other outputs have no loads
     * on the published schematic. Fail open on unidentified hardware. */
    esp_err_t rails = muse_pmu_keep_rails_checked(0x11, 0x01, v2_peripherals_ready);
    if (rails == ESP_OK) ESP_LOGI(TAG, "1.8 V2 rail check passed");
    else ESP_LOGW(TAG, "1.8 V2 rail trim skipped or failed (%s)", esp_err_to_name(rails));
    (void)muse_pmu_poll_key();   /* the press that turned the board on may still be latched */
    return ESP_OK;
}

/* The SH8601 and CO5300 need even-aligned update windows. */
static void round_area(lv_event_t *e)
{
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

/*
 * bsp_display_start(), less its draw buffers and esp_lvgl_port: the BSP draws
 * from one 74 KB internal buffer, which Wi-Fi and BLE can't spare. The bands
 * are drawn in PSRAM and go out through two fixed 6 KB internal buffers
 * instead, as on the 1.75C.
 */
static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }

    esp_lcd_panel_handle_t panel;
    const bsp_display_config_t panel_cfg = {
        .max_transfer_sz = LCD_CHUNK_BYTES,
    };
    if (bsp_display_new(&panel_cfg, &panel, &s_io) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }
    lv_display_add_event_cb(disp, round_area, LV_EVENT_INVALIDATE_AREA, NULL);

    /* Finds which touch controller is fitted, and sets the panel's column
     * offset to match: the V2's CO5300 starts 16 columns in. */
    if (bsp_touch_new(NULL, &s_tp) != ESP_OK) {
        return NULL;
    }
    s_cst = i2c_master_probe(bsp_i2c_get_handle(), 0x15, 50) == ESP_OK;
    touch_speed(true);
#if CONFIG_MUSE_ENHANCED_UI && CONFIG_MUSE_SCREEN_ROTATION
    /* Match the BSP's CST816S/CST820 selection. Direct QSPI windows
     * bypass esp_lcd_panel_set_gap. Keep the normal panel driver on
     * FT3168 (V1) or when we cannot confirm V2. */
    if (s_cst)
        muse_lcd_bands_set_gap(16, 0);
#endif
    esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_cfg.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    *touch = esp_lv_adapter_register_touch(&tp_cfg);
    if (s_cst) touch_capture(disp, *touch, s_tp, retry_touch_speed);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void send_brightness(void *level)
{
    /* "Write display brightness" (0x51), as the BSP sends it. */
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), level, 1);
}

static void set_brightness(int pct)
{
    uint8_t level = (uint8_t)(pct * 255 / 100);
    muse_lcd_bands_run(send_brightness, &level);
}

static void send_sleep(void *sleep)
{
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | ((*(bool *)sleep ? 0x10 : 0x11) << 8), NULL, 0);
}

/* Plain SLPIN/SLPOUT over the QSPI command path. */
static void panel_sleep(bool sleep)
{
    touch_pause(sleep);
    touch_speed(!sleep);
    muse_lcd_bands_run(send_sleep, &sleep);
    vTaskDelay(pdMS_TO_TICKS(120));   /* settle before the next command */
}

/* On battery LVGL stops once panel_sleep has restored touch standby. */
static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);
    } else {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_REALTIME_VOICE
/* The 1.8 BSP hides its channel handles. Mirror its two ES8311 handles
 * on our own data interface, retaining the left mic slot and PA settings. */
static esp_codec_dev_handle_t make_es8311(const audio_codec_data_if_t *data, bool input)
{
    audio_codec_i2c_cfg_t bus = {
        .port = BSP_I2C_NUM, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bsp_i2c_get_handle(),
    };
    es8311_codec_cfg_t cfg = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&bus),
        .gpio_if = audio_codec_new_gpio(),
        .codec_mode = input ? ESP_CODEC_DEV_WORK_MODE_BOTH : ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BSP_POWER_AMP_IO,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    if (!cfg.ctrl_if || !cfg.gpio_if) return NULL;
    esp_codec_dev_cfg_t dev = {
        .dev_type = input ? ESP_CODEC_DEV_TYPE_IN : ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = es8311_codec_new(&cfg),
        .data_if = data,
    };
    return dev.codec_if ? esp_codec_dev_new(&dev) : NULL;
}
#endif

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_REALTIME_VOICE
    i2s_chan_handle_t tx, rx;
    ESP_RETURN_ON_ERROR(muse_amoled_i2s(&tx, &rx), TAG, "duplex audio");
    muse_audio_attach_tx(tx);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");
    audio_codec_i2s_cfg_t cfg = { .port = CONFIG_BSP_I2S_NUM, .tx_handle = tx, .rx_handle = rx };
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&cfg);
    ESP_RETURN_ON_FALSE(data, ESP_FAIL, TAG, "i2s interface");
    *spk = make_es8311(data, false);
    *mic = make_es8311(data, true);
#else
    /* Set up I2S the way muse_audio opens it, instead of the BSP's mono 22 kHz default. */
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
        },
    };
    ESP_RETURN_ON_ERROR(bsp_audio_init(&std_cfg), TAG, "i2s");
    *spk = bsp_audio_codec_speaker_init();
    *mic = bsp_audio_codec_microphone_init();
#endif
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

/* Only the input task calls poll_buttons and wait_buttons. BOOT can
 * interrupt light sleep. The PMU latches PWR edges until we read them. */
static unsigned pmu_tick;

static unsigned poll_buttons(void)
{
    unsigned ev = muse_input_press_seen_for(muse_gpio_button_poll(&s_boot));   /* each key's press its own */
    if (muse_pmu_key_due(&pmu_tick, PMU_KEY_EVERY)) {
        unsigned key = muse_pmu_poll_key();
        ev |= muse_input_press_seen_for((key & MUSE_PMU_KEY_PRESS ? MUSE_BTN_AUX_PRESS : 0) |
                                        (key & MUSE_PMU_KEY_RELEASE ? MUSE_BTN_AUX_RELEASE : 0));
    }
    return ev;
}

static void wait_buttons(int timeout_ms)
{
    int wait_ms = timeout_ms < PMU_REST_MS ? timeout_ms : PMU_REST_MS;
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_boot }, 1, wait_ms);
    pmu_tick = 0;   /* read PWR on every return, including an early BOOT wake */
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-Touch-AMOLED-1.8",
    .width = BSP_LCD_H_RES,
    .height = BSP_LCD_V_RES,
    .round = false,
    .corner_px = 56,   /* allow for the curved cover glass on the 368 x 448 panel */
    .touch = true,
    .diagonal_in = 1.8f,
    .talk_button = "boot",
    .aux_button = "pwr",
    /* Both buttons are on the right edge, placed as on the C6 board. */
    .talk_hint = { LV_ALIGN_RIGHT_MID, -14, -122 },
    .aux_hint = { LV_ALIGN_RIGHT_MID, -14, 122 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .panel_writes = muse_lcd_bands_writes,
    .panel_stack_free = muse_lcd_bands_stack_free,
    .audio_init = audio_init,
#if CONFIG_MUSE_S3_CONVERSATION && CONFIG_MUSE_REALTIME_VOICE
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .i2s_ready_at_init = true,
#endif
    .mic_slot = 0,              /* one mic, on the left slot */
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = muse_pmu_read_power,
    .charged = MUSE_CHARGED_DONE,   /* AXP2101 termination, independent of gauge percentage */
#if CONFIG_MUSE_MOTION_GESTURES
    .motion_enable = motion_enable,
    .motion_read = motion_read,
#endif
    .power_off = muse_pmu_power_off,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
