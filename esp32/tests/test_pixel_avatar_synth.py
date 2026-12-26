# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""デフォルト Built-in マスコット素体への自動“変身”生成（pixel_avatar_synth.c）および
64x64 ライブ描画（muse_personal_pixel.c）のホスト単体テスト。
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / 'main'
MUSE = ROOT / 'components/muse'

HARNESS = r'''
#include "muse_personal_pixel.h"
#include "muse_pixel_art.h"
#include "pixel_avatar_synth.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rgb565(unsigned r, unsigned g, unsigned b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static void draw_mascot(uint16_t *img, uint8_t *alpha, int w, int h,
                        bool antlers, uint16_t fur_col, uint16_t vest_col, uint16_t scarf_col) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = y * w + x;
            img[i] = rgb565(255, 255, 255);
            alpha[i] = 0;
            int dx = x - w / 2;
            if (antlers && y >= 14 && y <= 58 && ((abs(dx + 44) <= 7) || (abs(dx - 44) <= 7))) {
                img[i] = rgb565(216, 174, 96);
                alpha[i] = 255;
            }
            int dy = y - 126;
            if ((dx * dx) * 100 / (66 * 66) + (dy * dy) * 100 / (82 * 82) <= 100) {
                img[i] = fur_col;
                alpha[i] = 255;
                int dy_f = y - 98;
                if ((dx * dx) * 100 / (42 * 42) + (dy_f * dy_f) * 100 / (30 * 30) <= 100) {
                    img[i] = rgb565(242, 238, 228);
                    bool eye = (y >= 94 && y <= 102) && ((abs(dx + 18) <= 5) || (abs(dx - 18) <= 5));
                    if (eye) img[i] = rgb565(26, 22, 34);
                }
                if (y >= 128 && y <= 148) {
                    img[i] = (((x / 10) + (y / 10)) & 1) ? scarf_col : rgb565(245, 240, 236);
                }
                if (y > 148 && y <= 194) {
                    if (abs(dx) <= 24) {
                        bool tree = (y >= 158 && y <= 186) && (abs(dx) <= (y - 156) / 2);
                        img[i] = tree ? rgb565(32, 168, 92) : rgb565(246, 246, 248);
                    } else {
                        img[i] = vest_col;
                    }
                }
            }
        }
    }
}

static void verify_live_render(const muse_pixel_pack_t *pack, const char *label) {
    const int canvas = 320;
    size_t fb_px = (size_t)canvas * canvas;
    uint16_t *whole = malloc(fb_px * sizeof(uint16_t));
    uint16_t *strips = malloc(fb_px * sizeof(uint16_t));
    uint16_t *prev = malloc(fb_px * sizeof(uint16_t));
    assert(whole && strips && prev);

    muse_personal_pixel_set_background(0x000000);
    muse_personal_pixel_set_size(canvas);

    for (unsigned mode = 0; mode < MUSE_MODE_COUNT; mode++) {
        bool saw_motion = false;
        for (int step = 0; step < 3; step++) {
            muse_pose_t pose = {
                .mode = (muse_mode_t)mode,
                .t = 1.0f + (float)mode * 2.0f + (float)step * 0.3f,
                .mode_t = (float)step * 0.3f,
                .level = (mode == MUSE_MODE_SPEAKING || mode == MUSE_MODE_LISTENING) ? (0.25f + 0.35f * (float)step) : 0.0f,
                .happy = (mode == MUSE_MODE_IDLE && step == 2) ? 0.9f : 0.0f,
                .working = (mode == MUSE_MODE_THINKING && step == 2) ? 1.0f : 0.0f,
            };
            muse_personal_pixel_render(pack, &pose);
            muse_personal_pixel_scale(whole, canvas, 0, canvas - 1, 0, canvas - 1);
            for (int y = 0; y < canvas; y += 16) {
                int y1 = y + 15 < canvas ? y + 15 : canvas - 1;
                muse_personal_pixel_scale(strips + (size_t)y * canvas, canvas, 0, canvas - 1, y, y1);
            }
            assert(!memcmp(whole, strips, fb_px * sizeof(uint16_t)));
            if (step > 0 && memcmp(whole, prev, fb_px * sizeof(uint16_t)) != 0) {
                saw_motion = true;
            }
            memcpy(prev, whole, fb_px * sizeof(uint16_t));
        }
        assert(saw_motion);
    }

    free(whole);
    free(strips);
    free(prev);
    printf("PASS render %s (all %d modes + strip equivalence + motion)\n", label, MUSE_MODE_COUNT);
}

int main(void) {
    const int w = 240, h = 240;
    uint16_t *img = malloc((size_t)w * h * sizeof(uint16_t));
    uint8_t *alpha = malloc((size_t)w * h);
    assert(img && alpha);

    uint8_t key1[32], key2[32];
    for (int i = 0; i < 32; i++) {
        key1[i] = (uint8_t)(i + 1);
        key2[i] = (uint8_t)(0x80 + i);
    }

    /* ケース1: トナカイ角＋水色毛並み＋クリスマス衣装（マフラー・緑ベスト・ツリー） */
    draw_mascot(img, alpha, w, h, true,
                rgb565(132, 196, 224), rgb565(32, 180, 112), rgb565(220, 48, 52));
    size_t sz1 = 0;
    uint8_t *p1 = muse_pixel_synth_from_still(img, alpha, w, h, key1, &sz1, malloc, free);
    assert(p1 && sz1 == 64 + 32 * 2 + 64 * 64 * 2);

    muse_pixel_pack_t pk1;
    assert(muse_pixel_pack_parse(p1, sz1, &pk1));
    assert(muse_personal_pixel_is_style_pack(&pk1));
    muse_personal_sprite_meta_t m1;
    assert(muse_personal_sprite_read_meta(&pk1, &m1));
    assert((m1.flags & MUSE_TFLAG_HAS_CROWN) != 0);
    assert((m1.flags & MUSE_TFLAG_HAS_OUTFIT) != 0);
    assert(m1.crown_pixels >= 6);
    verify_live_render(&pk1, "day1_christmas_transform");

    /* ケース2: 翌日（角なし・紫衣装＋黄マフラー）に変身結果が切り替わることを確認 */
    draw_mascot(img, alpha, w, h, false,
                rgb565(132, 196, 224), rgb565(132, 68, 214), rgb565(244, 198, 56));
    size_t sz2 = 0;
    uint8_t *p2 = muse_pixel_synth_from_still(img, alpha, w, h, key2, &sz2, malloc, free);
    assert(p2 && sz2 == 64 + 32 * 2 + 64 * 64 * 2);

    muse_pixel_pack_t pk2;
    assert(muse_pixel_pack_parse(p2, sz2, &pk2));
    muse_personal_sprite_meta_t m2;
    assert(muse_personal_sprite_read_meta(&pk2, &m2));
    assert((m2.flags & MUSE_TFLAG_HAS_CROWN) == 0);
    assert((m2.flags & MUSE_TFLAG_HAS_OUTFIT) != 0);
    assert(memcmp(pk1.palette + 2 * MT_TEX_FIRST, pk2.palette + 2 * MT_TEX_FIRST, 16 * 2) != 0);
    verify_live_render(&pk2, "day2_purple_transform");

    free(p1);
    free(p2);
    free(img);
    free(alpha);
    return 0;
}
'''


class PixelAvatarSynthTests(unittest.TestCase):
    def test_builtin_mascot_transformation_synthesis_and_render(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            harness = tmp_path / 'harness.c'
            binary = tmp_path / 'test_synth'
            harness.write_text(HARNESS)
            cmd = [
                'cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                *sanitizer_flags(),
                f'-I{MAIN}', f'-I{MUSE}',
                str(harness),
                str(MAIN / 'pixel_avatar_synth.c'),
                str(MUSE / 'muse_personal_pixel.c'),
                str(MUSE / 'muse_pixel_art.c'),
                '-lm',
                '-o', str(binary),
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn('PASS render day1_christmas_transform', res.stdout)
            self.assertIn('PASS render day2_purple_transform', res.stdout)


if __name__ == '__main__':
    unittest.main()
