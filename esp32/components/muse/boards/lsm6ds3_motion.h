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

#include <stdbool.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "muse_motion_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * LSM6DS3TR-C 加速度センサを有効化またはパワーダウンする。
 * 共有I2Cバスからアドレス 0x6A / 0x6B を自動検出し、26Hz / ±4g で構成する。
 */
esp_err_t muse_lsm6ds3_enable(i2c_master_bus_handle_t bus, bool enable);

/**
 * LSM6DS3TR-C から最新の3軸加速度サンプル（ミリG単位）を読み取る。
 * 新しいサンプルが未準備の場合は ESP_ERR_NOT_FINISHED を返す。
 */
esp_err_t muse_lsm6ds3_read(muse_motion_sample_t *out);

#ifdef __cplusplus
}
#endif
