/*
 * Seeed Studio reSpeaker Clip 向けボードフック実装
 *
 * - HFXO (32MHz) / LFXO (32.768kHz) 水晶発振子の内蔵負荷容量設定（公式値準拠）
 * - nPM1300 PMIC からのバッテリー電圧（mV）および USB VBUS 検出
 * - CH1115 0.5インチ OLED（88x48）:
 *     点滅パターンでも画面全体をチカチカ消さず、右上の状態ドットのみ点滅させ
 *     テキスト（状態・BLE名・バッテリー%）を常にくっきり読めるように表示する。
 *     最後の操作・通知から 3 秒経過すると自動でチャージポンプごと SUSPEND して省電力化。
 * - P1.06（nPM1300 BUCK1）による非ブロッキング・バイブレーション制御
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/npm13xx_charger.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/atomic.h>
#include <hal/nrf_oscillators.h>

#include <clip_oled.h>
#include "clip_muse_art.h"
#include "clip_side_chat.h"
#if defined(CONFIG_CLIP_USB_DFU_DEFAULT_CDC)
#include <zephyr/drivers/uart.h>
#endif

#include "mg_app.h"
#include "mg_audio.h"
#include "mg_battery.h"
#include "mg_identity.h"
#include "mg_led.h"
#include "mg_transport.h"
#include "mg_usb.h"

LOG_MODULE_REGISTER(clip_board, CONFIG_MG_LOG_LEVEL);

/* 公式 ReSpeaker Clip の水晶内蔵負荷容量（外部コンデンサ未実装のため必須） */
#define CLIP_HFXO_CAPVALUE     60U
#define CLIP_LFXO_INTCAP       1U /* 6 pF */

/* バイブレーションモーター駆動ピン（P1.06 -> nPM1300 GPIO1 -> BUCK1 3.3V） */
#define CLIP_HAPTIC_PIN        6
#define CLIP_HAPTIC_MAX_MS     200U
/* 最後の表示更新から OLED チャージポンプ完全停止（SUSPEND）までの猶予時間 */
#define CLIP_OLED_IDLE_OFF_MS  3500
/* OLED 点灯中の MUSE ドット絵アニメーション更新間隔（4 fps、消灯時は完全停止） */
#define CLIP_OLED_ANIM_MS      250
/* 起動時の初回表示遅延（BLE 初期化・バッテリー初回計測後に描画） */
#define CLIP_BOOT_SHOW_MS      1200
/* ダブルクリック認識時間（1回目の短押し解放から2回目の押下まで） */
#define CLIP_DOUBLE_CLICK_MS   500

static const struct device *const charger_dev = DEVICE_DT_GET(DT_NODELABEL(npm1300_charger));
static const struct device *const gpio1_dev = DEVICE_DT_GET(DT_NODELABEL(gpio1));
static const struct device *const oled_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct device *const keys_dev = DEVICE_DT_GET(DT_PARENT(DT_ALIAS(sw0)));

static struct clip_oled oled_ctx;
static bool oled_initialized;
static bool oled_suspended;
static bool oled_awake_on_screen;
static bool cue_dot_on;
static uint8_t oled_anim_frame;
static atomic_t cached_usb_present = ATOMIC_INIT(0);
static atomic_t setup_complete = ATOMIC_INIT(0);
static int64_t press_down_ms;
static int64_t last_short_tap_ms;

static struct k_work_delayable oled_suspend_work;
static struct k_work_delayable oled_anim_work;
static struct k_work_delayable peek_show_work;
static struct k_work_delayable mode_toggle_work;
static struct k_work_delayable haptic_off_work;
static struct k_work_delayable haptic_second_work;

/* ============================================================================
 * 水晶発振子の内蔵負荷容量初期化（POST_KERNEL で最優先設定）
 * ============================================================================ */

static int clip_xo_cap_init(void)
{
	NRF_OSCILLATORS->XOSC32MCAPS =
		(OSCILLATORS_XOSC32MCAPS_ENABLE_Enabled << OSCILLATORS_XOSC32MCAPS_ENABLE_Pos) |
		(CLIP_HFXO_CAPVALUE << OSCILLATORS_XOSC32MCAPS_CAPVALUE_Pos);
	NRF_OSCILLATORS->XOSC32KI.INTCAP = CLIP_LFXO_INTCAP;
	return 0;
}
SYS_INIT(clip_xo_cap_init, POST_KERNEL, 0);

/* ============================================================================
 * バイブレーション（非ブロッキング駆動、待機時 0uA）
 * ============================================================================ */

static void haptic_off_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (device_is_ready(gpio1_dev)) {
		(void)gpio_pin_set(gpio1_dev, CLIP_HAPTIC_PIN, 0);
	}
}

static void haptic_pulse_async(uint32_t duration_ms)
{
	if (duration_ms == 0 || !device_is_ready(gpio1_dev)) {
		return;
	}
	uint32_t pulse_ms = MIN(duration_ms, CLIP_HAPTIC_MAX_MS);

	(void)gpio_pin_set(gpio1_dev, CLIP_HAPTIC_PIN, 1);
	k_work_reschedule(&haptic_off_work, K_MSEC(pulse_ms));
}

static void haptic_second_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	haptic_pulse_async(45);
}

/* モード切替用の短いダブルバイブ（45ms -> 70ms休止 -> 45ms） */
static void haptic_double_pulse_async(void)
{
	haptic_pulse_async(45);
	k_work_reschedule(&haptic_second_work, K_MSEC(115));
}

void mg_board_buzz(uint16_t freq_hz, uint16_t duration_ms, uint8_t volume)
{
	ARG_UNUSED(freq_hz);
	if (volume == 0) {
		return;
	}
	haptic_pulse_async(duration_ms);
}

/* ============================================================================
 * nPM1300 バッテリー電圧・USB VBUS 検出
 * ============================================================================ */

/*
 * nPM1300 の VBUS 接続状態（USB / 充電ドック給電の有無）を取得する。
 *
 * 注意: sensor_channel_get(SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS) は
 * VBUSINSTATUS レジスタの生ビットフィールド（未接続時の低電圧ビット等を含む）
 * を返すため、非ゼロ判定すると未接続でも真になる。必ずドライバ内で
 * PRESENT ビット（Bit 0）のみをマスクする sensor_attr_get を使用する。
 */
static int clip_read_vbus_present(void)
{
	struct sensor_value val;
	int err;

	if (!device_is_ready(charger_dev)) {
		return -ENODEV;
	}
	err = sensor_attr_get(charger_dev, SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS,
			      SENSOR_ATTR_NPM13XX_CHARGER_VBUS_PRESENT, &val);
	if (err < 0) {
		return err;
	}
	return (val.val1 != 0) ? 1 : 0;
}

int mg_battery_read_mv(void)
{
	struct sensor_value val;
	int err;

	if (!device_is_ready(charger_dev)) {
		return -ENODEV;
	}
	err = sensor_sample_fetch(charger_dev);
	if (err < 0) {
		return err;
	}
	err = sensor_channel_get(charger_dev, SENSOR_CHAN_GAUGE_VOLTAGE, &val);
	if (err < 0) {
		return err;
	}
	int mv = val.val1 * 1000 + val.val2 / 1000;

	/* 電圧計測時に VBUS 接続状態もキャッシュし、OLED 描画時の不要な I2C 通信を省く */
	int vbus = clip_read_vbus_present();

	if (vbus >= 0) {
		atomic_set(&cached_usb_present, vbus);
	}
	return mv;
}

int mg_usb_present(void)
{
	int present = clip_read_vbus_present();

	if (present < 0) {
		return -ENOTSUP;
	}
	atomic_set(&cached_usb_present, present);
	return present;
}

/* ============================================================================
 * CH1115 OLED 超省電力表示（MUSE ドット絵＋正像表示＋自動サスペンド）
 * ============================================================================ */

static void oled_ensure_awake(void)
{
	if (!oled_initialized) {
		return;
	}
	k_work_cancel_delayable(&oled_suspend_work);
	if (oled_suspended) {
		(void)pm_device_action_run(oled_dev, PM_DEVICE_ACTION_RESUME);
		(void)display_set_contrast(oled_dev, 160);
		oled_suspended = false;
	}
	if (!oled_awake_on_screen) {
		(void)display_blanking_off(oled_dev);
		oled_awake_on_screen = true;
	}
}

static void oled_suspend_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!oled_initialized || oled_suspended) {
		return;
	}
	/* 録音中・サイドチャット送信中・ペアリング確認中は画面を落とさない */
	uint32_t f = mg_led_flags();

	if (clip_side_chat_is_active() ||
	    (f & (MG_LED_STREAMING | MG_LED_RECORDING | MG_LED_PAIR_PENDING))) {
		return;
	}
	/* アニメーションタイマーを完全停止し、チャージポンプごと SUSPEND して省電力化 */
	(void)k_work_cancel_delayable(&oled_anim_work);
	(void)pm_device_action_run(oled_dev, PM_DEVICE_ACTION_SUSPEND);
	oled_suspended = true;
	oled_awake_on_screen = false;
}

/* BLE アドバタイズ名の末尾 6 桁（例: 1A2B3C）を返す（右側 8 文字枠に収める） */
static const char *short_ble_id(void)
{
	const char *full = mg_identity_name();

	if (!full || full[0] == '\0') {
		return "BOOT..";
	}
	const char *p = strrchr(full, '-');

	if (p && p[1] != '\0') {
		return p + 1;
	}
	size_t len = strlen(full);

	return (len > 8) ? (full + len - 8) : full;
}

/* 現在のガジェット状態に応じて左側へ MUSE ドット絵、右側へ残量・状態を描画する */
static void oled_render_now(bool dot_on)
{
	uint8_t pct = mg_app_battery_percent();
	int usb = (int)atomic_get(&cached_usb_present);
	uint32_t f = mg_led_flags();
	enum mg_led_link lk = mg_led_link_state();
	enum mg_audio_activity act = mg_audio_activity();
	enum clip_muse_mood mood = CLIP_MUSE_MOOD_IDLE;
	const char *target_label = clip_side_chat_is_main_mode() ? "MAINCHAT" : "SIDECHAT";
	const char *line1 = "READY";
	const char *line2 = "HOLD BTN";

	if (f & MG_LED_RESET_ARMED) {
		mood = CLIP_MUSE_MOOD_ERROR;
		line1 = "RESET?";
		line2 = "RELEASE";
	} else if (f & MG_LED_SAFE_ARMED) {
		mood = CLIP_MUSE_MOOD_ERROR;
		line1 = "SAFE?";
		line2 = "RELEASE";
	} else if (f & MG_LED_PAIR_PENDING) {
		mood = CLIP_MUSE_MOOD_PAIR;
		line1 = "PUSH BTN";
		line2 = "TO PAIR";
	} else if (clip_side_chat_mode_just_switched()) {
		mood = CLIP_MUSE_MOOD_SPEAKING;
		line1 = target_label;
		line2 = "SELECTED";
	} else if (act == MG_AUDIO_LIVE || (f & MG_LED_STREAMING)) {
		mood = CLIP_MUSE_MOOD_TALKING;
		line1 = "TALKING";
		line2 = target_label;
	} else if (clip_side_chat_is_uploading()) {
		mood = CLIP_MUSE_MOOD_THINKING;
		line1 = "SENDING";
		line2 = "SIDECHAT";
	} else if (clip_side_chat_is_no_voice()) {
		mood = CLIP_MUSE_MOOD_IDLE;
		line1 = "NO VOICE";
		line2 = "CANCELED";
	} else if (act == MG_AUDIO_RECORDING || (f & MG_LED_RECORDING)) {
		mood = CLIP_MUSE_MOOD_TALKING;
		line1 = "REC OFF";
		line2 = "SAVING";
	} else {
		switch (mg_led_face()) {
		case MG_LED_FACE_THINKING:
			mood = CLIP_MUSE_MOOD_THINKING;
			line1 = "THINK..";
			line2 = target_label;
			break;
		case MG_LED_FACE_RESPONDING:
			mood = CLIP_MUSE_MOOD_SPEAKING;
			line1 = "MUSE";
			line2 = "REPLY!";
			break;
		case MG_LED_FACE_DONE:
			mood = CLIP_MUSE_MOOD_SPEAKING;
			line1 = "DONE!";
			line2 = target_label;
			break;
		case MG_LED_FACE_ERROR:
			mood = CLIP_MUSE_MOOD_ERROR;
			line1 = "RETRY";
			line2 = short_ble_id();
			break;
		default:
			if (!atomic_get(&setup_complete)) {
				mood = CLIP_MUSE_MOOD_PAIR;
				line1 = "PAIR APP";
				line2 = short_ble_id();
			} else if (lk == MG_LED_LINK_READY || lk == MG_LED_LINK_SESSION) {
				mood = CLIP_MUSE_MOOD_IDLE;
				line1 = target_label;
				line2 = "HOLD BTN";
			} else {
				mood = CLIP_MUSE_MOOD_PAIR;
				line1 = "WAIT APP";
				line2 = short_ble_id();
			}
			break;
		}
	}

	clip_oled_clear(&oled_ctx);

	/* 左側（x=2, y=5）にアニメーション付き 32x38 標準 Pixel Muse を描画 */
	clip_muse_draw(&oled_ctx, 2, 5, mood, oled_anim_frame);

	/* 右側（x=38..87）: 上段にバッテリーアイコン＋%＋状態ドット */
	clip_muse_draw_battery(&oled_ctx, 38, 2, pct);
	clip_oled_printf(&oled_ctx, 54, 2, "%u%%%s", pct, (usb > 0) ? "+" : "");
	if (dot_on) {
		clip_oled_fill_rect(&oled_ctx, CLIP_OLED_W - 4, 2, 3, 3, true);
	}
	clip_oled_hline(&oled_ctx, 38, 12, CLIP_OLED_W - 38);

	/* 右側 中段・下段に状態テキスト（最大 8 文字） */
	clip_oled_text(&oled_ctx, 38, 18, line1);
	clip_oled_text(&oled_ctx, 38, 31, line2);

	/* clip_oled_flush() でそのまま正像送信（不要な左右ミラー反転を廃止） */
	clip_oled_flush(&oled_ctx);
}

/* OLED 点灯中のみ 250ms ごとにアニメーションフレームを進める（消灯時は完全停止） */
static void oled_anim_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!oled_initialized || oled_suspended || !oled_awake_on_screen) {
		return;
	}
	oled_anim_frame++;
	oled_render_now(cue_dot_on);
	k_work_reschedule(&oled_anim_work, K_MSEC(CLIP_OLED_ANIM_MS));
}

static void peek_show_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!oled_initialized) {
		return;
	}
	(void)mg_battery_read_mv();
	oled_ensure_awake();
	oled_render_now(cue_dot_on);
	k_work_reschedule(&oled_anim_work, K_MSEC(CLIP_OLED_ANIM_MS));
	k_work_reschedule(&oled_suspend_work, K_MSEC(CLIP_OLED_IDLE_OFF_MS));

	const struct device *ext_flash = DEVICE_DT_GET(DT_NODELABEL(spi_flash));
	const struct flash_area *qfa = NULL;
	int qrc = flash_area_open(FIXED_PARTITION_ID(audio_queue_partition), &qfa);
	if (qfa) {
		flash_area_close(qfa);
	}
	LOG_INF("clip_board: name=%s setup=%d link=%s bat=%u%% (%d mV) usb=%d flash=%d qrc=%d",
		mg_identity_name(), (int)atomic_get(&setup_complete),
		mg_led_link_name(mg_led_link_state()), mg_app_battery_percent(),
		mg_app_battery_mv(), (int)atomic_get(&cached_usb_present),
		device_is_ready(ext_flash) ? 1 : 0, qrc);
}

void mg_board_setup_state(bool complete)
{
	atomic_set(&setup_complete, complete ? 1 : 0);
}

bool mg_board_cue_ready(void)
{
	return oled_initialized;
}

int mg_board_cue_set(bool on)
{
	if (!oled_initialized) {
		return -ENODEV;
	}

	cue_dot_on = on;
	if (on) {
		oled_ensure_awake();
		oled_render_now(true);
		k_work_reschedule(&oled_anim_work, K_MSEC(CLIP_OLED_ANIM_MS));
		/* 録音・ペアリング以外の単発点灯が終わった後 3.5 秒で自動サスペンド */
		k_work_reschedule(&oled_suspend_work, K_MSEC(CLIP_OLED_IDLE_OFF_MS));
		return 0;
	}

	/* 画面全体を消してチカチカさせず、点灯中なら右上ドットだけ消して 3.5 秒後にサスペンド */
	if (oled_awake_on_screen) {
		oled_render_now(false);
		k_work_reschedule(&oled_suspend_work, K_MSEC(CLIP_OLED_IDLE_OFF_MS));
	}
	return 0;
}

/* ============================================================================
 * 短押し（タップ）時のステータス表示＋軽いバイブフィードバック
 * ============================================================================ */

static void mode_toggle_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (clip_side_chat_toggle_mode()) {
		haptic_double_pulse_async();
		k_work_reschedule(&peek_show_work, K_NO_WAIT);
	}
}

static void on_clip_button_event(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY || evt->code != INPUT_KEY_ENTER) {
		return;
	}
	if (evt->value != 0) {
		press_down_ms = k_uptime_get();
		/* 押した瞬間に明確な触覚フィードバック（60ms）＋即座に OLED を点灯 */
		haptic_pulse_async(60);
		k_work_reschedule(&peek_show_work, K_NO_WAIT);
	} else {
		int64_t now_ms = k_uptime_get();
		int64_t held_ms = now_ms - press_down_ms;

		/* 短押し（<250ms）を 450ms 以内に 2 回繰り返したら SIDECHAT <-> MAINCHAT 切替 */
		if (held_ms < CONFIG_MG_HOLD_MS) {
			if (atomic_get(&setup_complete) && last_short_tap_ms != 0 &&
			    (press_down_ms - last_short_tap_ms) <= CLIP_DOUBLE_CLICK_MS) {
				last_short_tap_ms = 0;
				k_work_reschedule_for_queue(mg_app_wq(), &mode_toggle_work,
							    K_NO_WAIT);
			} else {
				last_short_tap_ms = now_ms;
				k_work_reschedule(&peek_show_work, K_NO_WAIT);
			}
		} else {
			last_short_tap_ms = 0;
			k_work_reschedule(&oled_suspend_work, K_MSEC(CLIP_OLED_IDLE_OFF_MS));
		}
	}
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_PARENT(DT_ALIAS(sw0))), on_clip_button_event, NULL);

/* ============================================================================
 * 起動時初期化（SYS_INIT）
 * ============================================================================ */

static int clip_board_hooks_init(void)
{
	k_work_init_delayable(&haptic_off_work, haptic_off_fn);
	k_work_init_delayable(&haptic_second_work, haptic_second_fn);
	k_work_init_delayable(&oled_suspend_work, oled_suspend_fn);
	k_work_init_delayable(&oled_anim_work, oled_anim_fn);
	k_work_init_delayable(&peek_show_work, peek_show_fn);
	k_work_init_delayable(&mode_toggle_work, mode_toggle_fn);

	/*
	 * Zephyr の gpio-keys ドライバは CONFIG_PM_DEVICE_RUNTIME=y 環境で
	 * gpio_keys_init() 末尾にて pm_device_runtime_enable() を呼び出し、
	 * 起動直後に自動で SUSPEND（GPIO 割り込み無効化＋ピン切断）してしまう。
	 * pm_device_runtime_get() で参照を保持し、物理ボタン割り込みを常時有効化する。
	 */
	if (device_is_ready(keys_dev)) {
		(void)pm_device_runtime_get(keys_dev);
	}

#if defined(CONFIG_CLIP_USB_DFU_DEFAULT_CDC) && defined(CONFIG_UART_INTERRUPT_DRIVEN)
	/* 診断ビルドで USB CDC 受信割り込みを有効化 */
	const struct device *console_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

	if (device_is_ready(console_dev)) {
		uart_irq_rx_enable(console_dev);
	}
#endif

	/* バイブレーションピンを LOW で初期化し、起動確認用に短く 1 回振動 */
	if (device_is_ready(gpio1_dev)) {
		(void)gpio_pin_configure(gpio1_dev, CLIP_HAPTIC_PIN, GPIO_OUTPUT_LOW);
		haptic_pulse_async(80);
	}

	/* CH1115 OLED を準備し、BLE 初期化後にステータスを 3.5 秒表示してからサスペンド */
	if (device_is_ready(oled_dev)) {
		oled_ctx.dev = oled_dev;
		oled_initialized = true;
		oled_suspended = false;
		oled_awake_on_screen = false;
		(void)display_set_contrast(oled_dev, 160);
		k_work_reschedule(&peek_show_work, K_MSEC(CLIP_BOOT_SHOW_MS));
	}

	return 0;
}

SYS_INIT(clip_board_hooks_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
