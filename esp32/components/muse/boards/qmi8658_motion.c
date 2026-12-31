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

/* Register programming checked against Waveshare's 1.75C SensorLib examples:
 * https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75C
 * 0x6b, WHO_AM_I=5, little-endian auto increment, +/-2 g, low-power 21 Hz.
 * Only the input task owns this device. Reuse the BSP's shared bus. */
#include "sdkconfig.h"
#include "qmi8658_motion.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
#include "muse_state.h"
#include "esp_check.h"
static bool s_fast;
#endif
static i2c_master_dev_handle_t s_dev;

static esp_err_t read_regs(uint8_t reg, uint8_t *data, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, data, n, 20);
}

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    uint8_t data[] = { reg, value };
    return i2c_master_transmit(s_dev, data, sizeof(data), 20);
}

esp_err_t muse_qmi8658_enable(i2c_master_bus_handle_t bus, bool enable)
{
    if (!s_dev) {
        if (!enable) return ESP_OK;
        const i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x6b, .scl_speed_hz = 400000,
        };
        esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
        if (err != ESP_OK) return err;
    }
    if (!enable) return write_reg(0x08, 0);   /* gyro and accelerometer off */
    uint8_t id;
    esp_err_t err = read_regs(0, &id, 1);
    if (err != ESP_OK) return err;
    if (id != 5) return ESP_ERR_NOT_FOUND;
    /* Reset also clears a previous firmware's FIFO/interrupt configuration. */
    if ((err = write_reg(0x60, 0xb0)) != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(20));
    uint8_t result;
    if ((err = read_regs(0x4d, &result, 1)) != ESP_OK) return err;
    if (result != 0x80) return ESP_ERR_INVALID_RESPONSE;
    if ((err = write_reg(0x02, 0x40)) != ESP_OK) return err;
    if ((err = write_reg(0x03, 0x0d)) != ESP_OK) return err;
#if CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
    s_fast = false;
#endif
    /* Disable data-ready interrupt routing: this version polls status. */
    return write_reg(0x08, 0x21);
}

static void decode_accel(const uint8_t *data, muse_motion_sample_t *out)
{
    int16_t *axes[] = { &out->x, &out->y, &out->z };
    for (int i = 0; i < 3; i++) {
        int16_t raw = (int16_t)((uint16_t)data[2*i] | (uint16_t)data[2*i+1] << 8);
        *axes[i] = (int32_t)raw * 1000 / 16384;
    }
}

esp_err_t muse_qmi8658_read(muse_motion_sample_t *out)
{
    if (!s_dev) return ESP_ERR_INVALID_STATE;
#if CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
    /* QMI8658A Table 21. Read the latest sample every 20 ms while awake.
     * Switch only on a power transition, with the accelerometer stopped. */
    bool fast = !muse_state_asleep();
    if (fast != s_fast) {
        ESP_RETURN_ON_ERROR(write_reg(0x08, 0), "imu", "pause");
        ESP_RETURN_ON_ERROR(write_reg(0x03, fast ? 0x0c : 0x0d), "imu", "rate");
        ESP_RETURN_ON_ERROR(write_reg(0x08, 0x21), "imu", "resume");
        s_fast = fast;
        return ESP_ERR_NOT_FINISHED;
    }
#endif
    uint8_t status, data[6];
    esp_err_t err = read_regs(0x2e, &status, 1);
    if (err != ESP_OK) return err;
    if (!(status & 1)) return ESP_ERR_NOT_FINISHED;
    if ((err = read_regs(0x35, data, sizeof(data))) != ESP_OK) return err;
    decode_accel(data, out);
    return ESP_OK;
}

#if MUSE_ROUND_WOM
#include <stdatomic.h>
#include "muse_board.h"
#include "driver/gpio.h"
#include "esp_sleep.h"

/* 32 MiB 1.75C, U3 INT1. GPIO38 is the panel clock. Never drive the pad.
 * The input task owns the I2C device and waits on the same notification as
 * the buttons. The ISR only masks the level and signals that task. */
#define MOTION_PIN GPIO_NUM_21
#define MOTION_THRESHOLD_MG 45
static TaskHandle_t s_owner;
static atomic_bool s_pending;
static bool s_verified;

static void motion_irq(void *arg)
{
    gpio_intr_disable(MOTION_PIN);
    atomic_store(&s_pending, true);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_owner, &woken);
    portYIELD_FROM_ISR(woken);
}

#endif

#if MUSE_ROUND_WOM || MUSE_SQUARE_FIFO
#if MUSE_SQUARE_FIFO
/* Six 3 ms waits expired before even one low-power sample period on
 * the 1.8 V2. Return immediately on acknowledgement, bound a stalled
 * command to just over two periods at the 1 kHz firmware tick. */
#define MUSE_CMD_TRIES 36
#else
#define MUSE_CMD_TRIES 56
#endif
static esp_err_t wait_cmd(bool done)
{
    /* Allow two 21 Hz cycles. Some revisions acknowledge in STATUS1
     * bit 0 (read to clear) instead of STATUSINT bit 7. Only inspect
     * STATUS1 during a command, never while armed for a motion IRQ. */
    uint8_t status = 0, legacy = 0;
    for (int i = 0; i < MUSE_CMD_TRIES; ++i) {
        ESP_RETURN_ON_ERROR(read_regs(0x2d, &status, 1), "imu", "command status");
        if (!!(status & 0x80) == done) return ESP_OK;
        if (done) {
            ESP_RETURN_ON_ERROR(read_regs(0x2f, &legacy, 1), "imu", "CmdDone");
            if (legacy & 1) return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(2) + 1);
    }
    ESP_LOGW("imu", "CTRL9 timeout done=%d status=%02x status1=%02x", done, status, legacy);
    return ESP_ERR_TIMEOUT;
}

#endif

#if MUSE_SQUARE_FIFO
/* QMI8658A sections 5.10 and 8. Read complete XYZ samples in one burst.
 * On any failure the input task resets the IMU before resuming polling. */
static esp_err_t fifo_command(uint8_t command)
{
    ESP_RETURN_ON_ERROR(write_reg(0x0a, command), "imu", "FIFO command");
    ESP_RETURN_ON_ERROR(wait_cmd(true), "imu", "FIFO done");
    ESP_RETURN_ON_ERROR(write_reg(0x0a, 0), "imu", "FIFO ack");
    return wait_cmd(false);
}

esp_err_t muse_qmi8658_fifo_start(void)
{
    ESP_RETURN_ON_ERROR(write_reg(0x08, 0), "imu", "stop");
    ESP_RETURN_ON_ERROR(write_reg(0x03, 0x0d), "imu", "21 Hz");
    ESP_RETURN_ON_ERROR(write_reg(0x09, 0x80), "imu", "handshake");
    ESP_RETURN_ON_ERROR(fifo_command(4), "imu", "reset FIFO");
    ESP_RETURN_ON_ERROR(write_reg(0x14, 1), "imu", "16 samples, stop on full");
    return write_reg(0x08, 0x21);
}

esp_err_t muse_qmi8658_fifo_read(muse_motion_sample_t samples[MUSE_FIFO_MAX], unsigned *count)
{
    uint8_t level[2], data[6 * MUSE_FIFO_MAX];
    *count = 0;
    ESP_RETURN_ON_ERROR(read_regs(0x15, level, 2), "imu", "FIFO level");
    const unsigned words = level[0] | ((level[1] & 3u) << 8);
    if ((level[1] & 0xa0) || words % 3 || words > 3 * MUSE_FIFO_MAX) return ESP_ERR_INVALID_RESPONSE;
    if (!words) return ESP_ERR_NOT_FINISHED;
    ESP_RETURN_ON_ERROR(fifo_command(5), "imu", "request FIFO");
    esp_err_t read = read_regs(0x17, data, 2 * words);
    ESP_RETURN_ON_ERROR(write_reg(0x14, 1), "imu", "resume FIFO");
    if (read != ESP_OK) return read;
    *count = words / 3;
    for (unsigned i = 0; i < *count; ++i) decode_accel(data + 6 * i, &samples[i]);
    return ESP_OK;
}
#endif

#if MUSE_ROUND_WOM
/* QMI8658C section 9, plus the Waveshare SensorLib CTRL8 handshake.
 * Retain the normal 21 Hz +/-2 g scale. No data-ready interrupts. */
static esp_err_t configure_wom(uint8_t threshold, bool initial_high)
{
    ESP_RETURN_ON_ERROR(write_reg(0x08, 0), "imu", "stop");
    ESP_RETURN_ON_ERROR(write_reg(0x02, 0x40), "imu", "mask");
    ESP_RETURN_ON_ERROR(write_reg(0x09, 0x80), "imu", "handshake");
    ESP_RETURN_ON_ERROR(write_reg(0x0b, threshold), "imu", "threshold");
    ESP_RETURN_ON_ERROR(write_reg(0x0c, (initial_high ? 0x80 : 0) | 3), "imu", "blanking");
    ESP_RETURN_ON_ERROR(write_reg(0x0a, 8), "imu", "configure");
    ESP_RETURN_ON_ERROR(wait_cmd(true), "imu", "done");
    ESP_RETURN_ON_ERROR(write_reg(0x0a, 0), "imu", "ack");
    ESP_RETURN_ON_ERROR(wait_cmd(false), "imu", "clear");
    if (threshold) {
        ESP_RETURN_ON_ERROR(write_reg(0x02, 0x48), "imu", "INT1");
    }
    return write_reg(0x08, 0x21);
}

esp_err_t muse_qmi8658_arm(void)
{
    if (!s_owner) {
        gpio_config_t in = { .pin_bit_mask = BIT64(MOTION_PIN), .mode = GPIO_MODE_INPUT,
                             .pull_down_en = GPIO_PULLDOWN_ENABLE };
        ESP_RETURN_ON_ERROR(gpio_config(&in), "imu", "input");
        ESP_RETURN_ON_ERROR(muse_gpio_isr_service(), "imu", "isr service");
        ESP_RETURN_ON_ERROR(gpio_isr_handler_add(MOTION_PIN, motion_irq, NULL), "imu", "isr");
        s_owner = xTaskGetCurrentTaskHandle();
    }
    ESP_RETURN_ON_ERROR(gpio_intr_disable(MOTION_PIN), "imu", "disable");
    if (!s_verified) {
        /* Prove the route against a weak pull-down before relying on it. */
        ESP_RETURN_ON_ERROR(configure_wom(MOTION_THRESHOLD_MG, true), "imu", "test high");
        /* Let the first sample reach INT1 before checking polarity. */
        vTaskDelay(pdMS_TO_TICKS(55));
        if (!gpio_get_level(MOTION_PIN)) {
            ESP_LOGW("imu", "INT1 did not go high");
            return ESP_ERR_INVALID_RESPONSE;
        }
        ESP_RETURN_ON_ERROR(configure_wom(0, false), "imu", "end test");
    }
    ESP_RETURN_ON_ERROR(configure_wom(MOTION_THRESHOLD_MG, false), "imu", "arm");
    vTaskDelay(pdMS_TO_TICKS(5));
    if (gpio_get_level(MOTION_PIN)) {
        ESP_LOGW("imu", "INT1 did not go low");
        return ESP_ERR_INVALID_RESPONSE;
    }
    s_verified = true;
    atomic_store(&s_pending, false);
    ESP_RETURN_ON_ERROR(esp_sleep_enable_gpio_wakeup(), "imu", "wake source");
    ESP_RETURN_ON_ERROR(gpio_wakeup_enable(MOTION_PIN, GPIO_INTR_HIGH_LEVEL), "imu", "wake");
    return gpio_intr_enable(MOTION_PIN);
}

bool muse_qmi8658_pending(void)
{
    return atomic_load(&s_pending);
}

esp_err_t muse_qmi8658_check(bool *event)
{
    uint8_t status;
    ESP_RETURN_ON_ERROR(read_regs(0x2f, &status, 1), "imu", "wake status");
    *event = (status & 4) != 0;
    if (*event) return ESP_OK;
    /* Data-ready can remain low in WoM. Check that the accelerometer
     * is still enabled instead of assuming a silent sensor has failed. */
    uint8_t ctrl;
    ESP_RETURN_ON_ERROR(read_regs(0x08, &ctrl, 1), "imu", "accelerometer");
    return (ctrl & 1) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t muse_qmi8658_disarm(void)
{
    gpio_intr_disable(MOTION_PIN);
    gpio_wakeup_disable(MOTION_PIN);
    atomic_store(&s_pending, false);
    return configure_wom(0, false);
}
#endif
