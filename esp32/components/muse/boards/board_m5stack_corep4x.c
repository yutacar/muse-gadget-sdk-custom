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
 * M5Stack CoreP4X (Stamp-P4X / ESP32-P4 rev3 + Stamp-AddOn C6 For P4):
 * - 2.64インチ 480x480 ST7102 2-lane MIPI-DSI 液晶
 * - CST3530 静電容量式タッチ (I2C 0x58, INT=GPIO1)
 * - ES8311 DAC (0x18) + AW8737A 1Wスピーカー + ES7210 デュアルMEMSマイク (0x40)
 * - M5IOE1 IOエキスパンダ (0x6F / 0x4F) による周辺電源・リセット・バックライトPWM制御
 * - M5PM1 パワーマネジメントIC (0x6E) によるバッテリー/USB計測・電源ボタン・電源オフ
 * - LSM6DS3TR-C 6軸IMU (0x6A / 0x6B) による持ち上げ・シェイク起動
 * - Stamp-AddOn C6 For P4 による Wi-Fi 6 / BLE (ESP-Hosted SDIO Slot 1)
 *
 * ピン定義および電源シーケンスは M5Stack 公式リポジトリ
 * m5stack/M5CoreP4X-UserDemo (m5_corep4_pinmap.h, m5_corep4_component.cpp)
 * および既存 M5Stack ボード実装 (board_m5stack_tab5.c, board_m5stack_stopwatch.c) に準拠。
 */
#include <assert.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_idf_version.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_lcd_st7102.h"
#include "esp_lcd_touch_cst3xx.h"
#if CONFIG_MUSE_MOTION_GESTURES
#include "lsm6ds3_motion.h"
#endif
#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_lcd_touch_read.h"
#include "muse_mem.h"
#include "muse_press_order.h"

static const char *TAG = "board";

/* ディスプレイ仕様 (ST7102, 480x480 正方形 2-lane MIPI-DSI) */
#define LCD_W               480
#define LCD_H               480
#define DPHY_LDO_CHAN       3
#define DPHY_LDO_MV         2500
#define DSI_LANES           2
#define DSI_LANE_MBPS       700
#define DPI_CLOCK_MHZ       24

/* 内部I2Cバス (M5IOE1, M5PM1, ES8311, ES7210, CST3530, LSM6DS3TR-C, RX8130) */
#define INTERNAL_I2C_PORT   I2C_NUM_0
#define INTERNAL_I2C_SDA    GPIO_NUM_11
#define INTERNAL_I2C_SCL    GPIO_NUM_9
#define INTERNAL_I2C_HZ     400000

/* タッチ割り込みピン (CST3530) */
#define TOUCH_INT_GPIO      GPIO_NUM_1

/*
 * I2S ピン (ES8311 DAC + ES7210 ADC 共有)
 * CoreP4X 基板では m5_corep4_pinmap.h の DATA_IN(GPIO3)/DATA_OUT(GPIO5) がコーデック側基準で命名されており、
 * 公式デモ (audio_tools.h: i2s_cross_data_pins=true) と同様に ESP32-P4 側は DOUT=GPIO3 / DIN=GPIO5 で接続する。
 */
#define I2S_MCLK            GPIO_NUM_2
#define I2S_DOUT            GPIO_NUM_3
#define I2S_WS              GPIO_NUM_4
#define I2S_DIN             GPIO_NUM_5
#define I2S_BCLK            GPIO_NUM_6

/* Stamp-AddOn C6 リセットピン */
#define WIFI_RESET_GPIO     GPIO_NUM_42

/* SAFEモード解除キー (GPIO35 / BOOT) */
#define BOOT_GPIO           GPIO_NUM_35

/* M5IOE1 (PY32 IO Expander) レジスタ定義 (M5Unified / board_m5stack_stopwatch.c 準拠) */
#define IOE_ADDR_PRIMARY    0x6F
#define IOE_ADDR_ALT        0x4F
#define IOE_REG_MODE        0x03    /* 16bit: 1=出力, 0=入力 (IO1=bit0) */
#define IOE_REG_OUT         0x05    /* 16bit: 出力レベル */
#define IOE_REG_IN          0x07    /* 16bit: 入力レベル */
#define IOE_REG_OD          0x13    /* 16bit: 1=オープンドレイン, 0=プッシュプル */
#define IOE_REG_PWM1_DUTY   0x1B    /* 16bit: bit15=イネーブル, bit11..0=12bitデューティ (IO9) */
#define IOE_REG_I2C_CFG     0x23    /* 0=I2Cアイドルスリープ無効 */
#define IOE_REG_PWM_FREQ    0x25    /* 16bit: PWM周波数 (Hz) */

#define IOE_PIN(n)          ((uint16_t)(1U << ((n) - 1)))
#define IOE_AU_PWR_EN       IOE_PIN(1)   /* オーディオチップ電源 */
#define IOE_SPK_PWR_EN      IOE_PIN(3)   /* スピーカーアンプ AW8737A イネーブル */
#define IOE_CHG_STAT        IOE_PIN(6)   /* 充電状態入力 (LOW=充電中) */
#define IOE_TP_RST          IOE_PIN(8)   /* タッチリセット (オープンドレイン) */
#define IOE_LCD_BL_PWM      IOE_PIN(9)   /* LCDバックライト PWM1 ch0 */
#define IOE_LCD_PWR_EN      IOE_PIN(10)  /* LCD電源 */
#define IOE_LCD_RST         IOE_PIN(11)  /* LCDリセット (オープンドレイン) */
#define IOE_L3B_EN          IOE_PIN(12)  /* 周辺主電源レール (C6/LCD/Touch/Audio/IMU) */

#define BL_PWM_HZ           50000
#define BL_PWM_ENABLE_BIT   0x8000U
#define BL_PWM_MAX_12BIT    0x0FFFU

/* M5PM1 (パワーマネジメントIC) レジスタ定義 */
#define PMIC_ADDR           0x6E
#define PMIC_REG_PWR_CFG    0x06
#define PMIC_PWR_LED_BIT    BIT(4)
#define PMIC_PWR_CHG_EN_BIT BIT(0)
#define PMIC_REG_I2C_CFG    0x09
#define PMIC_REG_WDT        0x0A
#define PMIC_REG_SYS_CMD    0x0C
#define PMIC_CMD_SHUTDOWN   0xA1
#define PMIC_REG_VBAT_MV    0x22
#define PMIC_REG_VIN_MV     0x24
#define PMIC_REG_BTN_STATUS 0x48
#define PMIC_BTN_PRESSED    BIT(0)
#define PMIC_REG_BTN_CFG1   0x49
#define PMIC_SINGLE_RST_DIS BIT(0)

#define POWER_DEBOUNCE_US   30000
#define POWER_HOLD_US       1500000

static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_ioe;
static i2c_master_dev_handle_t s_pmic;
static SemaphoreHandle_t s_ioe_lock;
static uint16_t s_ioe_mode;
static uint16_t s_ioe_out;
static uint16_t s_ioe_od;
static bool s_ioe_pwm_configured;

static esp_lcd_panel_io_handle_t s_dbi_io;
static esp_lcd_panel_handle_t s_panel;
static int s_brightness = 100;

/* パワーボタンのデバウンス状態 */
static bool s_pwr_pressed;
static bool s_pwr_candidate;
static bool s_pwr_armed;
static bool s_pwr_long;
static int64_t s_pwr_changed_at;
static int64_t s_pwr_held_at;
static uint32_t s_pwr_up_seq;

/* M5IOE1 / M5PM1 向けリトライ付きI2C読み書き */
static esp_err_t i2c_reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *buf, size_t len)
{
    if (!dev) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        err = i2c_master_transmit_receive(dev, &reg, 1, buf, len, 50);
        if (err != ESP_OK && i < 2) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return err;
}

static esp_err_t i2c_reg_write(i2c_master_dev_handle_t dev, uint8_t reg, const uint8_t *val, size_t len)
{
    if (!dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[3] = { reg };
    assert(len < sizeof(buf));
    memcpy(buf + 1, val, len);
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        err = i2c_master_transmit(dev, buf, len + 1, 50);
        if (err != ESP_OK && i < 2) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return err;
}

static esp_err_t ioe_write16(uint8_t reg, uint16_t val)
{
    uint8_t data[2] = { (uint8_t)(val & 0xFF), (uint8_t)(val >> 8) };
    return i2c_reg_write(s_ioe, reg, data, sizeof(data));
}

static esp_err_t ioe_read16(uint8_t reg, uint16_t *val)
{
    uint8_t data[2] = { 0 };
    ESP_RETURN_ON_ERROR(i2c_reg_read(s_ioe, reg, data, sizeof(data)), TAG, "ioe read %02x", reg);
    *val = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
    return ESP_OK;
}

static esp_err_t ioe_configure_pin(uint16_t pin_mask, bool output, bool open_drain, bool level)
{
    if (!s_ioe) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ioe_lock) {
        xSemaphoreTake(s_ioe_lock, portMAX_DELAY);
    }

    if (output) {
        s_ioe_mode |= pin_mask;
    } else {
        s_ioe_mode &= (uint16_t)~pin_mask;
    }
    if (open_drain) {
        s_ioe_od |= pin_mask;
    } else {
        s_ioe_od &= (uint16_t)~pin_mask;
    }
    if (level) {
        s_ioe_out |= pin_mask;
    } else {
        s_ioe_out &= (uint16_t)~pin_mask;
    }

    esp_err_t err = ioe_write16(IOE_REG_OD, s_ioe_od);
    if (err == ESP_OK && output) {
        err = ioe_write16(IOE_REG_OUT, s_ioe_out);
    }
    if (err == ESP_OK) {
        err = ioe_write16(IOE_REG_MODE, s_ioe_mode);
    }

    if (s_ioe_lock) {
        xSemaphoreGive(s_ioe_lock);
    }
    return err;
}

static esp_err_t ioe_set_level(uint16_t pin_mask, bool level)
{
    if (!s_ioe) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ioe_lock) {
        xSemaphoreTake(s_ioe_lock, portMAX_DELAY);
    }
    if (level) {
        s_ioe_out |= pin_mask;
    } else {
        s_ioe_out &= (uint16_t)~pin_mask;
    }
    esp_err_t err = ioe_write16(IOE_REG_OUT, s_ioe_out);
    if (s_ioe_lock) {
        xSemaphoreGive(s_ioe_lock);
    }
    return err;
}

static esp_err_t ensure_i2c_and_ioe(void)
{
    if (!s_i2c) {
        const i2c_master_bus_config_t i2c_cfg = {
            .i2c_port = INTERNAL_I2C_PORT,
            .sda_io_num = INTERNAL_I2C_SDA,
            .scl_io_num = INTERNAL_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "internal i2c init");
    }

    if (!s_ioe) {
        /* CoreP4X のハードウェアリビジョンにより M5IOE1 は 0x6F または 0x4F に配置される */
        uint8_t ioe_addr = IOE_ADDR_PRIMARY;
        if (i2c_master_probe(s_i2c, IOE_ADDR_PRIMARY, 50) != ESP_OK) {
            if (i2c_master_probe(s_i2c, IOE_ADDR_ALT, 50) == ESP_OK) {
                ioe_addr = IOE_ADDR_ALT;
            } else {
                ESP_LOGE(TAG, "M5IOE1 not found at 0x%02X or 0x%02X", IOE_ADDR_PRIMARY, IOE_ADDR_ALT);
                return ESP_ERR_NOT_FOUND;
            }
        }
        const i2c_device_config_t ioe_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = ioe_addr,
            .scl_speed_hz = 100000,   /* M5IOE1 の標準速度 (I2C_CFG bit4=0 は 100kHz) */
        };
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &ioe_cfg, &s_ioe), TAG, "M5IOE1 add");
        ESP_LOGI(TAG, "M5IOE1 found at 0x%02X (100kHz)", ioe_addr);
        /* I2Cアイドルスリープ無効・100kHz 固定にして現在レジスタ値をキャッシュへ同期する */
        (void)i2c_reg_write(s_ioe, IOE_REG_I2C_CFG, (uint8_t[]){ 0x00 }, 1);
        vTaskDelay(pdMS_TO_TICKS(5));
        (void)ioe_read16(IOE_REG_MODE, &s_ioe_mode);
        (void)ioe_read16(IOE_REG_OUT, &s_ioe_out);
        (void)ioe_read16(IOE_REG_OD, &s_ioe_od);
    }

    return ESP_OK;
}

/*
 * Stamp-AddOn C6 (Wi-Fi 6 / BLE) を含む周辺電源レール L3B は M5IOE1 PIN 12 が制御する。
 * I2C マスタドライバは FreeRTOS タスクコンテキストを要するため、app_main() の先頭から
 * 呼び出して ESP-Hosted および board->init() より前に L3B レールを投入しておく。
 */
void corep4x_early_power_init(void)
{
    if (!s_ioe_lock) {
        s_ioe_lock = xSemaphoreCreateMutex();
    }
    if (ensure_i2c_and_ioe() == ESP_OK) {
        (void)ioe_configure_pin(IOE_TP_RST | IOE_LCD_RST, true, true, true);
        (void)ioe_configure_pin(IOE_L3B_EN, true, false, true);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << WIFI_RESET_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst_cfg);
    gpio_set_level(WIFI_RESET_GPIO, 1);
}

static esp_err_t pmic_update(uint8_t reg, uint8_t mask, uint8_t bits)
{
    uint8_t cur = 0;
    ESP_RETURN_ON_ERROR(i2c_reg_read(s_pmic, reg, &cur, 1), TAG, "pmic read %02x", reg);
    uint8_t next = (uint8_t)((cur & ~mask) | (bits & mask));
    return next == cur ? ESP_OK : i2c_reg_write(s_pmic, reg, &next, 1);
}

static esp_err_t pmic_init_min(void)
{
    if (s_pmic) {
        return ESP_OK;
    }
    if (i2c_master_probe(s_i2c, PMIC_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "M5PM1 not found at 0x%02X", PMIC_ADDR);
        return ESP_ERR_NOT_FOUND;
    }
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMIC_ADDR,
        .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &cfg, &s_pmic), TAG, "M5PM1 add");

    /* ウォッチドッグ停止・I2Cアイドルスリープ停止・ステータスLED消灯・単押しリセット無効 */
    (void)i2c_reg_write(s_pmic, PMIC_REG_WDT, (uint8_t[]){ 0x00 }, 1);
    (void)i2c_reg_write(s_pmic, PMIC_REG_I2C_CFG, (uint8_t[]){ 0x00 }, 1);
    (void)pmic_update(PMIC_REG_PWR_CFG, PMIC_PWR_LED_BIT, 0x00);
    (void)pmic_update(PMIC_REG_BTN_CFG1, PMIC_SINGLE_RST_DIS, PMIC_SINGLE_RST_DIS);
    return ESP_OK;
}

static esp_err_t safe_init(void)
{
    if (ensure_i2c_and_ioe() == ESP_OK) {
        (void)pmic_init_min();
    }
    return ESP_OK;
}

static esp_err_t init(void)
{
    if (!s_ioe_lock) {
        s_ioe_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_ioe_lock, ESP_ERR_NO_MEM, TAG, "ioe lock");
    }

    ESP_RETURN_ON_ERROR(ensure_i2c_and_ioe(), TAG, "i2c/ioe init");

    /* 周辺電源レールを有効化し、オーディオアンプは初期OFFでポップ音を防ぐ */
    ESP_RETURN_ON_ERROR(ioe_configure_pin(IOE_L3B_EN, true, false, true), TAG, "L3B rail");
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_RETURN_ON_ERROR(ioe_configure_pin(IOE_AU_PWR_EN, true, false, true), TAG, "audio rail");
    ESP_RETURN_ON_ERROR(ioe_configure_pin(IOE_SPK_PWR_EN, true, false, false), TAG, "speaker amp off");
    ESP_RETURN_ON_ERROR(ioe_configure_pin(IOE_LCD_PWR_EN, true, false, true), TAG, "lcd rail");
    ESP_RETURN_ON_ERROR(ioe_configure_pin(IOE_CHG_STAT, false, false, false), TAG, "chg stat input");

    /* C6 リセットピンを High に保持 (ESP-Hosted が必要時にパルス制御する) */
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << WIFI_RESET_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst_cfg);
    gpio_set_level(WIFI_RESET_GPIO, 1);

    if (pmic_init_min() != ESP_OK) {
        ESP_LOGW(TAG, "M5PM1 unavailable: battery telemetry and soft power-off disabled");
    }

    /* 起動時のパワーボタン押下状態を初期同期する */
    if (s_pmic) {
        uint8_t st = 0;
        if (i2c_reg_read(s_pmic, PMIC_REG_BTN_STATUS, &st, 1) == ESP_OK) {
            s_pwr_pressed = s_pwr_candidate = (st & PMIC_BTN_PRESSED) != 0;
            s_pwr_armed = !s_pwr_pressed;
        }
    }
    return ESP_OK;
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(BOOT_GPIO, true);
}

static void set_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_brightness = pct;

    if (!s_ioe) {
        return;
    }
    if (s_ioe_lock) {
        xSemaphoreTake(s_ioe_lock, portMAX_DELAY);
    }
    if (!s_ioe_pwm_configured) {
        /* IO9 (LCDバックライト) をプッシュプル出力・50kHz PWM に構成する */
        s_ioe_od &= (uint16_t)~IOE_LCD_BL_PWM;
        s_ioe_mode |= IOE_LCD_BL_PWM;
        (void)ioe_write16(IOE_REG_OD, s_ioe_od);
        (void)ioe_write16(IOE_REG_MODE, s_ioe_mode);
        if (ioe_write16(IOE_REG_PWM_FREQ, BL_PWM_HZ) == ESP_OK) {
            s_ioe_pwm_configured = true;
        }
    }
    uint16_t reg_val = 0;
    if (pct > 0) {
        uint16_t duty = (uint16_t)((uint32_t)pct * BL_PWM_MAX_12BIT / 100U);
        reg_val = (uint16_t)(BL_PWM_ENABLE_BIT | (duty & BL_PWM_MAX_12BIT));
    }
    (void)ioe_write16(IOE_REG_PWM1_DUTY, reg_val);
    if (s_ioe_lock) {
        xSemaphoreGive(s_ioe_lock);
    }
}

static void safe_display_off(void)
{
    set_brightness(0);
}

static void reset_lcd_and_touch(void)
{
    /* LCD / Touch のリセット線はオープンドレインで 100ms LOW → 120ms 安定待ち */
    (void)ioe_configure_pin(IOE_LCD_RST | IOE_TP_RST, true, true, false);
    vTaskDelay(pdMS_TO_TICKS(100));
    (void)ioe_set_level(IOE_LCD_RST | IOE_TP_RST, true);
    vTaskDelay(pdMS_TO_TICKS(120));
}

static esp_err_t lcd_new(esp_lcd_panel_handle_t *ret_panel, uint8_t num_fbs)
{
    static esp_ldo_channel_handle_t s_ldo;
    const esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = DPHY_LDO_CHAN,
        .voltage_mv = DPHY_LDO_MV,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_ldo), TAG, "DSI PHY LDO");

    /* phy_clk_src = 0 で ESP32-P4 シリコン版に応じた既定PHYクロックソースを使用 */
    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = DSI_LANES,
        .phy_clk_src = 0,
        .lane_bit_rate_mbps = DSI_LANE_MBPS,
    };
    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus), TAG, "DSI bus");

    const esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &s_dbi_io), TAG, "DSI DBI IO");

    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = DPI_CLOCK_MHZ,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = num_fbs,
        .video_timing = {
            .h_size = LCD_W,
            .v_size = LCD_H,
            .hsync_pulse_width = 2,
            .hsync_back_porch = 40,
            .hsync_front_porch = 40,
            .vsync_pulse_width = 4,
            .vsync_back_porch = 8,
            .vsync_front_porch = 200,
        },
    };
    const st7102_vendor_config_t vendor_cfg = {
        .init_cmds = st7102_init_cmds,
        .init_cmds_size = sizeof(st7102_init_cmds) / sizeof(st7102_init_cmds[0]),
        .init_in_command_mode = false,
        .mipi_config = {
            .dsi_bus = dsi_bus,
            .dpi_config = &dpi_cfg,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&vendor_cfg,
    };
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7102(s_dbi_io, &panel_cfg, &panel), TAG, "st7102 new");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "st7102 reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "st7102 init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "st7102 on");
    *ret_panel = panel;
    return ESP_OK;
}

static lv_indev_t *touch_start(lv_display_t *disp)
{
    esp_lcd_panel_io_i2c_config_t io_cfg = {
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_CST3XX_ADDRESS,
        .control_phase_bytes = 1,
        .dc_bit_offset = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .flags = {
            .dc_low_on_data = 0,
            .disable_control_phase = 1,
        },
        .scl_speed_hz = INTERNAL_I2C_HZ,
    };
    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_lcd_touch_handle_t tp = NULL;

    /*
     * CoreP4X のディスプレイは ESP_LV_ADAPTER_ROTATE_180 で正立表示される。
     * UserDemo では LVGL 180度回転時に mirror_x=1, mirror_y=1 を与えて相殺しているため、
     * アダプタが画像を回転してタッチ座標はそのまま渡す構成ではミラー無し(0, 0)で正立座標に一致する。
     */
    const esp_lcd_touch_config_t tc = {
        .x_max = LCD_W,
        .y_max = LCD_H,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    if (esp_lcd_new_panel_io_i2c(s_i2c, &io_cfg, &tp_io) != ESP_OK ||
        esp_lcd_touch_new_i2c_cst3xx(tp_io, &tc, &tp) != ESP_OK) {
        ESP_LOGE(TAG, "CST3530 touch init failed");
        if (tp_io) {
            esp_lcd_panel_io_del(tp_io);
        }
        return NULL;
    }
    esp_lv_adapter_touch_config_t ic = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    ic.callbacks.custom_touch_read = muse_lcd_touch_read;
    return esp_lv_adapter_register_touch(&ic);
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    reset_lcd_and_touch();

    esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    cfg.task_core_id = MUSE_UI_CORE;
    cfg.task_priority = MUSE_UI_PRIORITY;
    cfg.task_stack_size = 32 * 1024;

    /* 180度回転にはティアリング回避モード(DOUBLE_PARTIAL)と3フレームバッファを使用 */
    const esp_lv_adapter_tear_avoid_mode_t mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL;
    const uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(mode, ESP_LV_ADAPTER_ROTATE_180);
    esp_lcd_panel_handle_t panel = NULL;
    if (esp_lv_adapter_init(&cfg) != ESP_OK || lcd_new(&panel, num_fbs) != ESP_OK) {
        return NULL;
    }
    s_panel = panel;

    esp_lv_adapter_display_config_t dc = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
        panel, NULL, LCD_W, LCD_H, ESP_LV_ADAPTER_ROTATE_180);
    dc.tear_avoid_mode = mode;
    lv_display_t *disp = esp_lv_adapter_register_display(&dc);
    const esp_lv_adapter_draw_bitmap_callbacks_t draw = { .custom_draw_bitmap = muse_adapter_draw_bitmap };
    if (!disp || esp_lv_adapter_set_draw_bitmap_callbacks(disp, &draw, NULL) != ESP_OK) {
        return NULL;
    }

    *touch = touch_start(disp);
    if (!*touch) {
        return NULL;
    }
    return esp_lv_adapter_start() == ESP_OK ? disp : NULL;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void panel_sleep(bool sleep)
{
    if (!s_dbi_io) {
        return;
    }
    esp_err_t err = esp_lcd_panel_io_tx_param(s_dbi_io, sleep ? LCD_CMD_SLPIN : LCD_CMD_SLPOUT, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "panel %s failed: %s", sleep ? "sleep" : "wake", esp_err_to_name(err));
    } else if (!sleep) {
        vTaskDelay(pdMS_TO_TICKS(120));
    }
}

static void audio_power(bool on)
{
    (void)ioe_set_level(IOE_SPK_PWR_EN, on);
    if (on) {
        /* AW8737A アンプの立ち上がり安定待ち */
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ES8311 (スピーカー) と ES7210 (デュアルマイク) を共有デュプレックス I2S0 で駆動する */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx = NULL, rx = NULL;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_DIN,
        },
    };
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_ctrl_if_t *dac_ctrl = NULL, *adc_ctrl = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_if_t *dac = NULL, *adc = NULL;
    bool tx_on = false, rx_on = false;
    *spk = NULL;
    *mic = NULL;
    esp_err_t ret = ESP_OK;

    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), fail, TAG, "i2s tx");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), fail, TAG, "i2s rx");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(tx), fail, TAG, "i2s tx on");
    tx_on = true;
    ESP_GOTO_ON_ERROR(i2s_channel_enable(rx), fail, TAG, "i2s rx on");
    rx_on = true;

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = INTERNAL_I2C_PORT, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    audio_codec_i2c_cfg_t adc_i2c = { .port = INTERNAL_I2C_PORT, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    gpio_if = audio_codec_new_gpio();
    ESP_GOTO_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_FAIL, fail, TAG, "codec interfaces");

    es8311_codec_cfg_t dac_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_NC,   /* アンプ電源は audio_power() で M5IOE1 経由制御 */
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    dac = es8311_codec_new(&dac_cfg);
    ESP_GOTO_ON_FALSE(dac, ESP_FAIL, fail, TAG, "ES8311 init");

    es7210_codec_cfg_t adc_cfg = {
        .ctrl_if = adc_ctrl,
        .master_mode = false,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
        .mclk_src = ES7210_MCLK_FROM_PAD,
        .mclk_div = 256,
    };
    adc = es7210_codec_new(&adc_cfg);
    ESP_GOTO_ON_FALSE(adc, ESP_FAIL, fail, TAG, "ES7210 init");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    ESP_GOTO_ON_FALSE(*spk && *mic, ESP_FAIL, fail, TAG, "codec devices");

    /* muse_audio_init() は初回起動時に audio_power(true) を呼ばないため、ここでアンプを有効化する */
    audio_power(true);
    return ESP_OK;

fail:
    if (*spk) esp_codec_dev_delete(*spk);
    if (*mic) esp_codec_dev_delete(*mic);
    *spk = NULL;
    *mic = NULL;
    if (adc) audio_codec_delete_codec_if(adc);
    if (dac) audio_codec_delete_codec_if(dac);
    if (gpio_if) audio_codec_delete_gpio_if(gpio_if);
    if (adc_ctrl) audio_codec_delete_ctrl_if(adc_ctrl);
    if (dac_ctrl) audio_codec_delete_ctrl_if(dac_ctrl);
    if (data_if) audio_codec_delete_data_if(data_if);
    if (rx_on) i2s_channel_disable(rx);
    if (tx_on) i2s_channel_disable(tx);
    i2s_del_channel(rx);
    i2s_del_channel(tx);
    return ret;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 の PGA ゲインは 3 dB 刻み */
    db = (db / 3) * 3;
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* M5PM1 のパワーボタン状態をポーリングし、短押し・長押しエッジを通知する */
static unsigned poll_buttons(void)
{
    if (!s_pmic) {
        return 0;
    }
    uint32_t seq = muse_link_prompt_seq();
    uint8_t st = 0;
    if (i2c_reg_read(s_pmic, PMIC_REG_BTN_STATUS, &st, 1) != ESP_OK) {
        return 0;
    }
    bool raw_down = (st & PMIC_BTN_PRESSED) != 0;
    int64_t now = esp_timer_get_time();

    if (raw_down != s_pwr_candidate) {
        s_pwr_candidate = raw_down;
        s_pwr_changed_at = now;
    }

    unsigned ev = 0;
    if (s_pwr_candidate != s_pwr_pressed && (now - s_pwr_changed_at) >= POWER_DEBOUNCE_US) {
        s_pwr_pressed = s_pwr_candidate;
        if (s_pwr_pressed) {
            if (s_pwr_armed) {
                s_pwr_held_at = now;
                s_pwr_long = false;
                ev |= MUSE_BTN_POWER_PRESS;
                muse_input_press_seen_up(s_pwr_up_seq);
            }
        } else {
            if (s_pwr_armed) {
                ev |= MUSE_BTN_POWER_RELEASE;
            }
            s_pwr_armed = true;
            s_pwr_long = false;
        }
    } else if (!raw_down && !s_pwr_pressed) {
        s_pwr_up_seq = seq;
    }

    if (s_pwr_pressed && s_pwr_armed && !s_pwr_long && (now - s_pwr_held_at) >= POWER_HOLD_US) {
        s_pwr_long = true;
        ev |= MUSE_BTN_POWER_LONG;
    }
    return ev;
}

#if CONFIG_MUSE_MOTION_GESTURES
static esp_err_t motion_enable(bool enable)
{
    return muse_lsm6ds3_enable(s_i2c, enable);
}

static esp_err_t motion_read(muse_motion_sample_t *out)
{
    esp_err_t err = muse_lsm6ds3_read(out);
    if (err == ESP_OK) {
        /* CoreP4X 基板の LSM6DS3TR-C は画面上向き時に Z が負 (-1g) を示すため、
         * muse_motion_core の規約（画面手前方向 = +Z）へ右手系を保って変換する。 */
        out->x = (int16_t)(-out->x);
        out->z = (int16_t)(-out->z);
    }
    return err;
}
#endif

static int pmic_read_mv(uint8_t reg)
{
    uint8_t buf[2] = { 0 };
    if (i2c_reg_read(s_pmic, reg, buf, sizeof(buf)) != ESP_OK) {
        return -1;
    }
    return (int)((uint16_t)buf[0] | ((uint16_t)buf[1] << 8));
}

static int lipo_1s_pct_from_mv(int mv)
{
    static const struct { int mv, pct; } curve[] = {
        { 3300, 0 }, { 3550, 10 }, { 3700, 25 }, { 3820, 50 },
        { 3960, 75 }, { 4100, 92 }, { 4180, 100 },
    };
    if (mv <= curve[0].mv) return 0;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
        if (mv <= curve[i].mv) {
            int span_mv = curve[i].mv - curve[i - 1].mv;
            int span_pct = curve[i].pct - curve[i - 1].pct;
            return curve[i - 1].pct + (mv - curve[i - 1].mv) * span_pct / span_mv;
        }
    }
    return 100;
}

static esp_err_t read_power(muse_power_t *out)
{
    if (!s_pmic) {
        return ESP_ERR_INVALID_STATE;
    }
    int vbat = pmic_read_mv(PMIC_REG_VBAT_MV);
    int vin = pmic_read_mv(PMIC_REG_VIN_MV);
    if (vbat < 0 || vin < 0) {
        return ESP_FAIL;
    }

    out->usb = vin > 4000;
    if (vbat < 2500) {
        /* 外部バッテリー未接続（USB給電のみ） */
        out->battery_mv = 0;
        out->battery_pct = -1;
        out->charging = false;
    } else {
        out->battery_mv = vbat;
        out->battery_pct = lipo_1s_pct_from_mv(vbat);
        uint16_t ioe_in = 0xFFFF;
        if (s_ioe && ioe_read16(IOE_REG_IN, &ioe_in) == ESP_OK) {
            out->charging = out->usb && ((ioe_in & IOE_CHG_STAT) == 0);
        } else {
            out->charging = false;
        }
    }
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    if (!s_pmic) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    set_brightness(0);
    esp_err_t err = i2c_reg_write(s_pmic, PMIC_REG_SYS_CMD, (uint8_t[]){ PMIC_CMD_SHUTDOWN }, 1);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(500));
        err = ESP_FAIL;   /* シャットダウンせず復帰した場合 */
    }
    set_brightness(s_brightness);
    return err;
}

static const muse_board_t s_board = {
    .name = "M5Stack CoreP4X",
    .width = LCD_W,
    .height = LCD_H,
    .round = false,
    .touch = true,
    .touch_talk = true,
    .pairing_on_screen = true,
    .talk_button = "screen microphone",
    .power_button = "power",
    .talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -28, -28 },
    .diagonal_in = 2.64f,
    .panel_w_mm = 47.4,        /* 2.64インチ正方形パネルのアクティブ幅 */
    .frame_ms = 40,
    .init = init,
    .safe_init = safe_init,
    .safe_key = safe_key,
    .safe_display_off = safe_display_off,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .audio_power = audio_power,
    .poll_buttons = poll_buttons,
#if CONFIG_MUSE_MOTION_GESTURES
    .motion_enable = motion_enable,
    .motion_read = motion_read,
#endif
    .read_power = read_power,
    .charged = MUSE_CHARGED_PERCENT,
    .power_off = power_off,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
