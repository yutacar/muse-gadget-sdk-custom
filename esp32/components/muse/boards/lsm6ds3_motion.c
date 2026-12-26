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
 * M5Stack CoreP4X 搭載の 6軸IMU (LSM6DS3TR-C) モーションジェスチャー用ドライバ。
 * レジスタ定義は M5CoreP4X-UserDemo (otool_lsm6ds3trc/lsm6ds3trc_tools.cpp) に準拠。
 * 入力タスクのみがこのデバイスを所有し、ボードの共有I2Cバスを利用する。
 *
 * - I2Cアドレス: 0x6A (主) / 0x6B (代替)
 * - WHO_AM_I (0x0F, mask 0x7F): 0x6A
 * - 加速度設定: 26 Hz, ±4g (0.122 mg/LSB) — シェイク時の高Gでも飽和しにくいレンジ
 * - ジャイロ: 省電力のため無効 (CTRL2_G = 0x00)
 */
#include "lsm6ds3_motion.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define LSM6DS3_ADDR_PRIMARY    0x6A
#define LSM6DS3_ADDR_SECONDARY  0x6B

#define LSM6DS3_REG_WHO_AM_I    0x0F
#define LSM6DS3_REG_CTRL1_XL    0x10
#define LSM6DS3_REG_CTRL2_G     0x11
#define LSM6DS3_REG_CTRL3_C     0x12
#define LSM6DS3_REG_STATUS      0x1E
#define LSM6DS3_REG_OUTX_L_XL   0x28

#define LSM6DS3_WHO_AM_I_MASK   0x7F
#define LSM6DS3_WHO_AM_I_VAL    0x6A

/* CTRL3_C: BDU (bit6) | IF_INC (bit2) / SW_RESET (bit0) */
#define LSM6DS3_CTRL3_SW_RESET  0x01
#define LSM6DS3_CTRL3_BASE      0x44

/* CTRL1_XL: ODR = 26 Hz (0b0010 << 4 = 0x20), FS = ±4g (0b10 << 2 = 0x08) */
#define LSM6DS3_CTRL1_XL_26HZ_4G 0x28
#define LSM6DS3_STATUS_XLDA     0x01

static i2c_master_dev_handle_t s_dev;

static esp_err_t read_regs(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, data, len, 20);
}

static esp_err_t write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(dev, buf, sizeof(buf), 20);
}

static esp_err_t probe_and_attach(i2c_master_bus_handle_t bus)
{
    static const uint8_t addrs[] = { LSM6DS3_ADDR_PRIMARY, LSM6DS3_ADDR_SECONDARY };
    esp_err_t last_err = ESP_ERR_NOT_FOUND;

    for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++) {
        const i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addrs[i],
            .scl_speed_hz = 400000,
        };
        i2c_master_dev_handle_t dev = NULL;
        esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev);
        if (err != ESP_OK) {
            last_err = err;
            continue;
        }
        uint8_t chip_id = 0;
        err = read_regs(dev, LSM6DS3_REG_WHO_AM_I, &chip_id, 1);
        if (err == ESP_OK && (chip_id & LSM6DS3_WHO_AM_I_MASK) == LSM6DS3_WHO_AM_I_VAL) {
            s_dev = dev;
            return ESP_OK;
        }
        if (err != ESP_OK) {
            last_err = err;
        }
        i2c_master_bus_rm_device(dev);
    }
    return last_err;
}

esp_err_t muse_lsm6ds3_enable(i2c_master_bus_handle_t bus, bool enable)
{
    if (!s_dev) {
        if (!enable) {
            return ESP_OK;
        }
        if (!bus) {
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = probe_and_attach(bus);
        if (err != ESP_OK) {
            return err;
        }
    }

    if (!enable) {
        /* 加速度・ジャイロの両方をパワーダウンする */
        esp_err_t err = write_reg(s_dev, LSM6DS3_REG_CTRL1_XL, 0x00);
        esp_err_t err_g = write_reg(s_dev, LSM6DS3_REG_CTRL2_G, 0x00);
        return err != ESP_OK ? err : err_g;
    }

    uint8_t chip_id = 0;
    esp_err_t err = read_regs(s_dev, LSM6DS3_REG_WHO_AM_I, &chip_id, 1);
    if (err != ESP_OK) {
        return err;
    }
    if ((chip_id & LSM6DS3_WHO_AM_I_MASK) != LSM6DS3_WHO_AM_I_VAL) {
        return ESP_ERR_NOT_FOUND;
    }

    /* ソフトウェアリセットで既存のFIFO・割り込み設定を初期化する */
    if ((err = write_reg(s_dev, LSM6DS3_REG_CTRL3_C, LSM6DS3_CTRL3_SW_RESET)) != ESP_OK) {
        return err;
    }
    uint8_t ctrl3 = LSM6DS3_CTRL3_SW_RESET;
    for (int i = 0; i < 20 && (ctrl3 & LSM6DS3_CTRL3_SW_RESET); i++) {
        vTaskDelay(pdMS_TO_TICKS(2));
        if ((err = read_regs(s_dev, LSM6DS3_REG_CTRL3_C, &ctrl3, 1)) != ESP_OK) {
            return err;
        }
    }
    if (ctrl3 & LSM6DS3_CTRL3_SW_RESET) {
        return ESP_ERR_TIMEOUT;
    }

    if ((err = write_reg(s_dev, LSM6DS3_REG_CTRL3_C, LSM6DS3_CTRL3_BASE)) != ESP_OK) {
        return err;
    }
    if ((err = write_reg(s_dev, LSM6DS3_REG_CTRL2_G, 0x00)) != ESP_OK) {
        return err;
    }
    return write_reg(s_dev, LSM6DS3_REG_CTRL1_XL, LSM6DS3_CTRL1_XL_26HZ_4G);
}

esp_err_t muse_lsm6ds3_read(muse_motion_sample_t *out)
{
    if (!s_dev || !out) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t status = 0;
    esp_err_t err = read_regs(s_dev, LSM6DS3_REG_STATUS, &status, 1);
    if (err != ESP_OK) {
        return err;
    }
    if (!(status & LSM6DS3_STATUS_XLDA)) {
        return ESP_ERR_NOT_FINISHED;
    }

    uint8_t raw[6] = { 0 };
    if ((err = read_regs(s_dev, LSM6DS3_REG_OUTX_L_XL, raw, sizeof(raw))) != ESP_OK) {
        return err;
    }

    int16_t raw_axes[3] = {
        (int16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8)),
        (int16_t)((uint16_t)raw[2] | ((uint16_t)raw[3] << 8)),
        (int16_t)((uint16_t)raw[4] | ((uint16_t)raw[5] << 8)),
    };

    /* ±4g レンジ: 0.122 mg/LSB (= 122 / 1000 mg/LSB) */
    out->x = (int16_t)((int32_t)raw_axes[0] * 122 / 1000);
    out->y = (int16_t)((int32_t)raw_axes[1] * 122 / 1000);
    out->z = (int16_t)((int32_t)raw_axes[2] * 122 / 1000);
    return ESP_OK;
}
