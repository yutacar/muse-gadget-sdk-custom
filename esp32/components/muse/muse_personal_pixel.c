/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "muse_personal_pixel.h"
#include "muse_speaking.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PW MUSE_PX_W
#define PH MUSE_PX_H
#define TAU 6.2831853f

/* 透明行（y=0, x=0..15, alpha=0）に格納する変身パック識別マジック（各値 < 32） */
static const uint8_t k_transform_magic[8] = { 29, 13, 27, 7, 23, 19, 11, 31 };

/* ライブ描画パレット（0..31: パック色、32..44: Built-in モード演出カラー） */
enum {
    FX_BG = 0,
    FX_AURA1 = 32,
    FX_AURA2,
    FX_SHADOW,
    FX_G0,
    FX_G1,
    FX_G2,
    FX_SPK,
    FX_ACC,
    FX_RIM,
    FX_HEART,
    FX_WHITE,
    FX_MOUTH,
    FX_TONGUE,
    FX_PAL_COUNT,
};

/* パーツマスク（外周 1px ハード輪郭と腕・頭飾りのシーム線を描画） */
enum {
    PART_NONE = 0,
    PART_BODY = 1,
    PART_FOOT = 2,
    PART_CROWN = 3,
    PART_PAW_L = 4,
    PART_PAW_R = 5,
};

typedef struct {
    float r;
    float g;
    float b;
} frgb_t;

typedef struct {
    uint32_t f[4];
    uint32_t acc;
} mode_scheme_t;

/* 標準 Built-in Pixel Muse と完全同一のモード別カラーテーマ */
static const mode_scheme_t k_schemes[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT]      = { { 0xffffff, 0xcfe0ff, 0x8fa8ff, 0x5a5fe0 }, 0xa9c0ff },
    [MUSE_MODE_IDLE]      = { { 0xf4e8ff, 0xc7a4ff, 0x9a6bff, 0x5b3fd9 }, 0xa77dff },
    [MUSE_MODE_LISTENING] = { { 0xe8faff, 0x8fdcff, 0x3fa2ff, 0x2a5bd7 }, 0x5cb8ff },
    [MUSE_MODE_THINKING]  = { { 0xffe6ff, 0xff9cf0, 0xd35bff, 0x7a2bd9 }, 0xe07bff },
    [MUSE_MODE_SPEAKING]  = { { 0xeafff4, 0x9ff5cf, 0x3fd9a0, 0x1f9a7a }, 0x6ff0bf },
    [MUSE_MODE_ERROR]     = { { 0xffd6d6, 0xff6b6b, 0xc7304a, 0x6b1a3a }, 0xff5c5c },
    [MUSE_MODE_OFF]       = { { 0xd8d4ff, 0x8f86d9, 0x5a4fb0, 0x2e2870 }, 0x7c72d0 },
};

static const mode_scheme_t k_working_scheme = {
    { 0xfff4dc, 0xffcf7a, 0xffa23f, 0xc9651f }, 0xffb54d
};

static const float k_bayer4[4][4] = {
    { 0.03125f, 0.53125f, 0.15625f, 0.65625f },
    { 0.78125f, 0.28125f, 0.90625f, 0.40625f },
    { 0.21875f, 0.71875f, 0.09375f, 0.59375f },
    { 0.96875f, 0.46875f, 0.84375f, 0.34375f },
};

static uint8_t s_fb[PW * PH];
static uint8_t s_part[PW * PH];
static uint8_t s_outline[PW * PH];
static uint16_t s_pal[FX_PAL_COUNT];
static uint16_t s_pal_dim[FX_PAL_COUNT];
static uint32_t s_bg_rgb;

/* まばたき・視線・発話ジェスチャー状態 */
static frgb_t s_scheme[5];
static bool s_scheme_init;
static float s_prev_t;
static bool s_time_init;
static float s_smooth_level;
static float s_blink_timer = 2.6f;
static float s_blink_phase;
static bool s_double_blink;
static float s_gaze_x, s_gaze_y;
static float s_gaze_tx, s_gaze_ty;
static float s_gaze_timer = 1.6f;
static uint32_t s_rng = 0x3f8c219du;
static muse_speaking_t s_speaking;

/* 画面サイズへのセルマップ（Built-in 同一の 0.72x ピクセルグリッド表現） */
static int s_out_px = 480;
static uint16_t s_map_x[MUSE_PIXEL_MAX_PX];
static uint16_t s_map_y[MUSE_PIXEL_MAX_PX];
static bool s_grid_lines = true;
static bool s_map_ready;

static float rand_f(void) {
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return (float)(s_rng & 0xffffu) / 65536.0f;
}

static inline frgb_t rgb565_to_f(uint16_t c) {
    unsigned r = (c >> 11) & 31u;
    unsigned g = (c >> 5) & 63u;
    unsigned b = c & 31u;
    return (frgb_t){
        (float)((r << 3) | (r >> 2)),
        (float)((g << 2) | (g >> 4)),
        (float)((b << 3) | (b >> 2)),
    };
}

static inline frgb_t hex_to_f(uint32_t c) {
    return (frgb_t){
        (float)((c >> 16) & 0xffu),
        (float)((c >> 8) & 0xffu),
        (float)(c & 0xffu),
    };
}

static inline frgb_t fmix(frgb_t a, frgb_t b, float t) {
    return (frgb_t){
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
    };
}

static inline frgb_t fscale(frgb_t a, float k) {
    return (frgb_t){ a.r * k, a.g * k, a.b * k };
}

static inline uint16_t f_to_565(frgb_t c) {
    int r = (int)(c.r + 0.5f);
    int g = (int)(c.g + 0.5f);
    int b = (int)(c.b + 0.5f);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void set_px(int x, int y, uint8_t col) {
    if ((unsigned)x < PW && (unsigned)y < PH) s_fb[y * PW + x] = col;
}

static inline void set_part_px(int x, int y, uint8_t col, uint8_t part) {
    if ((unsigned)x < PW && (unsigned)y < PH) {
        int i = y * PW + x;
        s_fb[i] = col;
        s_part[i] = part;
    }
}

void muse_personal_sprite_encode_row(const muse_personal_sprite_meta_t *meta, uint8_t row_indices[16]) {
    memcpy(row_indices, k_transform_magic, 8u);
    row_indices[8] = 4u; /* バージョン4（Built-in マスコット素体変身モード） */
    row_indices[9] = meta->flags & 31u;
    row_indices[10] = meta->crown_pixels & 31u;
    row_indices[11] = meta->outfit_top & 31u;
    row_indices[12] = meta->outfit_bot & 31u;
    row_indices[13] = 0u;
    row_indices[14] = 0u;
    unsigned sum = 0;
    for (int i = 8; i <= 14; i++) sum += row_indices[i];
    row_indices[15] = (uint8_t)((sum ^ 0x1au) & 31u);
}

bool muse_personal_sprite_read_meta(const muse_pixel_pack_t *pack, muse_personal_sprite_meta_t *out) {
    if (!pack || !out || pack->format != 1 || pack->width != PW || pack->height != PH ||
        pack->colors != MUSE_PSPRITE_COLORS || !pack->palette || !pack->indices || !pack->alpha) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        if (pack->alpha[i] != 0u || pack->indices[i] != k_transform_magic[i]) return false;
    }
    for (int i = 8; i < 16; i++) {
        if (pack->alpha[i] != 0u) return false;
    }
    if (pack->indices[8] != 4u) return false;
    unsigned sum = 0;
    for (int i = 8; i <= 14; i++) sum += pack->indices[i];
    if (pack->indices[15] != (uint8_t)((sum ^ 0x1au) & 31u)) return false;

    out->flags = pack->indices[9];
    out->crown_pixels = pack->indices[10];
    out->outfit_top = pack->indices[11];
    out->outfit_bot = pack->indices[12];
    if (out->outfit_bot <= out->outfit_top || out->outfit_bot >= MUSE_OUTFIT_H) {
        out->outfit_top = 0;
        out->outfit_bot = MUSE_OUTFIT_H - 1;
    }
    return true;
}

bool muse_personal_pixel_is_style_pack(const muse_pixel_pack_t *pack) {
    muse_personal_sprite_meta_t tmp;
    return muse_personal_sprite_read_meta(pack, &tmp);
}

void muse_personal_pixel_set_background(uint32_t rgb) {
    s_bg_rgb = rgb & 0xffffffu;
}

static void rebuild_scale_map(int px) {
    if (px < 16) px = 16;
    if (px > MUSE_PIXEL_MAX_PX) px = MUSE_PIXEL_MAX_PX;
    s_out_px = px;
    s_grid_lines = (px / PW) >= 3;
    for (int i = 0; i < px; i++) {
        uint16_t cell_x = (uint16_t)(i * PW / px);
        uint16_t next_x = (uint16_t)(((i + 1) * PW) / px);
        s_map_x[i] = cell_x | ((s_grid_lines && (i + 1 == px || next_x != cell_x)) ? 0x8000u : 0u);
        uint16_t cell_y = (uint16_t)(i * PH / px);
        uint16_t next_y = (uint16_t)(((i + 1) * PH) / px);
        s_map_y[i] = cell_y | ((s_grid_lines && (i + 1 == px || next_y != cell_y)) ? 0x8000u : 0u);
    }
    s_map_ready = true;
}

void muse_personal_pixel_set_size(int px) {
    if (!s_map_ready || px != s_out_px) rebuild_scale_map(px);
}

static uint8_t shade4(float light, int x, int y, uint8_t d, uint8_t m, uint8_t l, uint8_t h) {
    float v = clampf(light, 0.0f, 1.0f) * 3.0f;
    int step = (int)floorf(v + k_bayer4[y & 3][x & 3] - 0.5f);
    if (step <= 0) return d;
    if (step == 1) return m;
    if (step == 2) return l;
    return h;
}

static uint8_t shade3(float light, int x, int y, uint8_t d, uint8_t m, uint8_t l) {
    float v = clampf(light, 0.0f, 1.0f) * 2.0f;
    int step = (int)floorf(v + k_bayer4[y & 3][x & 3] - 0.5f);
    if (step <= 0) return d;
    if (step == 1) return m;
    return l;
}

/* Built-in マスコットのもふもふちいさな手（回転楕円＋Bayer陰影） */
static void draw_paw(float px0, float py0, float angle, float len, float rx, float ry, uint8_t part) {
    float ca = cosf(angle), sa = sinf(angle);
    float cx = px0 + ca * len * 0.55f;
    float cy = py0 + sa * len * 0.55f;
    float bound = (rx > ry ? rx : ry) + len * 0.6f + 2.0f;
    int x0 = (int)floorf(cx - bound), x1 = (int)ceilf(cx + bound);
    int y0 = (int)floorf(cy - bound), y1 = (int)ceilf(cy + bound);
    if (x0 < 2) x0 = 2;
    if (x1 > PW - 3) x1 = PW - 3;
    if (y0 < 2) y0 = 2;
    if (y1 > PH - 3) y1 = PH - 3;

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x + 0.5f - cx;
            float dy = (float)y + 0.5f - cy;
            float u = (dx * ca + dy * sa) / rx;
            float v = (-dx * sa + dy * ca) / ry;
            if (u * u + v * v <= 1.0f) {
                float lit = 0.65f - 0.25f * u - 0.28f * v;
                uint8_t col = (lit > 0.42f + k_bayer4[y & 3][x & 3] * 0.35f) ? MT_PAW_M : MT_PAW_D;
                set_part_px(x, y, col, part);
            }
        }
    }
}

static void draw_sparkle(int cx, int cy, int rad, uint8_t col_main, uint8_t col_core) {
    set_px(cx, cy, col_core);
    for (int d = 1; d <= rad; d++) {
        set_px(cx - d, cy, col_main);
        set_px(cx + d, cy, col_main);
        set_px(cx, cy - d, col_main);
        set_px(cx, cy + d, col_main);
    }
}

static void stamp_bitmap(int ox, int oy, const char *const *rows, int h, uint8_t c_main, uint8_t c_hi) {
    for (int ry = 0; ry < h; ry++) {
        const char *row = rows[ry];
        for (int rx = 0; row[rx]; rx++) {
            if (row[rx] == '#') set_px(ox + rx, oy + ry, c_main);
            else if (row[rx] == 'o') set_px(ox + rx, oy + ry, c_hi);
        }
    }
}

static void update_palette(const muse_pixel_pack_t *pack, const muse_pose_t *pose, float dt) {
    muse_mode_t mode = pose->mode < MUSE_MODE_COUNT ? pose->mode : MUSE_MODE_IDLE;
    const mode_scheme_t *target = (mode == MUSE_MODE_THINKING && pose->working > 0.5f)
                                ? &k_working_scheme
                                : &k_schemes[mode];
    frgb_t tgt[5];
    for (int i = 0; i < 4; i++) tgt[i] = hex_to_f(target->f[i]);
    tgt[4] = hex_to_f(target->acc);

    float k = s_scheme_init ? 1.0f - expf(-dt * 7.0f) : 1.0f;
    for (int i = 0; i < 5; i++) {
        s_scheme[i] = s_scheme_init ? fmix(s_scheme[i], tgt[i], k) : tgt[i];
    }
    s_scheme_init = true;

    frgb_t bg = hex_to_f(s_bg_rgb);
    frgb_t acc = s_scheme[4];

    frgb_t pal[FX_PAL_COUNT];
    pal[FX_BG] = bg;
    for (int i = 1; i < MUSE_PSPRITE_COLORS; i++) {
        uint16_t raw = (uint16_t)((unsigned)pack->palette[2 * i] |
                                  ((unsigned)pack->palette[2 * i + 1] << 8));
        pal[i] = rgb565_to_f(raw);
    }

    pal[FX_AURA1] = fmix(bg, acc, 0.18f);
    pal[FX_AURA2] = fmix(bg, acc, 0.36f);
    pal[FX_SHADOW] = fmix(bg, hex_to_f(0x140e20), 0.72f);
    pal[FX_G0] = s_scheme[0];
    pal[FX_G1] = s_scheme[1];
    pal[FX_G2] = s_scheme[2];
    pal[FX_ACC] = acc;
    pal[FX_SPK] = fmix(acc, hex_to_f(0xffffff), 0.45f);
    pal[FX_RIM] = fmix(pal[MT_FUR_L], acc, 0.46f);
    pal[FX_HEART] = hex_to_f(0xff4f8b);
    pal[FX_WHITE] = hex_to_f(0xffffff);
    pal[FX_MOUTH] = hex_to_f(0x3a1f1a);
    pal[FX_TONGUE] = hex_to_f(0xec6e84);

    float dim_all = 1.0f;
    if (mode == MUSE_MODE_OFF) {
        dim_all = clampf(1.0f - pose->mode_t * 0.65f, 0.28f, 1.0f);
    }

    for (int i = 0; i < FX_PAL_COUNT; i++) {
        frgb_t c = (i == FX_BG) ? pal[i] : fmix(bg, pal[i], dim_all);
        s_pal[i] = f_to_565(c);
        /* Built-in Pixel Muse と同じ 0.72x ピクセルグリッド線 */
        frgb_t d = (i == FX_BG) ? c : fscale(c, 0.72f);
        s_pal_dim[i] = f_to_565(d);
    }
}

void muse_personal_pixel_render(const muse_pixel_pack_t *pack, const muse_pose_t *pose) {
    muse_personal_sprite_meta_t meta;
    if (!pose || !muse_personal_sprite_read_meta(pack, &meta)) return;

    float dt = 0.04f;
    if (s_time_init) {
        dt = pose->t - s_prev_t;
        if (dt < 0.0f || dt > 0.2f) dt = 0.04f;
    }
    s_prev_t = pose->t;
    s_time_init = true;

    muse_mode_t mode = pose->mode < MUSE_MODE_COUNT ? pose->mode : MUSE_MODE_IDLE;
    bool working = (mode == MUSE_MODE_THINKING && pose->working > 0.5f);
    float happy = (mode == MUSE_MODE_ERROR) ? 0.0f : clampf(pose->happy, 0.0f, 1.0f);

    float lvl = clampf(pose->level, 0.0f, 1.0f);
    s_smooth_level += (lvl - s_smooth_level) * (1.0f - expf(-dt * 18.0f));
    muse_speaking_update(&s_speaking, mode == MUSE_MODE_SPEAKING, dt, pose->mode_t, s_smooth_level);

    /* Built-in と同じ自然なまばたき（2.2〜5.2秒＋ときどき2連続） */
    if (s_blink_phase > 0.0f) {
        s_blink_phase -= dt / 0.16f;
        if (s_blink_phase <= 0.0f) {
            s_blink_phase = 0.0f;
            if (s_double_blink) {
                s_double_blink = false;
                s_blink_timer = 0.10f;
            } else {
                s_blink_timer = 2.2f + rand_f() * 3.0f;
            }
        }
    } else {
        s_blink_timer -= dt;
        if (s_blink_timer <= 0.0f) {
            s_blink_phase = 1.0f;
            s_double_blink = (rand_f() < 0.22f);
        }
    }
    bool eye_closed = (s_blink_phase > 0.25f) ||
                      (mode == MUSE_MODE_BOOT && pose->mode_t < 0.85f) ||
                      (mode == MUSE_MODE_OFF);

    /* Built-in と同じきょろきょろ視線移動 */
    s_gaze_timer -= dt;
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_ERROR) {
        s_gaze_tx = 0.0f;
        s_gaze_ty = 0.0f;
    } else if (working) {
        s_gaze_tx = sinf(pose->t * 5.0f) * 0.9f;
        s_gaze_ty = 0.9f;
    } else if (mode == MUSE_MODE_THINKING) {
        s_gaze_tx = sinf(pose->t * 1.6f) * 1.5f;
        s_gaze_ty = -0.9f;
    } else if (mode == MUSE_MODE_SPEAKING) {
        s_gaze_tx = s_speaking.gaze * 1.3f;
        s_gaze_ty = s_speaking.nod * 0.6f;
    } else if (s_gaze_timer <= 0.0f) {
        s_gaze_tx = (rand_f() - 0.5f) * 2.4f;
        s_gaze_ty = (rand_f() - 0.5f) * 1.3f;
        s_gaze_timer = 1.2f + rand_f() * 2.4f;
    }
    float gk = 1.0f - expf(-dt * 14.0f);
    s_gaze_x += (s_gaze_tx - s_gaze_x) * gk;
    s_gaze_y += (s_gaze_ty - s_gaze_y) * gk;

    update_palette(pack, pose, dt);

    memset(s_fb, FX_BG, sizeof(s_fb));
    memset(s_part, PART_NONE, sizeof(s_part));

    /* Built-in マスコットのぷっくり弾む全身モーション */
    float breath = sinf(pose->t * TAU / 3.0f);
    float sx = 1.0f + 0.032f * breath;
    float sy = 1.0f - 0.028f * breath;
    float cx = 32.0f;
    float bob = sinf(pose->t * TAU / 2.5f) * 0.9f;
    float lean = 0.0f;

    if (mode == MUSE_MODE_BOOT) {
        float p = clampf(pose->mode_t / 0.6f, 0.0f, 1.0f);
        float ease = 1.0f - (1.0f - p) * (1.0f - p);
        sy *= 0.65f + 0.35f * ease;
        sx *= 1.24f - 0.24f * ease;
        bob = (1.0f - ease) * 4.5f;
    } else if (mode == MUSE_MODE_THINKING) {
        lean = working ? 0.0f : sinf(pose->t * 1.6f) * 1.6f;
        bob = sinf(pose->t * 3.0f) * 0.7f;
    } else if (mode == MUSE_MODE_SPEAKING) {
        float talk_lvl = s_smooth_level > 0.06f ? s_smooth_level : 0.35f;
        bob = -talk_lvl * 1.5f - fabsf(sinf(pose->t * 7.8f)) * 0.7f;
        lean = s_speaking.gaze * 1.2f;
        sy *= 1.0f + talk_lvl * 0.03f;
    } else if (mode == MUSE_MODE_ERROR) {
        if (pose->mode_t < 0.65f) {
            cx += sinf(pose->mode_t * 36.0f) * (1.0f - pose->mode_t / 0.65f) * 2.8f;
        }
        bob = 0.0f;
    } else if (mode == MUSE_MODE_OFF) {
        bob = clampf(pose->mode_t * 1.3f, 0.0f, 2.0f);
    }

    if (happy > 0.02f) {
        float hop = fabsf(sinf(pose->t * 9.8f)) * happy;
        bob -= hop * 4.4f;
        sy *= 1.0f + hop * 0.09f;
        sx *= 1.0f - hop * 0.06f;
        lean += sinf(pose->t * 13.0f) * 1.2f * happy;
    }

    /* 1. Built-in 同一の 4x4 Bayer ディザオーラ */
    float aura_r = 25.5f + sinf(pose->t * 2.2f) * 1.8f + s_smooth_level * 3.5f;
    for (int y = 2; y < PH - 2; y++) {
        for (int x = 2; x < PW - 2; x++) {
            float dx = (float)x + 0.5f - cx;
            float dy = (float)y + 0.5f - 34.0f;
            float d = sqrtf(dx * dx + dy * dy);
            if (d < aura_r) {
                float strength = 1.0f - d / aura_r;
                float b = k_bayer4[y & 3][x & 3];
                if (strength > 0.50f + b * 0.36f) set_px(x, y, FX_AURA2);
                else if (strength > 0.20f + b * 0.36f) set_px(x, y, FX_AURA1);
            }
        }
    }

    /* 聞き取り・発話時の点線リング＆左右グローバー（添付写真のテイスト） */
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        for (int r_i = 0; r_i < 2; r_i++) {
            float phase = fmodf(pose->t * 0.85f + (float)r_i * 0.5f, 1.0f);
            float rad = 20.0f + phase * (9.0f + s_smooth_level * 4.5f);
            int steps = 28;
            for (int k = 0; k < steps; k++) {
                if ((k & 1) != 0) continue;
                float a = (float)k * TAU / (float)steps + pose->t * 0.4f;
                set_px((int)(cx + cosf(a) * rad), (int)(34.0f + sinf(a) * rad),
                       phase < 0.55f ? FX_G1 : FX_G2);
            }
        }
    }

    /* 2. 足元のディザ影（y=56..60） */
    float sh_rx = (13.5f - clampf(-bob, 0.0f, 4.5f) * 0.9f) * sx;
    for (int y = 55; y <= 60; y++) {
        for (int x = 13; x <= 51; x++) {
            float dx = ((float)x + 0.5f - cx) / sh_rx;
            float dy = ((float)y + 0.5f - 57.5f) / 2.3f;
            float d = dx * dx + dy * dy;
            if (d < 1.0f && (1.0f - d) > k_bayer4[y & 3][x & 3] * 0.72f + 0.14f) {
                set_px(x, y, FX_SHADOW);
            }
        }
    }

    /* 3. 背後キラキラ */
    for (int i = 0; i < 3; i++) {
        float a = pose->t * (mode == MUSE_MODE_THINKING ? 1.8f : 0.9f) + (float)i * (TAU / 3.0f);
        if (sinf(a) < 0.0f) {
            int spx = (int)(cx + cosf(a) * 24.5f);
            int spy = (int)(32.0f + sinf(a * 2.0f) * 9.5f);
            if (mode != MUSE_MODE_BOOT || pose->mode_t > 0.25f * (float)(i + 1)) {
                draw_sparkle(spx, spy, 1, FX_SPK, FX_WHITE);
            }
        }
    }

    /* Built-in マスコット素体の中心座標（頭飾りスペースを上に確保：頭頂 y≈15, 足元 y≈55） */
    bool has_crown = (meta.flags & MUSE_TFLAG_HAS_CROWN) != 0;
    bool has_outfit = (meta.flags & MUSE_TFLAG_HAS_OUTFIT) != 0;
    float feet_y = 55.5f + bob;
    float dome_rx = 14.8f * sx;
    float dome_ry = (has_crown ? 19.0f : 20.5f) * sy;
    float body_cy = feet_y - dome_ry * 0.96f;
    float head_cx = cx + lean;

    /* 4. ちょこんと出た2本の足（Built-in マスコット風） */
    for (int side = -1; side <= 1; side += 2) {
        float fx = cx + (float)side * 6.0f * sx;
        float fy = feet_y - 1.5f;
        for (int y = (int)(fy - 3); y <= (int)(fy + 3); y++) {
            for (int x = (int)(fx - 4); x <= (int)(fx + 4); x++) {
                float dx = ((float)x + 0.5f - fx) / 3.4f;
                float dy = ((float)y + 0.5f - fy) / 2.2f;
                if (dx * dx + dy * dy <= 1.0f) {
                    set_part_px(x, y, MT_FOOT, PART_FOOT);
                }
            }
        }
    }

    /* 5. Built-in ぷっくりスーパー楕円マスコット本体（毛並みフード＋顔パネル＋今日の衣装テクスチャ） */
    float face_cx = head_cx + s_gaze_x * 0.35f;
    float face_cy = body_cy - dome_ry * 0.34f + s_gaze_y * 0.25f;
    float face_rx = 9.8f * sx;
    float face_ry = 6.9f * sy;
    float outfit_y_start = face_cy + face_ry * 0.90f;
    float outfit_y_end = feet_y - 2.5f;

    int y0 = (int)floorf(body_cy - dome_ry - 2.0f);
    int y1 = (int)ceilf(feet_y);
    if (y0 < 2) y0 = 2;
    if (y1 > PH - 3) y1 = PH - 3;

    for (int y = y0; y <= y1; y++) {
        float ny = ((float)y + 0.5f - body_cy) / dome_ry;
        if (ny < -1.02f || ny > 1.02f) continue;
        /* 上ほど頭傾きに追従、下に向かって少しぽってりする Built-in シルエット */
        float row_cx = cx + lean * clampf((0.5f - ny) * 0.85f, 0.0f, 1.0f);
        float swell = (ny > 0.0f) ? (1.0f + 0.07f * ny) : (1.0f - 0.05f * (-ny));
        float rw = dome_rx * swell;
        int x0 = (int)floorf(row_cx - rw - 1.0f);
        int x1 = (int)ceilf(row_cx + rw + 1.0f);
        if (x0 < 2) x0 = 2;
        if (x1 > PW - 3) x1 = PW - 3;

        for (int x = x0; x <= x1; x++) {
            float nx = ((float)x + 0.5f - row_cx) / rw;
            float p_exp = (ny < 0.0f) ? 2.6f : 3.2f;
            float r_pow = powf(fabsf(nx), p_exp) + powf(fabsf(ny), p_exp);
            if (r_pow > 1.0f) continue;

            /* まずはもふもふ毛並みフードを Built-in 風 Bayer 陰影で塗る */
            float light = 0.64f - 0.34f * nx - 0.30f * ny;
            /* 位置固定の微細もふもふ質感ハッシュ（動かしてもチラつかない） */
            unsigned h_tex = (unsigned)((x * 73 + y * 151) ^ (x * 19));
            light += ((float)(h_tex & 7u) - 3.5f) * 0.015f;
            uint8_t col = shade4(light, x, y, MT_FUR_D, MT_FUR_M, MT_FUR_L, MT_FUR_H);

            /* 顔パネルの内側（楕円＋柔らかいフード境界） */
            float fnx = ((float)x + 0.5f - face_cx) / face_rx;
            float fny = ((float)y + 0.5f - face_cy) / face_ry;
            float fd = powf(fabsf(fnx), 2.5f) + powf(fabsf(fny), 2.5f);
            if (fd <= 1.0f) {
                float fl = 0.72f - 0.22f * fnx - 0.24f * fny;
                col = shade3(fl, x, y, MT_FACE_D, MT_FACE_M, MT_FACE_L);
                if (fd > 0.84f && fny < 0.4f) col = MT_OUT_SOFT;
            } else if (has_outfit && (float)y >= outfit_y_start && (float)y <= outfit_y_end) {
                /* 今日の My Muse 衣装テクスチャ（マフラー・ベスト・ツリー模様など）をお腹にフィット！ */
                float u = (nx * 0.5f + 0.5f);
                float v = ((float)y - outfit_y_start) / (outfit_y_end - outfit_y_start + 0.01f);
                int tx = (int)floorf(u * (float)MUSE_OUTFIT_W);
                int ty = (int)meta.outfit_top + (int)floorf(v * (float)(meta.outfit_bot - meta.outfit_top + 1));
                if (tx >= 0 && tx < MUSE_OUTFIT_W && ty >= 0 && ty < MUSE_OUTFIT_H) {
                    int si = (MUSE_OUTFIT_Y0 + ty) * PW + (MUSE_OUTFIT_X0 + tx);
                    if (pack->alpha[si] >= 128u && pack->indices[si] > 0u && pack->indices[si] < MUSE_PSPRITE_COLORS) {
                        col = pack->indices[si];
                    }
                }
            }

            /* Built-in 風の左上リムライト */
            if (r_pow > 0.82f && nx < -0.22f && ny < 0.25f) {
                col = FX_RIM;
            }
            set_part_px(x, y, col, PART_BODY);
        }
    }

    /* 6. My Muse から抽出した頭飾り（角・耳飾り・帽子）を頭ドームのカーブへぴったり密着配置 */
    if (has_crown) {
        bool crown_front = (meta.flags & MUSE_TFLAG_CROWN_FRONT) != 0;
        /* 頭頂ドームのカーブ（y≈21〜24）に付け根が自然に差し込まれる高さへ配置 */
        int crown_dy = (int)roundf((body_cy - dome_ry) - 9.0f);
        int crown_dx = (int)roundf(head_cx - 32.0f);
        int head_center_x = (int)roundf(head_cx);
        int face_top_limit = (int)floorf(face_cy - face_ry) - 1;

        for (int cx_i = 0; cx_i < MUSE_CROWN_W; cx_i++) {
            int sx_src = MUSE_CROWN_X0 + cx_i;
            int last_y = -1;
            int last_x = -1;
            uint8_t last_col = 0;
            for (int cy_i = 0; cy_i < MUSE_CROWN_H; cy_i++) {
                int sy_src = MUSE_CROWN_Y0 + cy_i;
                int si = sy_src * PW + sx_src;
                if (pack->alpha[si] < 128u || pack->indices[si] == 0u || pack->indices[si] >= MUSE_PSPRITE_COLORS) {
                    continue;
                }
                int dx = sx_src + crown_dx;
                int dy = sy_src + crown_dy;
                if ((unsigned)dx >= PW || (unsigned)dy >= PH) continue;
                int di = dy * PW + dx;
                /* 角・耳飾りはフード後ろに差し込み、帽子は額の上（顔パネルより上）へ手前重ね */
                bool can_draw = (s_part[di] == PART_NONE) || (crown_front && dy < face_top_limit);
                if (can_draw) {
                    set_part_px(dx, dy, pack->indices[si], PART_CROWN);
                }
                last_x = dx;
                last_y = dy;
                last_col = pack->indices[si];
            }
            /* 付け根と頭ドームの間に 1〜5px の隙間が残る場合は、頭中心方向へ自然に繋いで浮きをゼロにする */
            if (last_y >= 0 && last_col > 0) {
                int step_in = (last_x < head_center_x) ? 1 : ((last_x > head_center_x) ? -1 : 0);
                int bx = last_x;
                int by = last_y + 1;
                for (int bridge = 0; bridge < 6 && by < PH - 2; bridge++, by++) {
                    if ((unsigned)bx >= PW) break;
                    if (s_part[by * PW + bx] == PART_BODY) break;
                    set_part_px(bx, by, last_col, PART_CROWN);
                    if (bx != head_center_x && ((bridge & 1) == 1)) {
                        int nx = bx + step_in;
                        if ((unsigned)nx < PW && s_part[by * PW + nx] == PART_BODY) break;
                        bx = nx;
                    }
                }
            }
        }
    }

    /* 7. Built-in そのままのファニーで生き生きした表情（目・眉・チーク・ピンク鼻＆口パク） */
    int fx = (int)roundf(face_cx);
    int fy = (int)roundf(face_cy);
    int edx = 4;
    int gx_off = (int)roundf(clampf(s_gaze_x * 0.65f, -1.0f, 1.0f));
    int gy_off = (int)roundf(clampf(s_gaze_y * 0.55f, -1.0f, 1.0f));

    /* ほっぺのチーク */
    for (int side = -1; side <= 1; side += 2) {
        int bx = fx + side * (edx + 2);
        set_px(bx, fy + 2, MT_BLUSH);
        if (happy > 0.1f || mode == MUSE_MODE_SPEAKING) {
            set_px(bx + side, fy + 2, MT_BLUSH);
            set_px(bx, fy + 3, MT_BLUSH);
        }
    }

    /* 両目 */
    for (int side = -1; side <= 1; side += 2) {
        int ex = fx + side * edx;
        int ey = fy - 1;
        if (mode == MUSE_MODE_ERROR) {
            set_px(ex - 1, ey - 1, MT_EYE);
            set_px(ex + 1, ey - 1, MT_EYE);
            set_px(ex,     ey,     MT_EYE);
            set_px(ex - 1, ey + 1, MT_EYE);
            set_px(ex + 1, ey + 1, MT_EYE);
        } else if (happy > 0.15f) {
            set_px(ex - 1, ey + 1, MT_EYE);
            set_px(ex,     ey,     MT_EYE);
            set_px(ex + 1, ey + 1, MT_EYE);
        } else if (eye_closed) {
            set_px(ex - 1, ey + 1, MT_EYE);
            set_px(ex,     ey + 1, MT_EYE);
            set_px(ex + 1, ey + 1, MT_EYE);
        } else if (mode == MUSE_MODE_LISTENING) {
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    set_px(ex + dx, ey + dy, MT_EYE);
                }
            }
            set_px(ex - 1, ey - 1, FX_WHITE);
            set_px(ex + 1, ey + 1, FX_G0);
        } else {
            /* 添付写真＆Built-in の可愛いビーズ目（2x2〜3x2＋白ハイライト） */
            set_px(ex - 1 + gx_off, ey + gy_off,     MT_EYE);
            set_px(ex + gx_off,     ey + gy_off,     MT_EYE);
            set_px(ex - 1 + gx_off, ey + 1 + gy_off, MT_EYE);
            set_px(ex + gx_off,     ey + 1 + gy_off, MT_EYE);
            set_px(ex - 1 + gx_off, ey + gy_off,     FX_WHITE);
        }
        /* 眉 */
        if (mode == MUSE_MODE_LISTENING) {
            set_px(ex - 1, ey - 3, MT_OUT);
            set_px(ex,     ey - 3, MT_OUT);
        } else if (mode == MUSE_MODE_THINKING && !working) {
            int tilt = (side < 0) ? 0 : -1;
            set_px(ex - 1, ey - 2 + tilt, MT_OUT);
            set_px(ex,     ey - 2 + tilt, MT_OUT);
        }
    }

    /* ちょこんとしたピンク鼻＆口（発話時は音量連動でパクパク開閉！） */
    int my = fy + 2;
    if (mode == MUSE_MODE_ERROR) {
        set_px(fx - 1, my + 1, FX_MOUTH);
        set_px(fx,     my,     FX_MOUTH);
        set_px(fx + 1, my + 1, FX_MOUTH);
    } else if (happy > 0.15f) {
        set_px(fx - 2, my,     FX_MOUTH);
        set_px(fx + 2, my,     FX_MOUTH);
        set_px(fx - 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 1, FX_TONGUE);
        set_px(fx + 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 2, FX_TONGUE);
    } else if (mode == MUSE_MODE_SPEAKING) {
        float open = s_speaking.mouth > 0.06f ? s_speaking.mouth : s_smooth_level;
        set_px(fx, my - 1, MT_NOSE);
        if (open > 0.40f) {
            set_px(fx - 1, my,     FX_MOUTH);
            set_px(fx,     my,     FX_MOUTH);
            set_px(fx + 1, my,     FX_MOUTH);
            set_px(fx - 1, my + 1, FX_MOUTH);
            set_px(fx,     my + 1, FX_TONGUE);
            set_px(fx + 1, my + 1, FX_MOUTH);
            set_px(fx,     my + 2, FX_MOUTH);
        } else if (open > 0.15f) {
            set_px(fx - 1, my + 1, FX_MOUTH);
            set_px(fx,     my + 1, FX_TONGUE);
            set_px(fx + 1, my + 1, FX_MOUTH);
        } else {
            set_px(fx - 1, my + 1, FX_MOUTH);
            set_px(fx,     my + 1, FX_MOUTH);
            set_px(fx + 1, my + 1, FX_MOUTH);
        }
    } else if (mode == MUSE_MODE_LISTENING) {
        set_px(fx,     my,     FX_MOUTH);
        set_px(fx - 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 1, FX_TONGUE);
        set_px(fx + 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 2, FX_MOUTH);
    } else if (mode == MUSE_MODE_THINKING) {
        set_px(fx,     my - 1, MT_NOSE);
        set_px(fx - 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 1, FX_MOUTH);
        set_px(fx + 1, my,     FX_MOUTH);
    } else {
        /* 添付写真の可愛いちいさなピンク鼻＆口 */
        set_px(fx,     my,     MT_NOSE);
        set_px(fx - 1, my + 1, FX_MOUTH);
        set_px(fx,     my + 1, FX_TONGUE);
        set_px(fx + 1, my + 1, FX_MOUTH);
    }

    /* 8. Built-in 風のちいさな両手（衣装の手前で可愛くジェスチャー！） */
    float paw_y = body_cy + dome_ry * 0.06f;
    float l_px = cx - dome_rx * 0.90f + lean * 0.3f;
    float r_px = cx + dome_rx * 0.90f + lean * 0.3f;
    float l_ang = 2.15f + sinf(pose->t * 2.4f) * 0.18f;
    float r_ang = 0.99f - sinf(pose->t * 2.4f) * 0.18f;

    if (happy > 0.02f) {
        float wig = sinf(pose->t * 15.0f) * 0.38f * happy;
        l_ang = -2.25f + wig;
        r_ang = -0.89f - wig;
    } else if (mode == MUSE_MODE_LISTENING) {
        l_ang = -2.18f - s_smooth_level * 0.18f;
        r_ang = -0.96f + s_smooth_level * 0.18f;
    } else if (working) {
        float tap = sinf(pose->t * 18.0f) * 0.25f;
        l_ang = 0.72f + tap;
        r_ang = 2.42f - tap;
    } else if (mode == MUSE_MODE_THINKING) {
        l_ang = 2.20f;
        r_ang = -1.60f + sinf(pose->t * 2.0f) * 0.10f;
    } else if (mode == MUSE_MODE_SPEAKING) {
        l_ang = 2.15f - s_speaking.lift[0] * 1.45f;
        r_ang = 0.99f + s_speaking.lift[1] * 1.45f;
    } else if (mode == MUSE_MODE_OFF) {
        l_ang = 2.20f;
        r_ang = -1.00f + sinf(pose->t * 12.0f) * 0.45f;
    }
    draw_paw(l_px, paw_y, l_ang, 4.8f, 3.6f, 2.7f, PART_PAW_L);
    draw_paw(r_px, paw_y, r_ang, 4.8f, 3.6f, 2.7f, PART_PAW_R);

    /* 9. Built-in 同一の 1px 外周ハード輪郭線＋腕の境界シーム */
    memset(s_outline, 0, sizeof(s_outline));
    for (int y = 1; y < PH - 1; y++) {
        for (int x = 1; x < PW - 1; x++) {
            int i = y * PW + x;
            uint8_t p = s_part[i];
            if (p == PART_NONE) {
                if (s_part[i - 1] || s_part[i + 1] || s_part[i - PW] || s_part[i + PW]) {
                    s_outline[i] = MT_OUT;
                }
            } else if (p == PART_BODY) {
                /* 腕が体に重なる境界にシーム線を入れて手を目立たせる */
                if (s_part[i - 1] == PART_PAW_L || s_part[i + 1] == PART_PAW_L ||
                    s_part[i - PW] == PART_PAW_L || s_part[i + PW] == PART_PAW_L ||
                    s_part[i - 1] == PART_PAW_R || s_part[i + 1] == PART_PAW_R ||
                    s_part[i - PW] == PART_PAW_R || s_part[i + PW] == PART_PAW_R) {
                    s_outline[i] = MT_OUT_SOFT;
                }
            }
        }
    }
    for (int i = 0; i < PW * PH; i++) {
        if (s_outline[i]) s_fb[i] = s_outline[i];
    }

    /* 10. 左右のグローバー（写真のように聞き取り・発話時に両脇で光る縦バー） */
    if (mode == MUSE_MODE_LISTENING || mode == MUSE_MODE_SPEAKING) {
        int bar_h = 3 + (int)roundf((s_smooth_level > 0.08f ? s_smooth_level : (0.4f + 0.35f * sinf(pose->t * 7.0f))) * 7.0f);
        int bar_cy = 32;
        for (int dy = -bar_h / 2; dy <= bar_h / 2; dy++) {
            uint8_t col = (dy == -bar_h / 2 || dy == bar_h / 2) ? FX_G0 : FX_ACC;
            set_px(11, bar_cy + dy, col);
            set_px(53, bar_cy + dy, col);
        }
    }

    /* 11. 前面キラキラ＆状態アイコン */
    for (int i = 0; i < 3; i++) {
        float a = pose->t * (mode == MUSE_MODE_THINKING ? 1.8f : 0.9f) + (float)i * (TAU / 3.0f);
        if (sinf(a) >= 0.0f) {
            int spx = (int)(cx + cosf(a) * 25.0f);
            int spy = (int)(28.0f + sinf(a * 2.0f) * 8.5f);
            if (mode != MUSE_MODE_BOOT || pose->mode_t > 0.25f * (float)(i + 1)) {
                draw_sparkle(spx, spy, (i == 0) ? 2 : 1, FX_SPK, FX_WHITE);
            }
        }
    }

    if (happy > 0.08f) {
        static const char *const k_heart[5] = {
            ".#.#.",
            "#o###",
            "#####",
            ".###.",
            "..#..",
        };
        int lift1 = (int)(fmodf(pose->t * 10.0f, 8.0f));
        int lift2 = (int)(fmodf(pose->t * 10.0f + 4.0f, 8.0f));
        stamp_bitmap(50, 14 - lift1, k_heart, 5, FX_HEART, FX_WHITE);
        stamp_bitmap(9, 18 - lift2, k_heart, 5, FX_HEART, FX_WHITE);
    } else if (working) {
        static const int8_t k_dx[4] = { 0, 2, 0, -2 };
        static const int8_t k_dy[4] = { -2, 0, 2, 0 };
        int phase = ((int)(pose->t * 8.0f)) & 3;
        for (int k = 0; k < 4; k++) {
            int sxp = 53 + k_dx[k], syp = 13 + k_dy[k];
            uint8_t col = (k == phase) ? FX_WHITE : ((k == ((phase + 3) & 3)) ? FX_G0 : FX_G2);
            set_px(sxp, syp, col);
            set_px(sxp + 1, syp, col);
        }
    } else if (mode == MUSE_MODE_THINKING) {
        int active = ((int)(pose->t * 3.0f)) % 3;
        static const int k_tx[3] = { 49, 53, 57 };
        static const int k_ty[3] = { 17, 13, 9 };
        for (int k = 0; k <= active; k++) {
            set_px(k_tx[k],     k_ty[k],     FX_WHITE);
            set_px(k_tx[k] + 1, k_ty[k],     FX_G0);
            set_px(k_tx[k],     k_ty[k] + 1, FX_G1);
            set_px(k_tx[k] + 1, k_ty[k] + 1, FX_G2);
        }
    } else if (mode == MUSE_MODE_ERROR) {
        static const char *const k_bang[7] = {
            "##",
            "##",
            "##",
            "##",
            "..",
            "oo",
            "##",
        };
        stamp_bitmap(52, 10, k_bang, 7, FX_G1, FX_WHITE);
    }
}

/* Built-in 同一の 0.72x ピクセルグリッド拡大 */
void muse_personal_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1) {
    if (!dst || x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0) return;
    if (!s_map_ready) rebuild_scale_map(s_out_px);
    if (x1 >= s_out_px) x1 = s_out_px - 1;
    if (y1 >= s_out_px) y1 = s_out_px - 1;

    int prev_row = -1;
    bool prev_dim = false;
    for (int y = y0; y <= y1; y++) {
        uint16_t my = s_map_y[y];
        int cy = my & 0x7fffu;
        bool y_dim = (my & 0x8000u) != 0;
        uint16_t *out = dst + (size_t)(y - y0) * stride_px;
        if (cy == prev_row && y_dim == prev_dim && y > y0) {
            memcpy(out, out - stride_px, (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
            continue;
        }
        const uint8_t *src_row = s_fb + cy * PW;
        for (int x = x0; x <= x1; x++) {
            uint16_t mx = s_map_x[x];
            int cx = mx & 0x7fffu;
            bool dim = y_dim || ((mx & 0x8000u) != 0);
            uint8_t idx = src_row[cx];
            if (idx >= FX_PAL_COUNT) idx = FX_BG;
            out[x - x0] = dim ? s_pal_dim[idx] : s_pal[idx];
        }
        prev_row = cy;
        prev_dim = y_dim;
    }
}
