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
#include <stddef.h>
#include <stdint.h>

/* 端末上で My Muse の最新静止画を部位別・シルエット解析し、
 * Built-in 風 64x64 プロシージャル・ドット絵用のスタイル情報を埋め込んだ
 * 標準 MSPIX01 パック（64x64・32色＝8,320 バイト）を自動生成する。
 * 純粋 C 実装のためホスト単体テストでも直接検証できる。 */
uint8_t *muse_pixel_synth_from_still(const uint16_t *rgb565,
                                     const uint8_t *alpha,
                                     int width,
                                     int height,
                                     const uint8_t source_key[32],
                                     size_t *out_size,
                                     void *(*alloc_fn)(size_t),
                                     void (*free_fn)(void *));
