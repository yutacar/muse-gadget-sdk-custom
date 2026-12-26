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
#pragma once
#include "muse_pixel.h"
#include "muse_pixel_art.h"
#include <stdbool.h>
#include <stdint.h>

/* デフォルト Built-in Pixel Muse のもふもふマスコット素体テイストを残したまま、
 * My Muse の最新画像から抽出した毛色・顔色・頭飾り（角／耳／帽子）・その日の衣装柄を
 * 着せてライブ描画する 64x64 変身エンジン。
 *
 * パック形式は標準 MSPIX01（64x64・32色＝8,320 バイト）をそのまま使用する：
 *  - パレット 0..15: 素体ロール色（輪郭・毛並み4段・顔3段・瞳・チーク・口／鼻・手袖・足）
 *  - パレット 16..31: 頭飾り＆今日の衣装柄用の適応16色
 *  - 画像 y=0, x=0..15 (alpha=0): 変身パック識別メタデータ
 *  - 画像 y=2..15, x=14..49: 抽出した頭飾り（角・耳・帽子）の 36x14 スプライト
 *  - 画像 y=32..51, x=18..45: 抽出した今日の衣装（マフラー・ベスト・模様等）の 28x20 テクスチャ */

enum {
    MUSE_PSPRITE_COLORS = 32,
    MUSE_CROWN_X0 = 14,
    MUSE_CROWN_Y0 = 2,
    MUSE_CROWN_W  = 36,
    MUSE_CROWN_H  = 14,
    MUSE_OUTFIT_X0 = 18,
    MUSE_OUTFIT_Y0 = 32,
    MUSE_OUTFIT_W  = 28,
    MUSE_OUTFIT_H  = 20,
};

/* パレット役割インデックス（0..15: Built-in 素体用、16..31: 頭飾り・衣装柄用） */
enum {
    MT_BG = 0,
    MT_OUT,        /* 外周ハード輪郭 */
    MT_OUT_SOFT,   /* 顔フード内側の柔らかい輪郭 */
    MT_FUR_D,      /* 毛並み／フード（暗） */
    MT_FUR_M,      /* 毛並み／フード（中） */
    MT_FUR_L,      /* 毛並み／フード（明） */
    MT_FUR_H,      /* 毛並み／フード（ハイライト） */
    MT_FACE_D,     /* 顔パネル（影） */
    MT_FACE_M,     /* 顔パネル（基本） */
    MT_FACE_L,     /* 顔パネル（明） */
    MT_EYE,        /* 瞳色 */
    MT_BLUSH,      /* 頬チーク */
    MT_NOSE,       /* ピンク鼻・口アクセント */
    MT_PAW_M,      /* 手・袖（中） */
    MT_PAW_D,      /* 手・袖（暗） */
    MT_FOOT,       /* 足元色 */
    MT_TEX_FIRST = 16, /* 16..31: 衣装・頭飾りの適応16色 */
};

enum {
    MUSE_TFLAG_HAS_CROWN   = 1u << 0, /* 頭頂に角・耳・帽子あり */
    MUSE_TFLAG_HAS_OUTFIT  = 1u << 1, /* お腹に衣装柄テクスチャあり */
    MUSE_TFLAG_CROWN_FRONT = 1u << 2, /* 帽子などフード手前に被せるタイプ */
};

typedef struct {
    uint8_t flags;        /* MUSE_TFLAG_* */
    uint8_t crown_pixels; /* 頭飾りドット数（診断ログ用、0..31に飽和） */
    uint8_t outfit_top;   /* 衣装テクスチャ内の有効上端（0..19） */
    uint8_t outfit_bot;   /* 衣装テクスチャ内の有効下端（0..19） */
} muse_personal_sprite_meta_t;

/* 透明行（y=0, x=0..15, alpha=0）へ変身メタデータを埋め込む／読み出す */
void muse_personal_sprite_encode_row(const muse_personal_sprite_meta_t *meta, uint8_t row_indices[16]);
bool muse_personal_sprite_read_meta(const muse_pixel_pack_t *pack, muse_personal_sprite_meta_t *out);
bool muse_personal_pixel_is_style_pack(const muse_pixel_pack_t *pack);

/* 64x64 Built-in 変身ライブ描画・拡大 API */
void muse_personal_pixel_set_background(uint32_t rgb);
void muse_personal_pixel_set_size(int px);
void muse_personal_pixel_render(const muse_pixel_pack_t *pack, const muse_pose_t *pose);
void muse_personal_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1);
