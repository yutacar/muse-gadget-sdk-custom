/*
 * Seeed Studio reSpeaker Clip (88x48 モノクロ OLED) 向け 標準 Pixel Muse ドット絵
 *
 * muse-gadget-sdk 標準の Built-in Pixel Muse（esp32/avatar/muse_pixel.c）の
 * スーパー楕円フード・くっきり枠付き顔パネル・手足ポーズ（待機・手を振る・
 * 耳に手を当てて聞く・あごに手を当てて考える・両手バンザイ）を 32x38 モノクロへ忠実再現。
 * OLED 点灯中のみ 4fps でまばたき・呼吸・キラキラ星・音波をアニメーション表示し、
 * 消灯時はタイマーごと完全停止して待機消費電力をゼロに保つ。
 */

#ifndef CLIP_MUSE_ART_HEADER_H
#define CLIP_MUSE_ART_HEADER_H

#include <stdbool.h>
#include <stdint.h>

#include <clip_oled.h>

#define CLIP_MUSE_ART_W 32
#define CLIP_MUSE_ART_H 38

enum clip_muse_mood {
	CLIP_MUSE_MOOD_IDLE = 0,
	CLIP_MUSE_MOOD_TALKING,
	CLIP_MUSE_MOOD_THINKING,
	CLIP_MUSE_MOOD_SPEAKING,
	CLIP_MUSE_MOOD_PAIR,
	CLIP_MUSE_MOOD_ERROR,
};

enum clip_muse_pose_idx {
	POSE_IDLE = 0,
	POSE_IDLE_WAVE,
	POSE_TALKING,
	POSE_THINKING,
	POSE_SPEAKING,
};

/* 標準 Pixel Muse の 5 ポーズ（各 32x38、MSB が左端 x=0） */
static const uint32_t clip_muse_poses[5][CLIP_MUSE_ART_H] = {
	/* idle */
	{
		0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
		0x0003C000U, 0x001FF800U, 0x003FFC00U, 0x007FFE00U,
		0x00FFFF00U, 0x00E00700U, 0x019FF980U, 0x017FFE80U,
		0x017FFE80U, 0x037FFEC0U, 0x037FFEC0U, 0x037FFEC0U,
		0x037FFEC0U, 0x037FFEC0U, 0x0BBFFDD0U, 0x1BDFFBD8U,
		0x1DE007B8U, 0x1DFFFFB8U, 0x1DFFFFB8U, 0x0DFFFFB0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x01FFFF80U, 0x00FFFF00U,
		0x007FFE00U, 0x000FF000U, 0x00700E00U, 0x00300C00U,
		0x00000000U, 0x00000000U,
	},
	/* idle_wave */
	{
		0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
		0x0003C000U, 0x001FF800U, 0x003FFC00U, 0x007FFE00U,
		0x00FFFF00U, 0x00E00700U, 0x019FF980U, 0x017FFE80U,
		0x017FFE80U, 0x037FFEC0U, 0x037FFEC0U, 0x037FFEDCU,
		0x037FFEBCU, 0x037FFEBCU, 0x0BBFFD78U, 0x1BDFFBB0U,
		0x1DE007C0U, 0x1DFFFFC0U, 0x1DFFFFC0U, 0x0DFFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x01FFFF80U, 0x00FFFF00U,
		0x007FFE00U, 0x000FF000U, 0x00700E00U, 0x00300C00U,
		0x00000000U, 0x00000000U,
	},
	/* talking */
	{
		0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
		0x0003C000U, 0x001FF800U, 0x003FFC00U, 0x007FFE00U,
		0x00FFFF00U, 0x00E00700U, 0x019FF980U, 0x017FFE80U,
		0x017FFE80U, 0x037FFEC0U, 0x037FFEC0U, 0x047FFE20U,
		0x0E7FFE70U, 0x0E7FFE70U, 0x1EBFFD78U, 0x1DDFFBB8U,
		0x0BE007D0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x01FFFF80U, 0x00FFFF00U,
		0x007FFE00U, 0x000FF000U, 0x00700E00U, 0x00300C00U,
		0x00000000U, 0x00000000U,
	},
	/* thinking */
	{
		0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
		0x0003C000U, 0x001FF800U, 0x003FFC00U, 0x007FFE00U,
		0x00FFFF00U, 0x00E00700U, 0x019FF980U, 0x017FFE80U,
		0x017FFE80U, 0x037FFEC0U, 0x037FFEC0U, 0x037FFEC0U,
		0x037FFEC0U, 0x037FFEC0U, 0x0BBFFDC0U, 0x1BDFFBC0U,
		0x1DE003C0U, 0x1DFFDDC0U, 0x1DFFDEC0U, 0x0DFFE4C0U,
		0x03FFFBC0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x01FFFF80U, 0x00FFFF00U,
		0x007FFE00U, 0x000FF000U, 0x00700E00U, 0x00300C00U,
		0x00000000U, 0x00000000U,
	},
	/* speaking */
	{
		0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
		0x0003C000U, 0x001FF800U, 0x003FFC00U, 0x007FFE00U,
		0x00FFFF00U, 0x00E00700U, 0x019FF980U, 0x017FFE80U,
		0x017FFE80U, 0x037FFEC0U, 0x1B7FFED8U, 0x3B7FFEDCU,
		0x3D7FFEBCU, 0x1D7FFEB8U, 0x1DBFFDB8U, 0x05DFFBA0U,
		0x03E007C0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U, 0x03FFFFC0U,
		0x03FFFFC0U, 0x03FFFFC0U, 0x01FFFF80U, 0x00FFFF00U,
		0x007FFE00U, 0x000FF000U, 0x00700E00U, 0x00300C00U,
		0x00000000U, 0x00000000U,
	},
};

/* スプライト内の 1 ピクセルを描画（on=true で白点灯、false で黒抜き） */
static inline void muse_art_px(struct clip_oled *oled, int x0, int y0, int x, int y, bool on)
{
	clip_oled_pixel(oled, x0 + x, y0 + y, on);
}

static inline void muse_art_rect(struct clip_oled *oled, int x0, int y0, int x, int y, int w, int h,
				 bool on)
{
	for (int dy = 0; dy < h; dy++) {
		for (int dx = 0; dx < w; dx++) {
			muse_art_px(oled, x0, y0, x + dx, y + dy, on);
		}
	}
}

/* 標準 Pixel Muse のキラキラ星エフェクト（十字の瞬き） */
static inline void muse_art_sparkle(struct clip_oled *oled, int x, int y, bool big)
{
	clip_oled_pixel(oled, x, y, true);
	if (big) {
		clip_oled_pixel(oled, x - 1, y, true);
		clip_oled_pixel(oled, x + 1, y, true);
		clip_oled_pixel(oled, x, y - 1, true);
		clip_oled_pixel(oled, x, y + 1, true);
	}
}

/* 状態・フレーム番号に応じた標準 Pixel Muse アニメーションを描画する */
static inline void clip_muse_draw(struct clip_oled *oled, int x0, int y0, enum clip_muse_mood mood,
				  uint8_t frame)
{
	int dx = 0;
	int dy = 0;
	enum clip_muse_pose_idx pose = POSE_IDLE;

	switch (mood) {
	case CLIP_MUSE_MOOD_TALKING:
		pose = POSE_TALKING;
		dy = (frame & 1U) ? -1 : 0;
		break;
	case CLIP_MUSE_MOOD_THINKING:
		pose = POSE_THINKING;
		dy = ((frame >> 1) & 1U) ? -1 : 0;
		break;
	case CLIP_MUSE_MOOD_SPEAKING:
		pose = POSE_SPEAKING;
		dy = (frame & 1U) ? -2 : 0;
		break;
	case CLIP_MUSE_MOOD_ERROR:
		pose = POSE_IDLE;
		dx = ((frame & 3U) == 1U) ? -1 : (((frame & 3U) == 3U) ? 1 : 0);
		break;
	case CLIP_MUSE_MOOD_PAIR:
		pose = (frame & 2U) ? POSE_IDLE_WAVE : POSE_IDLE;
		dy = ((frame >> 1) & 1U) ? -1 : 0;
		break;
	case CLIP_MUSE_MOOD_IDLE:
	default:
		/* ゆったり呼吸しながら時々かわいく片手を振る */
		pose = ((frame & 7U) == 2U || (frame & 7U) == 3U) ? POSE_IDLE_WAVE : POSE_IDLE;
		dy = ((frame >> 1) & 1U) ? -1 : 0;
		break;
	}

	int bx = x0 + dx;
	int by = y0 + dy;

	/* 1. 標準 Pixel Muse 本体シルエット（フード・顔パネル枠・手足）を描画 */
	const uint32_t *rows = clip_muse_poses[pose];

	for (int y = 0; y < CLIP_MUSE_ART_H; y++) {
		uint32_t bits = rows[y];

		for (int x = 0; x < CLIP_MUSE_ART_W; x++) {
			if (bits & (0x80000000U >> x)) {
				muse_art_px(oled, bx, by, x, y, true);
			}
		}
	}

	/* 2. 顔パネル内（y=12..19 付近）に標準ビーズ目・口・ほっぺを描画 */
	switch (mood) {
	case CLIP_MUSE_MOOD_TALKING:
		/* まんまるビーズ目（左上に白ハイライト）＋お口パクパク */
		muse_art_rect(oled, bx, by, 11, 13, 3, 3, false);
		muse_art_px(oled, bx, by, 11, 13, true);
		muse_art_rect(oled, bx, by, 18, 13, 3, 3, false);
		muse_art_px(oled, bx, by, 18, 13, true);
		if (frame & 1U) {
			muse_art_rect(oled, bx, by, 14, 17, 4, 2, false);
		} else {
			muse_art_rect(oled, bx, by, 15, 17, 2, 2, false);
		}
		/* 音波エフェクト ')' -> '))' */
		clip_oled_pixel(oled, bx + 31, by + 11, true);
		clip_oled_pixel(oled, bx + 32, by + 12, true);
		clip_oled_pixel(oled, bx + 32, by + 13, true);
		clip_oled_pixel(oled, bx + 31, by + 14, true);
		if (frame & 1U) {
			clip_oled_pixel(oled, bx + 33, by + 10, true);
			clip_oled_pixel(oled, bx + 34, by + 12, true);
			clip_oled_pixel(oled, bx + 34, by + 13, true);
			clip_oled_pixel(oled, bx + 33, by + 15, true);
		}
		break;

	case CLIP_MUSE_MOOD_THINKING: {
		/* 左右キョロキョロ視線＋考え口 */
		int gx = (frame & 2U) ? 1 : 0;

		muse_art_rect(oled, bx, by, 11 + gx, 13, 3, 3, false);
		muse_art_px(oled, bx, by, 11 + gx, 13, true);
		muse_art_rect(oled, bx, by, 18 + gx, 13, 3, 3, false);
		muse_art_px(oled, bx, by, 18 + gx, 13, true);
		muse_art_px(oled, bx, by, 15, 18, false);
		muse_art_px(oled, bx, by, 16, 18, false);
		muse_art_px(oled, bx, by, 17, 17, false);
		/* 周囲を回るキラキラ思考ドット */
		muse_art_sparkle(oled, bx + 3, by + 6, (frame % 3U) == 0U);
		muse_art_sparkle(oled, bx + 29, by + 5, (frame % 3U) == 1U);
		muse_art_sparkle(oled, bx + 28, by + 11, (frame % 3U) == 2U);
		break;
	}

	case CLIP_MUSE_MOOD_SPEAKING:
		/* 標準の嬉しいアーチ目 ^ ^ ＋元気な笑顔 */
		muse_art_px(oled, bx, by, 10, 15, false);
		muse_art_px(oled, bx, by, 11, 14, false);
		muse_art_px(oled, bx, by, 12, 14, false);
		muse_art_px(oled, bx, by, 13, 15, false);

		muse_art_px(oled, bx, by, 18, 15, false);
		muse_art_px(oled, bx, by, 19, 14, false);
		muse_art_px(oled, bx, by, 20, 14, false);
		muse_art_px(oled, bx, by, 21, 15, false);

		muse_art_rect(oled, bx, by, 14, 17, 4, (frame & 1U) ? 2 : 1, false);
		/* キラキラ星 */
		muse_art_sparkle(oled, bx + 3, by + 5, (frame & 1U) != 0U);
		muse_art_sparkle(oled, bx + 29, by + 4, (frame & 1U) == 0U);
		break;

	case CLIP_MUSE_MOOD_ERROR:
		/* 標準の X X 目＋フラット口 */
		muse_art_px(oled, bx, by, 11, 13, false);
		muse_art_px(oled, bx, by, 13, 13, false);
		muse_art_px(oled, bx, by, 12, 14, false);
		muse_art_px(oled, bx, by, 11, 15, false);
		muse_art_px(oled, bx, by, 13, 15, false);

		muse_art_px(oled, bx, by, 18, 13, false);
		muse_art_px(oled, bx, by, 20, 13, false);
		muse_art_px(oled, bx, by, 19, 14, false);
		muse_art_px(oled, bx, by, 18, 15, false);
		muse_art_px(oled, bx, by, 20, 15, false);

		muse_art_rect(oled, bx, by, 14, 18, 4, 1, false);
		break;

	case CLIP_MUSE_MOOD_PAIR:
	case CLIP_MUSE_MOOD_IDLE:
	default:
		/* 標準ビーズ目（8フレームに1回まばたき）＋にっこり口＋キラキラ */
		if ((frame & 7U) == 7U) {
			muse_art_px(oled, bx, by, 11, 14, false);
			muse_art_px(oled, bx, by, 12, 15, false);
			muse_art_px(oled, bx, by, 13, 14, false);

			muse_art_px(oled, bx, by, 18, 14, false);
			muse_art_px(oled, bx, by, 19, 15, false);
			muse_art_px(oled, bx, by, 20, 14, false);
		} else {
			muse_art_rect(oled, bx, by, 11, 13, 3, 3, false);
			muse_art_px(oled, bx, by, 11, 13, true);
			muse_art_rect(oled, bx, by, 18, 13, 3, 3, false);
			muse_art_px(oled, bx, by, 18, 13, true);
		}
		muse_art_px(oled, bx, by, 14, 17, false);
		muse_art_px(oled, bx, by, 15, 18, false);
		muse_art_px(oled, bx, by, 16, 18, false);
		muse_art_px(oled, bx, by, 17, 17, false);
		/* 周囲の小さなキラキラ星 */
		muse_art_sparkle(oled, bx + 3, by + 6, (frame & 3U) == 0U);
		muse_art_sparkle(oled, bx + 29, by + 5, (frame & 3U) == 2U);
		break;
	}
}

/* 右上用の小さなバッテリーアイコン（13x7 px）を描画する */
static inline void clip_muse_draw_battery(struct clip_oled *oled, int x, int y, uint8_t pct)
{
	/* 外枠（11x7）＋右端端子（2x3） */
	clip_oled_hline(oled, x, y, 11);
	clip_oled_hline(oled, x, y + 6, 11);
	for (int dy = 1; dy < 6; dy++) {
		clip_oled_pixel(oled, x, y + dy, true);
		clip_oled_pixel(oled, x + 10, y + dy, true);
	}
	clip_oled_fill_rect(oled, x + 11, y + 2, 2, 3, true);

	/* 残量バー（最大 7px 幅） */
	int bars = (pct * 7 + 50) / 100;

	if (bars > 7) {
		bars = 7;
	}
	if (bars > 0) {
		clip_oled_fill_rect(oled, x + 2, y + 2, bars, 3, true);
	}
}

#endif /* CLIP_MUSE_ART_HEADER_H */
