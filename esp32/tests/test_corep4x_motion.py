# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""M5Stack CoreP4X の 6軸IMU (LSM6DS3TR-C) ドライバとシェイク起動のホスト単体テスト。"""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

HARNESS_C = textwrap.dedent(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "muse_motion_core.h"
#include "lsm6ds3_motion.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* I2C フェイク実装 (0x6A または 0x6B で応答) */
static uint8_t s_target_addr = 0x6A;
static uint8_t s_regs[256];
static int s_delay_ms;
static esp_err_t s_bus_err;

void vTaskDelay(int ms) { s_delay_ms += ms; }

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *cfg,
                                    i2c_master_dev_handle_t *dev)
{
    assert(bus == (void *)1);
    assert(cfg->scl_speed_hz == 400000);
    *dev = (void *)(uintptr_t)cfg->device_address;
    return ESP_OK;
}

esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev)
{
    (void)dev;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *data, size_t n, int timeout)
{
    assert(timeout == 20);
    if (s_bus_err != ESP_OK) return s_bus_err;
    if ((uintptr_t)dev != s_target_addr) return ESP_FAIL;
    assert(n == 2);
    /* SW_RESET ビットは即座に自己クリアされた扱いとする */
    if (data[0] == 0x12 && (data[1] & 0x01)) {
        s_regs[0x12] = data[1] & ~0x01;
    } else {
        s_regs[data[0]] = data[1];
    }
    return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev,
                                      const uint8_t *w, size_t wn,
                                      uint8_t *r, size_t rn, int timeout)
{
    assert(wn == 1 && timeout == 20);
    if (s_bus_err != ESP_OK) return s_bus_err;
    if ((uintptr_t)dev != s_target_addr) return ESP_FAIL;
    memcpy(r, s_regs + w[0], rn);
    return ESP_OK;
}

static void test_shake_wake(void)
{
    muse_motion_core_t s;
    muse_motion_reset(&s);

    /* 静止状態（画面上向き）を確立する */
    for (int t = 0; t <= 600; t += 100) {
        assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, (uint32_t)t));
    }

    /* 往復シェイク（X軸に ±1.8g 程度の振りを 3 ステップ） */
    assert(!muse_motion_update(&s, (muse_motion_sample_t){ 1800, 0, 1000}, 700));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){-1800, 0, 1000}, 760));
    assert( muse_motion_update(&s, (muse_motion_sample_t){ 1800, 0, 1000}, 820));
    assert(s.woke && s.woke_by_shake);

    /* クールダウン期間中 (1500ms以内) の連続シェイクでは二重起動しない */
    assert(!muse_motion_update(&s, (muse_motion_sample_t){-1800, 0, 1000}, 880));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){ 1800, 0, 1000}, 940));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){-1800, 0, 1000}, 1000));

    /* クールダウン後は再びシェイク起動できる */
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 1500));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 2000));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 2400));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){ 1700, 0, 900}, 2450));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){-1700, 0, 900}, 2510));
    assert( muse_motion_update(&s, (muse_motion_sample_t){ 1700, 0, 900}, 2570));
    assert(s.woke_by_shake);
}

static void test_shake_rejects_single_bump_and_slow_motion(void)
{
    muse_motion_core_t s;
    muse_motion_reset(&s);

    for (int t = 0; t <= 600; t += 100) {
        assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, (uint32_t)t));
    }

    /* 単発の衝撃・ノックでは起動しない */
    assert(!muse_motion_update(&s, (muse_motion_sample_t){1600, 0, 1000}, 700));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 750));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 800));

    /* 間隔が空きすぎた揺れ (>450ms) ではシェイクとみなさない */
    muse_motion_reset(&s);
    assert(!muse_motion_update(&s, (muse_motion_sample_t){0, 0, 1000}, 0));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){ 1800, 0, 1000}, 50));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){-1800, 0, 1000}, 520));
    assert(!muse_motion_update(&s, (muse_motion_sample_t){ 1800, 0, 1000}, 990));
}

static void test_lsm6ds3_driver(void)
{
    memset(s_regs, 0, sizeof(s_regs));
    s_bus_err = ESP_OK;
    /* 代替アドレス 0x6B でも自動検出できることを確認 */
    s_target_addr = 0x6B;
    s_regs[0x0F] = 0x6A;  /* WHO_AM_I */

    assert(muse_lsm6ds3_enable((i2c_master_bus_handle_t)1, true) == ESP_OK);
    assert(s_regs[0x12] == 0x44);  /* BDU | IF_INC */
    assert(s_regs[0x11] == 0x00);  /* ジャイロOFF */
    assert(s_regs[0x10] == 0x28);  /* 26Hz, ±4g */

    /* データ未準備時は ESP_ERR_NOT_FINISHED */
    muse_motion_sample_t sample = {0};
    s_regs[0x1E] = 0x00;
    assert(muse_lsm6ds3_read(&sample) == ESP_ERR_NOT_FINISHED);

    /* ±4g (0.122 mg/LSB): +8197 -> +1000 mg, -16393 -> -2000 mg */
    s_regs[0x1E] = 0x01;
    int16_t rx = 8197, ry = -16393, rz = 8197;
    s_regs[0x28] = (uint8_t)(rx & 0xFF);
    s_regs[0x29] = (uint8_t)((uint16_t)rx >> 8);
    s_regs[0x2A] = (uint8_t)(ry & 0xFF);
    s_regs[0x2B] = (uint8_t)((uint16_t)ry >> 8);
    s_regs[0x2C] = (uint8_t)(rz & 0xFF);
    s_regs[0x2D] = (uint8_t)((uint16_t)rz >> 8);
    assert(muse_lsm6ds3_read(&sample) == ESP_OK);
    assert(sample.x == 1000);
    assert(sample.y == -1999);
    assert(sample.z == 1000);

    /* 無効化時はパワーダウンレジスタへ 0x00 を書き込む */
    assert(muse_lsm6ds3_enable((i2c_master_bus_handle_t)1, false) == ESP_OK);
    assert(s_regs[0x10] == 0x00);
    assert(s_regs[0x11] == 0x00);
}

int main(void)
{
    test_shake_wake();
    test_shake_rejects_single_bump_and_slow_motion();
    test_lsm6ds3_driver();
    return 0;
}
""")


class CoreP4XMotionTests(unittest.TestCase):
    def test_shake_and_lsm6ds3_driver(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            (tmp / "freertos").mkdir(parents=True)
            (tmp / "driver").mkdir(parents=True)
            (tmp / "esp_err.h").write_text(
                '#include "' + str(ROOT / "tests/pmu_fakes/esp_err.h") + '"\n'
                '#define ESP_ERR_NOT_FOUND 0x105\n'
                '#define ESP_ERR_NOT_FINISHED 0x10c\n'
                '#define ESP_ERR_TIMEOUT 0x107\n'
                '#define ESP_ERR_INVALID_ARG 0x102\n'
                '#define ESP_ERR_INVALID_STATE 0x103\n'
            )
            (tmp / "driver/i2c_master.h").write_text(
                '#include "' + str(ROOT / "tests/pmu_fakes/driver/i2c_master.h") + '"\n'
                'esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev);\n'
            )
            (tmp / "freertos/FreeRTOS.h").write_text("#define pdMS_TO_TICKS(ms) (ms)\n")
            (tmp / "freertos/task.h").write_text("void vTaskDelay(int ms);\n")
            harness = tmp / "harness.c"
            harness.write_text(HARNESS_C)
            binary = tmp / "corep4x_motion_test"
            built = subprocess.run([
                *shlex.split(os.environ.get("CC", "cc")),
                "-std=c11", "-Wall", "-Wextra", "-Werror",
                *sanitizer_flags(),
                "-I", str(tmp),
                "-I", str(MUSE),
                "-I", str(MUSE / "boards"),
                str(harness),
                str(MUSE / "muse_motion_core.c"),
                str(MUSE / "boards/lsm6ds3_motion.c"),
                "-lm", "-o", str(binary),
            ], capture_output=True, text=True)
            if built.returncode:
                self.fail(built.stdout + built.stderr)
            subprocess.run([str(binary)], check=True)

    def test_corep4x_registered_in_tools(self):
        board_sh = (ROOT / "tools/muse/board.sh").read_text()
        ports_py = (ROOT / "tools/muse/ports.py").read_text()
        avatar_py = (ROOT / "tools/muse/avatar.py").read_text()
        self.assertIn("corep4x) profile=m5stack-corep4x;", board_sh)
        self.assertIn('"corep4x": USJ', ports_py)
        self.assertIn('"M5Stack CoreP4X": "corep4x"', avatar_py)


if __name__ == "__main__":
    unittest.main()
