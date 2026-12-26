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
#include "pixel_avatar_synth.h"
#include "muse_personal_pixel.h"
#include "muse_pixel_art.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* デフォルト Built-in マスコット素体を変身させるための 64x64・32色 MSPIX01 パック（8,320 バイト）を生成する。
 *  - パレット 0..15: 毛並み4段・顔3段・輪郭・瞳・チーク・鼻・袖手・足
 *  - パレット 16..31: 頭飾り（角・耳・帽子）＆今日の衣装柄（マフラー・ベスト・模様等）用の適応16色
 *  - y=2..15, x=14..49: 36x14 頭飾りスプライト
 *  - y=32..51, x=18..45: 28x20 日々衣装テクスチャ */
enum {
    SYNTH_EDGE = MUSE_PX_W,
    SYNTH_PIXELS = SYNTH_EDGE * SYNTH_EDGE,
    SYNTH_MASK_GRID = 64,
    SYNTH_MASK_PIXELS = SYNTH_MASK_GRID * SYNTH_MASK_GRID,
    HIST_BINS = 64,
    TEX_COLORS = 16,
    CROWN_PIXELS = MUSE_CROWN_W * MUSE_CROWN_H,
    OUTFIT_PIXELS = MUSE_OUTFIT_W * MUSE_OUTFIT_H,
    MAX_TEX_SAMPLES = CROWN_PIXELS + OUTFIT_PIXELS,
};

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} rgb8_t;

typedef struct {
    uint32_t count;
    uint64_t sr;
    uint64_t sg;
    uint64_t sb;
} hist_bin_t;

typedef struct {
    int start;
    int count;
} color_box_t;

typedef struct {
    rgb8_t mask_rgb[SYNTH_MASK_PIXELS];
    uint8_t mask_bg[SYNTH_MASK_PIXELS];
    uint16_t bfs_queue[SYNTH_MASK_PIXELS];
    rgb8_t crown_rgb[CROWN_PIXELS];
    uint8_t crown_alpha[CROWN_PIXELS];
    rgb8_t crown_tmp_rgb[CROWN_PIXELS];
    uint8_t crown_tmp_alpha[CROWN_PIXELS];
    rgb8_t outfit_rgb[OUTFIT_PIXELS];
    uint8_t outfit_alpha[OUTFIT_PIXELS];
    rgb8_t samples[MAX_TEX_SAMPLES];
    rgb8_t scratch[MAX_TEX_SAMPLES];
    rgb8_t tex_pal[TEX_COLORS];
    uint16_t palette_565[MUSE_PSPRITE_COLORS];
    uint8_t out_idx[SYNTH_PIXELS];
    uint8_t out_alpha[SYNTH_PIXELS];
} synth_work_t;

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)(v >> 24);
}

static int clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return v;
}

static rgb8_t decode_rgb565(uint16_t px) {
    unsigned r = (px >> 11) & 31u;
    unsigned g = (px >> 5) & 63u;
    unsigned b = px & 31u;
    return (rgb8_t){
        (uint8_t)((r << 3) | (r >> 2)),
        (uint8_t)((g << 2) | (g >> 4)),
        (uint8_t)((b << 3) | (b >> 2)),
    };
}

static uint16_t encode_rgb565(rgb8_t c) {
    return (uint16_t)((((unsigned)c.r >> 3) << 11) |
                      (((unsigned)c.g >> 2) << 5) |
                      ((unsigned)c.b >> 3));
}

static unsigned rgb_luma(rgb8_t c) {
    return ((unsigned)c.r * 77u + (unsigned)c.g * 150u + (unsigned)c.b * 29u) >> 8;
}

static unsigned rgb_chroma(rgb8_t c) {
    unsigned hi = c.r > c.g ? c.r : c.g;
    if (c.b > hi) hi = c.b;
    unsigned lo = c.r < c.g ? c.r : c.g;
    if (c.b < lo) lo = c.b;
    return hi - lo;
}

static unsigned rgb_manhattan(rgb8_t a, rgb8_t b) {
    int dr = (int)a.r - (int)b.r;
    int dg = (int)a.g - (int)b.g;
    int db = (int)a.b - (int)b.b;
    return (unsigned)(dr < 0 ? -dr : dr) +
           (unsigned)(dg < 0 ? -dg : dg) +
           (unsigned)(db < 0 ? -db : db);
}

static unsigned rgb_dist_sq(rgb8_t a, rgb8_t b) {
    int dr = (int)a.r - (int)b.r;
    int dg = (int)a.g - (int)b.g;
    int db = (int)a.b - (int)b.b;
    return (unsigned)(2 * dr * dr + 4 * dg * dg + 3 * db * db);
}

static rgb8_t mix_rgb(rgb8_t a, rgb8_t b, int pct_b) {
    int pct_a = 100 - pct_b;
    return (rgb8_t){
        (uint8_t)clamp_u8((a.r * pct_a + b.r * pct_b + 50) / 100),
        (uint8_t)clamp_u8((a.g * pct_a + b.g * pct_b + 50) / 100),
        (uint8_t)clamp_u8((a.b * pct_a + b.b * pct_b + 50) / 100),
    };
}

static rgb8_t scale_rgb(rgb8_t c, int pct, int lift) {
    return (rgb8_t){
        (uint8_t)clamp_u8((c.r * pct) / 100 + lift),
        (uint8_t)clamp_u8((c.g * pct) / 100 + lift),
        (uint8_t)clamp_u8((c.b * pct) / 100 + lift),
    };
}

static rgb8_t boost_color(rgb8_t c) {
    int luma = (int)rgb_luma(c);
    int r = luma + ((c.r - luma) * 116) / 100;
    int g = luma + ((c.g - luma) * 116) / 100;
    int b = luma + ((c.b - luma) * 116) / 100;
    return (rgb8_t){ (uint8_t)clamp_u8(r), (uint8_t)clamp_u8(g), (uint8_t)clamp_u8(b) };
}

static void make_fur_ramp4(rgb8_t mid, uint16_t *d, uint16_t *m, uint16_t *l, uint16_t *h) {
    unsigned luma = rgb_luma(mid);
    rgb8_t cd = scale_rgb(mid, 72, 0);
    rgb8_t cl = luma < 50u ? scale_rgb(mid, 125, 22) : mix_rgb(mid, (rgb8_t){ 248, 252, 255 }, 22);
    rgb8_t ch = luma < 50u ? scale_rgb(mid, 145, 48) : mix_rgb(mid, (rgb8_t){ 255, 255, 255 }, 44);
    *d = encode_rgb565(cd);
    *m = encode_rgb565(mid);
    *l = encode_rgb565(cl);
    *h = encode_rgb565(ch);
}

/* 透過マスクが無い画像で外周が一様背景なら、64x64 グリッドで背景を抽出する */
static bool build_auto_backdrop_mask(const uint16_t *rgb565, int width, int height, synth_work_t *w) {
    for (int gy = 0; gy < SYNTH_MASK_GRID; gy++) {
        int sy0 = gy * height / SYNTH_MASK_GRID;
        int sy1 = (gy + 1) * height / SYNTH_MASK_GRID;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > height) sy1 = height;
        for (int gx = 0; gx < SYNTH_MASK_GRID; gx++) {
            int sx0 = gx * width / SYNTH_MASK_GRID;
            int sx1 = (gx + 1) * width / SYNTH_MASK_GRID;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > width) sx1 = width;
            unsigned sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint16_t *row = rgb565 + (size_t)sy * width;
                for (int sx = sx0; sx < sx1; sx++) {
                    rgb8_t c = decode_rgb565(row[sx]);
                    sr += c.r;
                    sg += c.g;
                    sb += c.b;
                    cnt++;
                }
            }
            w->mask_rgb[gy * SYNTH_MASK_GRID + gx] = (rgb8_t){
                (uint8_t)(sr / cnt),
                (uint8_t)(sg / cnt),
                (uint8_t)(sb / cnt),
            };
        }
    }

    unsigned br = 0, bg = 0, bb = 0, bcnt = 0;
    for (int i = 0; i < SYNTH_MASK_GRID; i++) {
        rgb8_t t = w->mask_rgb[i];
        rgb8_t bt = w->mask_rgb[(SYNTH_MASK_GRID - 1) * SYNTH_MASK_GRID + i];
        br += t.r + bt.r;
        bg += t.g + bt.g;
        bb += t.b + bt.b;
        bcnt += 2;
    }
    for (int y = 1; y < SYNTH_MASK_GRID - 1; y++) {
        rgb8_t l = w->mask_rgb[y * SYNTH_MASK_GRID];
        rgb8_t r = w->mask_rgb[y * SYNTH_MASK_GRID + SYNTH_MASK_GRID - 1];
        br += l.r + r.r;
        bg += l.g + r.g;
        bb += l.b + r.b;
        bcnt += 2;
    }
    rgb8_t avg = { (uint8_t)(br / bcnt), (uint8_t)(bg / bcnt), (uint8_t)(bb / bcnt) };
    unsigned uniform = 0;
    for (int i = 0; i < SYNTH_MASK_GRID; i++) {
        if (rgb_manhattan(w->mask_rgb[i], avg) <= 46u) uniform++;
        if (rgb_manhattan(w->mask_rgb[(SYNTH_MASK_GRID - 1) * SYNTH_MASK_GRID + i], avg) <= 46u) uniform++;
    }
    for (int y = 1; y < SYNTH_MASK_GRID - 1; y++) {
        if (rgb_manhattan(w->mask_rgb[y * SYNTH_MASK_GRID], avg) <= 46u) uniform++;
        if (rgb_manhattan(w->mask_rgb[y * SYNTH_MASK_GRID + SYNTH_MASK_GRID - 1], avg) <= 46u) uniform++;
    }
    if (uniform * 100u < bcnt * 75u) return false;

    memset(w->mask_bg, 0, sizeof(w->mask_bg));
    int head = 0, tail = 0;
    for (int x = 0; x < SYNTH_MASK_GRID; x++) {
        int top = x;
        int bot = (SYNTH_MASK_GRID - 1) * SYNTH_MASK_GRID + x;
        if (!w->mask_bg[top] && rgb_manhattan(w->mask_rgb[top], avg) <= 54u) {
            w->mask_bg[top] = 1;
            w->bfs_queue[tail++] = (uint16_t)top;
        }
        if (!w->mask_bg[bot] && rgb_manhattan(w->mask_rgb[bot], avg) <= 54u) {
            w->mask_bg[bot] = 1;
            w->bfs_queue[tail++] = (uint16_t)bot;
        }
    }
    for (int y = 1; y < SYNTH_MASK_GRID - 1; y++) {
        int l = y * SYNTH_MASK_GRID;
        int r = l + SYNTH_MASK_GRID - 1;
        if (!w->mask_bg[l] && rgb_manhattan(w->mask_rgb[l], avg) <= 54u) {
            w->mask_bg[l] = 1;
            w->bfs_queue[tail++] = (uint16_t)l;
        }
        if (!w->mask_bg[r] && rgb_manhattan(w->mask_rgb[r], avg) <= 54u) {
            w->mask_bg[r] = 1;
            w->bfs_queue[tail++] = (uint16_t)r;
        }
    }

    static const int k_dx[4] = { -1, 1, 0, 0 };
    static const int k_dy[4] = { 0, 0, -1, 1 };
    while (head < tail) {
        int idx = w->bfs_queue[head++];
        int cx = idx % SYNTH_MASK_GRID;
        int cy = idx / SYNTH_MASK_GRID;
        rgb8_t cur = w->mask_rgb[idx];
        for (int d = 0; d < 4; d++) {
            int nx = cx + k_dx[d];
            int ny = cy + k_dy[d];
            if (nx < 0 || nx >= SYNTH_MASK_GRID || ny < 0 || ny >= SYNTH_MASK_GRID) continue;
            int ni = ny * SYNTH_MASK_GRID + nx;
            if (w->mask_bg[ni]) continue;
            rgb8_t nc = w->mask_rgb[ni];
            if (rgb_manhattan(nc, avg) <= 54u && rgb_manhattan(nc, cur) <= 32u) {
                w->mask_bg[ni] = 1;
                w->bfs_queue[tail++] = (uint16_t)ni;
            }
        }
    }
    return tail >= (SYNTH_MASK_PIXELS * 5) / 100 && tail <= (SYNTH_MASK_PIXELS * 92) / 100;
}

static unsigned pixel_alpha(const uint8_t *alpha, bool use_auto, const synth_work_t *w,
                            int width, int height, int x, int y) {
    if (alpha) return alpha[(size_t)y * width + x];
    if (use_auto) {
        int gx = x * SYNTH_MASK_GRID / width;
        int gy = y * SYNTH_MASK_GRID / height;
        if (gx >= SYNTH_MASK_GRID) gx = SYNTH_MASK_GRID - 1;
        if (gy >= SYNTH_MASK_GRID) gy = SYNTH_MASK_GRID - 1;
        return w->mask_bg[gy * SYNTH_MASK_GRID + gx] ? 0u : 255u;
    }
    return 255u;
}

typedef enum {
    PICK_DOMINANT = 0,
    PICK_BRIGHT_FACE,
    PICK_DARK_EYE,
} pick_mode_t;

static bool sample_zone_color(const uint16_t *rgb565, const uint8_t *alpha, bool use_auto,
                              const synth_work_t *w, int width, int height,
                              int bx0, int by0, int bw, int bh,
                              int nx0, int ny0, int nx1, int ny1,
                              pick_mode_t mode, bool use_exclude, rgb8_t excl, unsigned excl_dist,
                              rgb8_t *out_col) {
    hist_bin_t bins[HIST_BINS];
    memset(bins, 0, sizeof(bins));

    int x0 = bx0 + (bw * nx0) / 100;
    int x1 = bx0 + (bw * nx1) / 100;
    int y0 = by0 + (bh * ny0) / 100;
    int y1 = by0 + (bh * ny1) / 100;
    if (x0 < 0) x0 = 0;
    if (x1 > width) x1 = width;
    if (y0 < 0) y0 = 0;
    if (y1 > height) y1 = height;
    int step = (bw > 180 || bh > 180) ? 2 : 1;

    uint32_t total = 0;
    for (int y = y0; y < y1; y += step) {
        const uint16_t *row = rgb565 + (size_t)y * width;
        for (int x = x0; x < x1; x += step) {
            if (pixel_alpha(alpha, use_auto, w, width, height, x, y) < 160u) continue;
            rgb8_t c = decode_rgb565(row[x]);
            total++;
            if (use_exclude && rgb_manhattan(c, excl) <= excl_dist) continue;
            int bi = ((c.r >> 6) << 4) | ((c.g >> 6) << 2) | (c.b >> 6);
            bins[bi].count++;
            bins[bi].sr += c.r;
            bins[bi].sg += c.g;
            bins[bi].sb += c.b;
        }
    }
    if (total == 0u) return false;

    int best = -1;
    uint64_t best_score = 0;
    for (int i = 0; i < HIST_BINS; i++) {
        if (bins[i].count == 0u) continue;
        rgb8_t mean = {
            (uint8_t)(bins[i].sr / bins[i].count),
            (uint8_t)(bins[i].sg / bins[i].count),
            (uint8_t)(bins[i].sb / bins[i].count),
        };
        uint64_t score = bins[i].count;
        if (mode == PICK_BRIGHT_FACE) {
            unsigned l = rgb_luma(mean);
            if (l < 110u) continue;
            unsigned low_c = 256u - rgb_chroma(mean);
            score = (uint64_t)bins[i].count * (l + 30u) * (low_c + 40u);
        } else if (mode == PICK_DARK_EYE) {
            unsigned l = rgb_luma(mean);
            if (l > 110u || rgb_chroma(mean) > 80u || bins[i].count * 100u < total * 2u) continue;
            score = (uint64_t)(260u - l) * (bins[i].count + 6u);
        }
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best < 0) return false;

    *out_col = (rgb8_t){
        (uint8_t)(bins[best].sr / bins[best].count),
        (uint8_t)(bins[best].sg / bins[best].count),
        (uint8_t)(bins[best].sb / bins[best].count),
    };
    return true;
}

/* 矩形領域を暗部・高彩度アクセント保持付きで小さなドットグリッドへダウンサンプルする */
static unsigned downsample_patch(const uint16_t *rgb565, const uint8_t *alpha, bool use_auto,
                                 const synth_work_t *w, int width, int height,
                                 int sx_min, int sy_min, int sx_max, int sy_max,
                                 int dst_w, int dst_h,
                                 bool exclude_col_enable, rgb8_t excl_col, unsigned excl_dist,
                                 rgb8_t *out_rgb, uint8_t *out_alpha) {
    memset(out_alpha, 0, (size_t)dst_w * dst_h);
    memset(out_rgb, 0, (size_t)dst_w * dst_h * sizeof(rgb8_t));
    int span_w = sx_max - sx_min + 1;
    int span_h = sy_max - sy_min + 1;
    if (span_w < 1 || span_h < 1) return 0u;

    unsigned written = 0u;
    for (int ty = 0; ty < dst_h; ty++) {
        int y0 = sy_min + ty * span_h / dst_h;
        int y1 = sy_min + (ty + 1) * span_h / dst_h;
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sy_max + 1) y1 = sy_max + 1;
        if (y0 < 0) y0 = 0;
        if (y1 > height) y1 = height;
        for (int tx = 0; tx < dst_w; tx++) {
            int x0 = sx_min + tx * span_w / dst_w;
            int x1 = sx_min + (tx + 1) * span_w / dst_w;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sx_max + 1) x1 = sx_max + 1;
            if (x0 < 0) x0 = 0;
            if (x1 > width) x1 = width;

            uint64_t sr = 0, sg = 0, sb = 0, sa = 0;
            unsigned count = 0u, fg_cnt = 0u;
            unsigned max_ch = 0u;
            rgb8_t vivid = { 0, 0, 0 };

            for (int sy = y0; sy < y1; sy++) {
                const uint16_t *row = rgb565 + (size_t)sy * width;
                for (int sx = x0; sx < x1; sx++) {
                    unsigned a = pixel_alpha(alpha, use_auto, w, width, height, sx, sy);
                    if (a >= 96u) {
                        rgb8_t c = decode_rgb565(row[sx]);
                        if (!exclude_col_enable || rgb_manhattan(c, excl_col) > excl_dist) {
                            sr += (uint64_t)c.r * a;
                            sg += (uint64_t)c.g * a;
                            sb += (uint64_t)c.b * a;
                            sa += a;
                            unsigned ch = rgb_chroma(c);
                            if (ch > max_ch) { max_ch = ch; vivid = c; }
                            fg_cnt++;
                        }
                    }
                    count++;
                }
            }
            if (count == 0u || sa < (uint64_t)count * 90u) continue;
            rgb8_t avg = { (uint8_t)(sr / sa), (uint8_t)(sg / sa), (uint8_t)(sb / sa) };
            /* マフラーの赤・ツリーの緑などの鮮やかな小柄が滲まないよう適度に引き立てる */
            if (fg_cnt >= 3u && max_ch > rgb_chroma(avg) + 34u) {
                avg = mix_rgb(avg, vivid, 36);
            }
            out_rgb[ty * dst_w + tx] = boost_color(avg);
            out_alpha[ty * dst_w + tx] = 255u;
            written++;
        }
    }
    return written;
}

static uint8_t sample_ch(rgb8_t c, int ch) {
    return ch == 0 ? c.r : (ch == 1 ? c.g : c.b);
}

static void sort_by_ch(rgb8_t *samples, rgb8_t *scratch, int start, int count, int ch) {
    int hist[256];
    memset(hist, 0, sizeof(hist));
    for (int i = 0; i < count; i++) hist[sample_ch(samples[start + i], ch)]++;
    int sum = 0;
    for (int v = 0; v < 256; v++) {
        int c = hist[v];
        hist[v] = sum;
        sum += c;
    }
    for (int i = 0; i < count; i++) {
        rgb8_t s = samples[start + i];
        scratch[hist[sample_ch(s, ch)]++] = s;
    }
    memcpy(samples + start, scratch, (size_t)count * sizeof(rgb8_t));
}

/* 頭飾り＋今日のお腹衣装テクスチャの色を 16色適応パレット（スロット16..31）へ量子化 */
static int quantize_tex_palette(synth_work_t *w, int sample_count) {
    if (sample_count <= 0) {
        for (int k = 0; k < TEX_COLORS; k++) w->tex_pal[k] = (rgb8_t){ 200, 200, 200 };
        return 1;
    }
    color_box_t boxes[TEX_COLORS];
    int box_count = 1;
    boxes[0] = (color_box_t){ 0, sample_count };

    while (box_count < TEX_COLORS) {
        int best_box = -1, best_ch = 0;
        unsigned best_score = 0;
        for (int b = 0; b < box_count; b++) {
            if (boxes[b].count < 2) continue;
            uint8_t rmin = 255, rmax = 0, gmin = 255, gmax = 0, bmin = 255, bmax = 0;
            for (int i = 0; i < boxes[b].count; i++) {
                rgb8_t c = w->samples[boxes[b].start + i];
                if (c.r < rmin) rmin = c.r;
                if (c.r > rmax) rmax = c.r;
                if (c.g < gmin) gmin = c.g;
                if (c.g > gmax) gmax = c.g;
                if (c.b < bmin) bmin = c.b;
                if (c.b > bmax) bmax = c.b;
            }
            unsigned dr = (unsigned)(rmax - rmin) * 2u;
            unsigned dg = (unsigned)(gmax - gmin) * 3u;
            unsigned db = (unsigned)(bmax - bmin) * 2u;
            int ch = 1;
            unsigned span = dg;
            if (dr > span) { span = dr; ch = 0; }
            if (db > span) { span = db; ch = 2; }
            if (span == 0u) continue;
            unsigned wt = boxes[b].count >= 12 ? 3u : (boxes[b].count >= 4 ? 2u : 1u);
            unsigned score = span * wt;
            if (score > best_score) {
                best_score = score;
                best_box = b;
                best_ch = ch;
            }
        }
        if (best_box < 0) break;
        sort_by_ch(w->samples, w->scratch, boxes[best_box].start, boxes[best_box].count, best_ch);
        int mid = boxes[best_box].count / 2;
        if (mid < 1) mid = 1;
        boxes[box_count] = (color_box_t){ boxes[best_box].start + mid, boxes[best_box].count - mid };
        boxes[best_box].count = mid;
        box_count++;
    }

    for (int b = 0; b < TEX_COLORS; b++) {
        if (b < box_count && boxes[b].count > 0) {
            uint64_t sr = 0, sg = 0, sb = 0;
            for (int i = 0; i < boxes[b].count; i++) {
                rgb8_t c = w->samples[boxes[b].start + i];
                sr += c.r; sg += c.g; sb += c.b;
            }
            w->tex_pal[b] = (rgb8_t){
                (uint8_t)(sr / (uint64_t)boxes[b].count),
                (uint8_t)(sg / (uint64_t)boxes[b].count),
                (uint8_t)(sb / (uint64_t)boxes[b].count),
            };
        } else {
            w->tex_pal[b] = w->tex_pal[0];
        }
    }

    for (int iter = 0; iter < 3; iter++) {
        uint64_t sr[TEX_COLORS] = { 0 }, sg[TEX_COLORS] = { 0 }, sb[TEX_COLORS] = { 0 };
        unsigned cnt[TEX_COLORS] = { 0 };
        for (int i = 0; i < sample_count; i++) {
            rgb8_t c = w->samples[i];
            int best = 0;
            unsigned bd = rgb_dist_sq(c, w->tex_pal[0]);
            for (int k = 1; k < box_count; k++) {
                unsigned d = rgb_dist_sq(c, w->tex_pal[k]);
                if (d < bd) { bd = d; best = k; }
            }
            sr[best] += c.r; sg[best] += c.g; sb[best] += c.b; cnt[best]++;
        }
        for (int k = 0; k < box_count; k++) {
            if (cnt[k] > 0u) {
                w->tex_pal[k] = (rgb8_t){
                    (uint8_t)(sr[k] / cnt[k]),
                    (uint8_t)(sg[k] / cnt[k]),
                    (uint8_t)(sb[k] / cnt[k]),
                };
            }
        }
    }
    return box_count;
}

static uint8_t nearest_tex_idx(const synth_work_t *w, int box_count, rgb8_t c) {
    int best = 0;
    unsigned bd = rgb_dist_sq(c, w->tex_pal[0]);
    for (int k = 1; k < box_count; k++) {
        unsigned d = rgb_dist_sq(c, w->tex_pal[k]);
        if (d < bd) { bd = d; best = k; }
    }
    return (uint8_t)(MT_TEX_FIRST + best);
}

uint8_t *muse_pixel_synth_from_still(const uint16_t *rgb565,
                                     const uint8_t *alpha,
                                     int width,
                                     int height,
                                     const uint8_t source_key[32],
                                     size_t *out_size,
                                     void *(*alloc_fn)(size_t),
                                     void (*free_fn)(void *)) {
    if (out_size) *out_size = 0;
    if (!rgb565 || !source_key || !out_size || !alloc_fn || !free_fn) return NULL;
    if (width < 1 || height < 1 || width > 1024 || height > 1024) return NULL;

    synth_work_t *w = alloc_fn(sizeof(*w));
    if (!w) return NULL;

    /* 1. 前景バウンディングボックス抽出 */
    bool use_auto = false;
    int bx0 = width, by0 = height, bx1 = -1, by1 = -1;
    if (alpha) {
        unsigned fg = 0;
        for (int y = 0; y < height; y++) {
            const uint8_t *ar = alpha + (size_t)y * width;
            for (int x = 0; x < width; x++) {
                if (ar[x] >= 128u) {
                    if (x < bx0) bx0 = x;
                    if (x > bx1) bx1 = x;
                    if (y < by0) by0 = y;
                    if (y > by1) by1 = y;
                    fg++;
                }
            }
        }
        if (fg < (unsigned)((size_t)width * height / 100u)) {
            bx0 = 0; by0 = 0; bx1 = width - 1; by1 = height - 1;
        }
    } else {
        use_auto = build_auto_backdrop_mask(rgb565, width, height, w);
        if (use_auto) {
            int gx0 = SYNTH_MASK_GRID, gy0 = SYNTH_MASK_GRID, gx1 = -1, gy1 = -1;
            for (int gy = 0; gy < SYNTH_MASK_GRID; gy++) {
                for (int gx = 0; gx < SYNTH_MASK_GRID; gx++) {
                    if (!w->mask_bg[gy * SYNTH_MASK_GRID + gx]) {
                        if (gx < gx0) gx0 = gx;
                        if (gx > gx1) gx1 = gx;
                        if (gy < gy0) gy0 = gy;
                        if (gy > gy1) gy1 = gy;
                    }
                }
            }
            if (gx1 >= gx0 && gy1 >= gy0) {
                bx0 = gx0 * width / SYNTH_MASK_GRID;
                bx1 = ((gx1 + 1) * width + SYNTH_MASK_GRID - 1) / SYNTH_MASK_GRID - 1;
                by0 = gy0 * height / SYNTH_MASK_GRID;
                by1 = ((gy1 + 1) * height + SYNTH_MASK_GRID - 1) / SYNTH_MASK_GRID - 1;
                if (bx1 >= width) bx1 = width - 1;
                if (by1 >= height) by1 = height - 1;
            } else {
                use_auto = false;
                bx0 = 0; by0 = 0; bx1 = width - 1; by1 = height - 1;
            }
        } else {
            bx0 = 0; by0 = 0; bx1 = width - 1; by1 = height - 1;
        }
    }

    int bw = bx1 - bx0 + 1;
    int bh = by1 - by0 + 1;
    if (bw < 4 || bh < 4) {
        free_fn(w);
        return NULL;
    }

    /* 2. 頭頂中央（ドームの上端）を検出して、飛び出した角・耳・帽子領域を特定 */
    int center_top_y = by1;
    int step = bh > 160 ? 2 : 1;
    for (int y = by0; y <= by0 + (bh * 35) / 100; y += step) {
        int hits = 0;
        for (int dx = (bw * 43) / 100; dx <= (bw * 57) / 100; dx += step) {
            if (pixel_alpha(alpha, use_auto, w, width, height, bx0 + dx, y) >= 128u) hits++;
        }
        if (hits >= 2) {
            center_top_y = y;
            break;
        }
    }
    int head_top_ny = ((center_top_y - by0) * 100) / bh;
    if (head_top_ny < 0) head_top_ny = 0;
    if (head_top_ny > 28) head_top_ny = 28;

    /* 3. Built-in 素体カラー（顔色・毛並み／フード色・瞳・手・足）を抽出 */
    rgb8_t face_col = { 246, 226, 200 };
    rgb8_t fur_col  = { 142, 198, 224 };
    rgb8_t eye_col  = { 24, 18, 22 };
    rgb8_t paw_col  = fur_col;
    rgb8_t foot_col = scale_rgb(fur_col, 78, 0);

    int face_ny0 = head_top_ny + 12;
    int face_ny1 = head_top_ny + 36;
    if (face_ny1 > 58) face_ny1 = 58;

    if (!sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                           34, face_ny0, 66, face_ny1, PICK_BRIGHT_FACE, false, face_col, 0, &face_col)) {
        sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                          34, face_ny0, 66, face_ny1, PICK_DOMINANT, false, face_col, 0, &face_col);
    }

    int fur_ny0 = head_top_ny + 2;
    int fur_ny1 = head_top_ny + 30;
    if (!sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                           16, fur_ny0, 84, fur_ny1, PICK_DOMINANT, true, face_col, 38u, &fur_col)) {
        sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                          16, fur_ny0, 84, fur_ny1, PICK_DOMINANT, false, face_col, 0, &fur_col);
    }

    if (sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                          30, face_ny0 + 4, 70, face_ny1, PICK_DARK_EYE, true, face_col, 45u, &eye_col)) {
        if (rgb_luma(eye_col) > 72u) eye_col = scale_rgb(eye_col, 60, 0);
    }

    paw_col = fur_col;
    sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                      10, 50, 26, 74, PICK_DOMINANT, true, face_col, 42u, &paw_col);
    foot_col = scale_rgb(fur_col, 78, 0);
    sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                      24, 88, 76, 100, PICK_DOMINANT, true, face_col, 42u, &foot_col);

    /* 4. 頭飾り（角・耳飾り・帽子）の 36x14 スプライトを抽出（頭幅に収まるよう内側へ寄せて配置） */
    memset(w->crown_alpha, 0, sizeof(w->crown_alpha));
    memset(w->crown_rgb, 0, sizeof(w->crown_rgb));
    unsigned crown_px = 0u;
    bool crown_front = false;
    if (head_top_ny >= 4) {
        /* 頭頂ドームより上に突き出た左右の角・耳飾りを付け根までしっかり抽出 */
        int sy_end = center_top_y + (bh * 12) / 100;
        if (sy_end >= by1) sy_end = by1;
        /* 内側 30px（MUSE_CROWN_W=36 の左右3px余白）へ収めて素体の頭カーブ上へ載せる */
        const int inner_w = 30;
        const int pad_x = (MUSE_CROWN_W - inner_w) / 2;
        unsigned got = downsample_patch(rgb565, alpha, use_auto, w, width, height,
                                        bx0 + (bw * 6) / 100, by0,
                                        bx0 + (bw * 94) / 100, sy_end,
                                        inner_w, MUSE_CROWN_H,
                                        false, fur_col, 0,
                                        w->crown_tmp_rgb, w->crown_tmp_alpha);
        (void)got;
        for (int ty = 0; ty < MUSE_CROWN_H; ty++) {
            for (int tx = 0; tx < inner_w; tx++) {
                int si = ty * inner_w + tx;
                if (!w->crown_tmp_alpha[si]) continue;
                int dst_x = pad_x + tx;
                /* 中央の丸い頭頂部（左右の角の付け根は残す）だけ削る */
                float nx = ((float)dst_x + 0.5f - (float)MUSE_CROWN_W * 0.5f) / 7.5f;
                float ny = ((float)ty + 0.5f - (float)MUSE_CROWN_H + 1.0f) / 5.5f;
                if (ty >= MUSE_CROWN_H - 6 && nx * nx + ny * ny < 1.0f) continue;
                int di = ty * MUSE_CROWN_W + dst_x;
                w->crown_rgb[di] = w->crown_tmp_rgb[si];
                w->crown_alpha[di] = 255u;
                crown_px++;
            }
        }
    } else {
        /* 頭頂に毛色と異なる色の帽子・リボンが乗っている場合のみ抽出（手前被せ） */
        rgb8_t top_col = fur_col;
        if (sample_zone_color(rgb565, alpha, use_auto, w, width, height, bx0, by0, bw, bh,
                              24, 0, 76, 14, PICK_DOMINANT, true, fur_col, 56u, &top_col)) {
            crown_px = downsample_patch(rgb565, alpha, use_auto, w, width, height,
                                        bx0 + (bw * 10) / 100, by0,
                                        bx0 + (bw * 90) / 100, by0 + (bh * 18) / 100,
                                        MUSE_CROWN_W, MUSE_CROWN_H,
                                        true, fur_col, 48u,
                                        w->crown_rgb, w->crown_alpha);
            if (crown_px >= 6u) crown_front = true;
        }
    }

    /* 5. 顔パネルのすぐ下から足元の上まで、その日の衣装柄（28x20）を抽出 */
    int outfit_ny0 = head_top_ny + 36;
    for (int ny = head_top_ny + 30; ny <= 58; ny += 2) {
        int y = by0 + (bh * ny) / 100;
        if (y >= by1) break;
        unsigned fg_n = 0, diff_n = 0;
        for (int nx = 38; nx <= 62; nx += 3) {
            int x = bx0 + (bw * nx) / 100;
            if (pixel_alpha(alpha, use_auto, w, width, height, x, y) < 160u) continue;
            fg_n++;
            if (rgb_manhattan(decode_rgb565(rgb565[(size_t)y * width + x]), face_col) >= 46u) diff_n++;
        }
        if (fg_n >= 3u && diff_n * 100u >= fg_n * 50u) {
            outfit_ny0 = ny;
            break;
        }
    }
    if (outfit_ny0 < 40) outfit_ny0 = 40;
    if (outfit_ny0 > 58) outfit_ny0 = 58;

    unsigned outfit_px = downsample_patch(rgb565, alpha, use_auto, w, width, height,
                                          bx0 + (bw * 16) / 100, by0 + (bh * outfit_ny0) / 100,
                                          bx0 + (bw * 84) / 100, by0 + (bh * 90) / 100,
                                          MUSE_OUTFIT_W, MUSE_OUTFIT_H,
                                          false, fur_col, 0,
                                          w->outfit_rgb, w->outfit_alpha);

    /* 6. 頭飾り＋今日のお腹衣装の全サンプルから 16色の適応パレットを構築 */
    int scnt = 0;
    for (int i = 0; i < CROWN_PIXELS; i++) {
        if (w->crown_alpha[i]) w->samples[scnt++] = w->crown_rgb[i];
    }
    for (int i = 0; i < OUTFIT_PIXELS; i++) {
        if (w->outfit_alpha[i]) w->samples[scnt++] = w->outfit_rgb[i];
    }
    int tex_boxes = quantize_tex_palette(w, scnt);

    /* 7. パレット 32色を構築（0..15: Built-in 素体ロール、16..31: 頭飾り・衣装16色） */
    rgb8_t out_col = {
        (uint8_t)clamp_u8(fur_col.r / 5 + 16),
        (uint8_t)clamp_u8(fur_col.g / 5 + 14),
        (uint8_t)clamp_u8(fur_col.b / 5 + 20),
    };
    w->palette_565[MT_BG] = 0;
    w->palette_565[MT_OUT] = encode_rgb565(out_col);
    w->palette_565[MT_OUT_SOFT] = encode_rgb565(mix_rgb(out_col, fur_col, 48));
    make_fur_ramp4(fur_col, &w->palette_565[MT_FUR_D], &w->palette_565[MT_FUR_M],
                   &w->palette_565[MT_FUR_L], &w->palette_565[MT_FUR_H]);
    w->palette_565[MT_FACE_D] = encode_rgb565(mix_rgb(face_col, (rgb8_t){ 194, 160, 136 }, 24));
    w->palette_565[MT_FACE_M] = encode_rgb565(face_col);
    w->palette_565[MT_FACE_L] = encode_rgb565(mix_rgb(face_col, (rgb8_t){ 255, 253, 248 }, 32));
    w->palette_565[MT_EYE] = encode_rgb565(eye_col);
    w->palette_565[MT_BLUSH] = encode_rgb565(mix_rgb(face_col, (rgb8_t){ 244, 132, 148 }, 48));
    w->palette_565[MT_NOSE] = encode_rgb565((rgb8_t){ 236, 132, 168 });
    w->palette_565[MT_PAW_M] = encode_rgb565(paw_col);
    w->palette_565[MT_PAW_D] = encode_rgb565(scale_rgb(paw_col, 74, 0));
    w->palette_565[MT_FOOT] = encode_rgb565(foot_col);
    for (int k = 0; k < TEX_COLORS; k++) {
        w->palette_565[MT_TEX_FIRST + k] = encode_rgb565(w->tex_pal[k]);
    }

    /* 8. 64x64 出力バッファへ頭飾りと衣装テクスチャを書き込み、有効範囲をメタデータ化 */
    memset(w->out_idx, 0, sizeof(w->out_idx));
    memset(w->out_alpha, 0, sizeof(w->out_alpha));

    if (crown_px >= 6u) {
        for (int ty = 0; ty < MUSE_CROWN_H; ty++) {
            for (int tx = 0; tx < MUSE_CROWN_W; tx++) {
                int si = ty * MUSE_CROWN_W + tx;
                if (w->crown_alpha[si]) {
                    int di = (MUSE_CROWN_Y0 + ty) * SYNTH_EDGE + (MUSE_CROWN_X0 + tx);
                    w->out_idx[di] = nearest_tex_idx(w, tex_boxes, w->crown_rgb[si]);
                    w->out_alpha[di] = 255u;
                }
            }
        }
    }

    int o_top = MUSE_OUTFIT_H, o_bot = -1;
    if (outfit_px >= 16u) {
        for (int ty = 0; ty < MUSE_OUTFIT_H; ty++) {
            for (int tx = 0; tx < MUSE_OUTFIT_W; tx++) {
                int si = ty * MUSE_OUTFIT_W + tx;
                if (w->outfit_alpha[si]) {
                    int di = (MUSE_OUTFIT_Y0 + ty) * SYNTH_EDGE + (MUSE_OUTFIT_X0 + tx);
                    w->out_idx[di] = nearest_tex_idx(w, tex_boxes, w->outfit_rgb[si]);
                    w->out_alpha[di] = 255u;
                    if (ty < o_top) o_top = ty;
                    if (ty > o_bot) o_bot = ty;
                }
            }
        }
    }
    if (o_bot < o_top) {
        o_top = 0;
        o_bot = MUSE_OUTFIT_H - 1;
    }

    /* MSPIX01 単体としても可視ピクセル保証（頭飾りも衣装も無い場合でも顔パッチを埋める） */
    if (crown_px < 6u && outfit_px < 16u) {
        for (int y = 20; y <= 44; y++) {
            for (int x = 22; x <= 42; x++) {
                w->out_idx[y * SYNTH_EDGE + x] = MT_FUR_M;
                w->out_alpha[y * SYNTH_EDGE + x] = 255u;
            }
        }
    }

    muse_personal_sprite_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    if (crown_px >= 6u) meta.flags |= MUSE_TFLAG_HAS_CROWN;
    if (outfit_px >= 16u) meta.flags |= MUSE_TFLAG_HAS_OUTFIT;
    if (crown_front) meta.flags |= MUSE_TFLAG_CROWN_FRONT;
    meta.crown_pixels = (uint8_t)(crown_px > 31u ? 31u : crown_px);
    meta.outfit_top = (uint8_t)o_top;
    meta.outfit_bot = (uint8_t)o_bot;

    uint8_t meta_row[16];
    muse_personal_sprite_encode_row(&meta, meta_row);
    for (int x = 0; x < 16; x++) {
        w->out_idx[x] = meta_row[x];
        w->out_alpha[x] = 0u;
    }

    const size_t payload_size = 2u * MUSE_PSPRITE_COLORS + 2u * SYNTH_PIXELS;
    const size_t total_size = 64u + payload_size;
    if (total_size > MUSE_PIXEL_PACK_MAX) {
        free_fn(w);
        return NULL;
    }

    uint8_t *pack = alloc_fn(total_size);
    if (!pack) {
        free_fn(w);
        return NULL;
    }
    memset(pack, 0, 64u);

    uint8_t *payload = pack + 64u;
    for (int c = 0; c < MUSE_PSPRITE_COLORS; c++) {
        put16(payload + 2 * c, w->palette_565[c]);
    }
    memcpy(payload + 2u * MUSE_PSPRITE_COLORS, w->out_idx, SYNTH_PIXELS);
    memcpy(payload + 2u * MUSE_PSPRITE_COLORS + SYNTH_PIXELS, w->out_alpha, SYNTH_PIXELS);

    memcpy(pack + 0, "MSPIX01\0", 8u);
    put32(pack + 8, (uint32_t)total_size);
    put16(pack + 12, SYNTH_EDGE);
    put16(pack + 14, SYNTH_EDGE);
    put16(pack + 16, MUSE_PSPRITE_COLORS);
    put16(pack + 18, 0u);
    put32(pack + 20, MUSE_PIXEL_CAPABILITIES);
    memcpy(pack + 24, source_key, 32u);
    put32(pack + 56, muse_pixel_pack_crc(payload, payload_size));
    put32(pack + 60, muse_pixel_pack_crc(pack, 60u));

    free_fn(w);
    *out_size = total_size;
    return pack;
}
