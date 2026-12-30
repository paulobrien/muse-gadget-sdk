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
#include "driver/i2c_master.h"
#include "muse_motion_core.h"

esp_err_t muse_qmi8658_enable(i2c_master_bus_handle_t bus, bool enable);
esp_err_t muse_qmi8658_read(muse_motion_sample_t *out);

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_18 && CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
#define MUSE_SQUARE_FIFO 1
#define MUSE_FIFO_MAX 10
esp_err_t muse_qmi8658_fifo_start(void);
esp_err_t muse_qmi8658_fifo_read(muse_motion_sample_t samples[MUSE_FIFO_MAX], unsigned *count);
#endif

#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C && CONFIG_MUSE_LONG_NOTES && CONFIG_MUSE_SCREEN_ROTATION
#define MUSE_ROUND_WOM 1
esp_err_t muse_qmi8658_arm(void);
bool muse_qmi8658_pending(void);
esp_err_t muse_qmi8658_check(bool *event);
esp_err_t muse_qmi8658_disarm(void);
#endif
