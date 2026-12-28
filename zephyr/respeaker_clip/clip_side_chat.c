/*
 * Seeed Studio reSpeaker Clip 向け 専用サイドチャット音声送信実装
 *
 * - Wi-Fi 不使用（BLE 専用・超省電力）のまま mg_vm_session 経由で
 *   POST /chat/stream へ専用 session_id（ZMS 永続 UUID v4）付き音声メモを送信。
 * - 160 KB の RAM リングバッファ（16 kHz 16-bit モノラル約 5 秒分の余裕）と
 *   録音中のリアルタイム並列ストリーミングにより、VM セッション復帰待ちの間も
 *   冒頭欠落ゼロ・長時間の話しかけにも対応。
 * - 録音終了直後に PDM マイク電源（LDO1 + P1.14）を即座に遮断し、
 *   返答完了後は mg_vm_wait_active() を false に戻して VM セッションも自動クローズ。
 */

#include "clip_side_chat.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>

#include "mg_app.h"
#include "mg_audio.h"
#include "mg_connparam.h"
#include "mg_core.h"
#include "mg_envelope.h"
#include "mg_hpf.h"
#include "mg_led.h"
#include "mg_psa.h"
#include "mg_setup_store.h"
#include "mg_transport.h"
#include "mg_vm_link.h"
#include "mg_vm_session.h"

LOG_MODULE_REGISTER(clip_side_chat, CONFIG_MG_LOG_LEVEL);

/* ZMS 設定キー（mg/ 配下のためファクトリーリセット時に自動でクリアされる） */
#define CLIP_SID_SETTINGS_KEY  "mg/clip_sid"
#define CLIP_MODE_SETTINGS_KEY "mg/clip_mode"
#define CLIP_SID_LEN           36
#define CLIP_MODE_SWITCH_MS    2200

/* 録音パラメータ（ESP32 CoreP4X の音声メモと同一の 16 kHz / 16-bit モノラル WAV） */
#define CLIP_SC_SAMPLE_RATE   16000U
#define CLIP_SC_WAV_HDR_LEN   44U
#define CLIP_SC_POSTROLL_MS   200
#define CLIP_SC_MAX_REC_MS    30000
#define CLIP_SC_OPEN_WAIT_MS  12000
#define CLIP_SC_REPLY_WAIT_MS 45000

/* 160 KB RAM リングバッファ（16 kHz 16-bit = 32 KB/s なので約 5 秒の吸収余裕） */
#define CLIP_SC_RING_SIZE        163840U
/* 発話検知前に保持する最大プレロール量（2 秒 = 64 KB。長めの無言ホールドでも頭切れしない） */
#define CLIP_SC_PREROLL_MAX      65536U
/* 3 の倍数バイトずつ Base64 エンコードすることでストリーム途中の '=' パディングを防ぐ */
#define CLIP_SC_BIN_CHUNK        1536U
#define CLIP_SC_B64_CHUNK        ((CLIP_SC_BIN_CHUNK / 3U) * 4U) /* 2048 B */

/*
 * 発話検知（無音キャンセル）しきい値:
 * - DC オフセット除去（mg_hpf 30 Hz）後の 10 ms ブロック RMS で判定。
 * - reSpeaker Clip (+16 dB PDM) の静かな室内フロアは ~60-250 RMS、
 *   胸元距離の小さめの発話で ~450-1000+ RMS のため、しきい値を 380 RMS に設定。
 * - ボタン押下/解放のクリック音（10-30 ms）を弾くため、
 *   連続 40 ms 以上（4 ブロック）かつ合計 80 ms 以上（8 ブロック）の有音で発話確定とする。
 */
#define CLIP_SC_VAD_RMS_THRESH   380U
#define CLIP_SC_VAD_MEAN_SQ_MIN  ((uint64_t)CLIP_SC_VAD_RMS_THRESH * CLIP_SC_VAD_RMS_THRESH)
#define CLIP_SC_VAD_MIN_BLOCKS   8U
#define CLIP_SC_VAD_MIN_STREAK   4U
#define CLIP_SC_NO_VOICE_SHOW_MS 2500

#define CLIP_SC_NOTE_FIELDS                                                                        \
	"\"message\":\"\",\"output_modality\":\"text\",\"device\":\"mcu-wearable\","               \
	"\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\","                               \
	"\"filename\":\"voice_note.wav\",\"data_base64\":\""
#define CLIP_SC_NOTE_TAIL "\"}]}"

enum sc_state {
	SC_IDLE = 0,
	SC_CAPTURING,
	SC_UPLOADING,
	SC_WAIT_REPLY,
};

static uint8_t pcm_ring[CLIP_SC_RING_SIZE];
static struct k_spinlock ring_lock;
static uint32_t ring_head;
static uint32_t ring_tail;
static uint32_t ring_count;
static uint32_t ring_dropped;

/* Base64 送信・エンベロープ組み立て用作業バッファ（mg_app_wq 専用） */
static uint8_t bin_stage[CLIP_SC_BIN_CHUNK];
static char b64_stage[CLIP_SC_B64_CHUNK + sizeof(CLIP_SC_NOTE_TAIL) + 8];
static uint8_t env_stage[CLIP_SC_B64_CHUNK + 128];

static char side_chat_id[CLIP_SID_LEN + 1];
static bool side_chat_id_loaded;
static atomic_t main_chat_mode = ATOMIC_INIT(0); /* 0: SIDECHAT, 1: MAINCHAT */
static atomic_t chat_mode_loaded = ATOMIC_INIT(0);
static int64_t mode_switched_until_ms;

static atomic_t sc_state_atomic = ATOMIC_INIT(SC_IDLE);
static atomic_t rec_want = ATOMIC_INIT(0);
static atomic_t rec_active = ATOMIC_INIT(0);
static atomic_t audio_eof = ATOMIC_INIT(0);
static atomic_t voice_detected = ATOMIC_INIT(0);

static bool btn_held;
static bool turn_started;
static bool press_intercepted;
static int64_t next_stream_id = 2;
static int64_t active_stream_id;
static bool stream_opened;
static bool wav_hdr_pending;
static bool vm_nudged;
static int32_t stream_http_status;
static int64_t state_since_ms;
static int64_t no_voice_until_ms;
static uint32_t total_sent_bytes;
static uint32_t last_vad_active_blocks;
static uint32_t last_vad_max_streak;
static uint32_t last_vad_peak_rms;

static struct k_work_delayable hold_work;
static struct k_work_delayable postroll_work;
static struct k_work_delayable pump_work;

static K_SEM_DEFINE(audio_wake_sem, 0, 1);

/* ============================================================================
 * リングバッファ操作（音声スレッド ⇔ mg_app_wq 間で安全に受け渡し）
 * ============================================================================ */

static void ring_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&ring_lock);

	ring_head = 0;
	ring_tail = 0;
	ring_count = 0;
	ring_dropped = 0;
	k_spin_unlock(&ring_lock, key);
}

static void ring_push(const uint8_t *data, size_t len, bool preroll_trim)
{
	k_spinlock_key_t key = k_spin_lock(&ring_lock);

	/* 発話未確定の間は最新 2 秒分のプレロールだけ保持し、無言長押しでの溢れを防ぐ */
	if (preroll_trim && len < CLIP_SC_PREROLL_MAX && ring_count + len > CLIP_SC_PREROLL_MAX) {
		uint32_t trim = (ring_count + (uint32_t)len) - CLIP_SC_PREROLL_MAX;

		ring_tail = (ring_tail + trim) % CLIP_SC_RING_SIZE;
		ring_count -= trim;
	}

	uint32_t space = CLIP_SC_RING_SIZE - ring_count;

	if (len > space) {
		ring_dropped += (uint32_t)(len - space);
		len = space;
	}
	uint32_t first = MIN((uint32_t)len, CLIP_SC_RING_SIZE - ring_head);

	memcpy(&pcm_ring[ring_head], data, first);
	if (len > first) {
		memcpy(&pcm_ring[0], data + first, len - first);
	}
	ring_head = (ring_head + (uint32_t)len) % CLIP_SC_RING_SIZE;
	ring_count += (uint32_t)len;
	k_spin_unlock(&ring_lock, key);
}

static uint32_t ring_used(void)
{
	k_spinlock_key_t key = k_spin_lock(&ring_lock);
	uint32_t n = ring_count;

	k_spin_unlock(&ring_lock, key);
	return n;
}

static size_t ring_pop(uint8_t *out, size_t max_len)
{
	k_spinlock_key_t key = k_spin_lock(&ring_lock);
	uint32_t take = MIN((uint32_t)max_len, ring_count);
	uint32_t first = MIN(take, CLIP_SC_RING_SIZE - ring_tail);

	if (take > 0) {
		memcpy(out, &pcm_ring[ring_tail], first);
		if (take > first) {
			memcpy(out + first, &pcm_ring[0], take - first);
		}
		ring_tail = (ring_tail + take) % CLIP_SC_RING_SIZE;
		ring_count -= take;
	}
	k_spin_unlock(&ring_lock, key);
	return (size_t)take;
}

/* ============================================================================
 * 永続サイドチャット UUID v4 管理（ZMS 設定保存）
 * ============================================================================ */

static int sid_load_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		       void *param)
{
	ARG_UNUSED(key);
	ARG_UNUSED(param);
	if (len == CLIP_SID_LEN) {
		ssize_t n = read_cb(cb_arg, side_chat_id, CLIP_SID_LEN);

		if (n == CLIP_SID_LEN) {
			side_chat_id[CLIP_SID_LEN] = '\0';
		}
	}
	return 0;
}

static void generate_and_save_side_chat_id(void)
{
	uint8_t rnd[16];

	if (mg_psa_random(rnd, sizeof(rnd)) != 0) {
		/* PSA 乱数取得失敗時はアップタイムベースのフォールバック */
		uint64_t t = (uint64_t)k_uptime_get();

		for (size_t i = 0; i < sizeof(rnd); i++) {
			rnd[i] = (uint8_t)((t >> ((i & 7) * 8)) ^ (i * 0x5AU + 0xA5U));
		}
	}
	/* RFC 4122 UUID v4 ビット整形 */
	rnd[6] = (rnd[6] & 0x0FU) | 0x40U;
	rnd[8] = (rnd[8] & 0x3FU) | 0x80U;

	snprintf(side_chat_id, sizeof(side_chat_id),
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", rnd[0],
		 rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7], rnd[8], rnd[9], rnd[10],
		 rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
	side_chat_id_loaded = true;
	(void)settings_save_one(CLIP_SID_SETTINGS_KEY, side_chat_id, CLIP_SID_LEN);
	LOG_INF("clip_side_chat: created dedicated side chat id");
}

static void ensure_side_chat_id(void)
{
	if (!side_chat_id_loaded) {
		side_chat_id[0] = '\0';
		(void)settings_load_subtree_direct(CLIP_SID_SETTINGS_KEY, sid_load_cb, NULL);
		side_chat_id_loaded = true;
	}
	if (strlen(side_chat_id) != CLIP_SID_LEN) {
		generate_and_save_side_chat_id();
	}
}

static int mode_load_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			void *param)
{
	uint8_t val = 0;

	ARG_UNUSED(key);
	ARG_UNUSED(param);
	if (len == sizeof(val) && read_cb(cb_arg, &val, sizeof(val)) == (ssize_t)sizeof(val)) {
		atomic_set(&main_chat_mode, (val != 0) ? 1 : 0);
	}
	return 0;
}

static void ensure_chat_mode_loaded(void)
{
	if (atomic_cas(&chat_mode_loaded, 0, 1)) {
		(void)settings_load_subtree_direct(CLIP_MODE_SETTINGS_KEY, mode_load_cb, NULL);
	}
}

/* ============================================================================
 * ストリーミング WAV ヘッダおよび Base64 エンコーダ
 * ============================================================================ */

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void make_streaming_wav_header(uint8_t hdr[CLIP_SC_WAV_HDR_LEN], uint32_t rate)
{
	memcpy(hdr, "RIFF", 4);
	put_le32(hdr + 4, UINT32_MAX);
	memcpy(hdr + 8, "WAVEfmt ", 8);
	put_le32(hdr + 16, 16U);
	put_le16(hdr + 20, 1U); /* PCM */
	put_le16(hdr + 22, 1U); /* モノラル */
	put_le32(hdr + 24, rate);
	put_le32(hdr + 28, rate * 2U);
	put_le16(hdr + 32, 2U);
	put_le16(hdr + 34, 16U);
	memcpy(hdr + 36, "data", 4);
	put_le32(hdr + 40, UINT32_MAX);
}

static size_t base64_encode_std(const uint8_t *in, size_t n, char *out)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *o = out;
	size_t i = 0;

	for (; i + 2U < n; i += 3U) {
		uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1U] << 8) | in[i + 2U];

		*o++ = tbl[(v >> 18) & 63U];
		*o++ = tbl[(v >> 12) & 63U];
		*o++ = tbl[(v >> 6) & 63U];
		*o++ = tbl[v & 63U];
	}
	if (i < n) {
		uint32_t v = ((uint32_t)in[i] << 16) |
			     ((i + 1U < n) ? ((uint32_t)in[i + 1U] << 8) : 0U);

		*o++ = tbl[(v >> 18) & 63U];
		*o++ = tbl[(v >> 12) & 63U];
		*o++ = (i + 1U < n) ? tbl[(v >> 6) & 63U] : '=';
		*o++ = '=';
	}
	return (size_t)(o - out);
}

/* ============================================================================
 * 状態遷移・ストリーム制御（mg_app_wq コンテキスト）
 * ============================================================================ */

static void set_state(enum sc_state st)
{
	atomic_set(&sc_state_atomic, (atomic_val_t)st);
	state_since_ms = k_uptime_get();
}

static void finish_turn(bool ok, const char *reason)
{
	(void)k_work_cancel_delayable(&pump_work);
	atomic_set(&rec_want, 0);
	mg_led_set(MG_LED_STREAMING, false);
	active_stream_id = 0;
	stream_opened = false;
	wav_hdr_pending = false;
	vm_nudged = false;
	stream_http_status = 0;
	set_state(SC_IDLE);

	if (ok) {
		LOG_INF("clip_side_chat: done (%u B sent)", (unsigned int)total_sent_bytes);
		mg_led_set_face(MG_LED_FACE_DONE, reason);
		mg_board_buzz(210, 60, 80);
	} else {
		LOG_WRN("clip_side_chat: failed (%s)", reason ? reason : "error");
		mg_led_set_face(MG_LED_FACE_ERROR, reason);
	}
}

/* 無音・誤長押し時はサーバーへ一切送信せずローカルで静かに破棄する */
static void finish_no_voice(void)
{
	(void)k_work_cancel_delayable(&pump_work);
	atomic_set(&rec_want, 0);
	ring_reset();
	active_stream_id = 0;
	stream_opened = false;
	wav_hdr_pending = false;
	vm_nudged = false;
	stream_http_status = 0;
	no_voice_until_ms = k_uptime_get() + CLIP_SC_NO_VOICE_SHOW_MS;
	set_state(SC_IDLE);
	mg_led_set(MG_LED_STREAMING, false);
	mg_led_set_face(MG_LED_FACE_IDLE, "no voice detected");
	LOG_INF("clip_side_chat: canceled (no voice: active=%u streak=%u peak_rms=%u)",
		(unsigned int)last_vad_active_blocks, (unsigned int)last_vad_max_streak,
		(unsigned int)last_vad_peak_rms);
}

static int open_chat_stream(void)
{
	const char *node = mg_vm_link_node_id();

	if (!node || node[0] == '\0') {
		return -EINVAL;
	}
	ensure_side_chat_id();

	uint8_t rbytes[8];
	char req_id[32];

	if (mg_psa_random(rbytes, sizeof(rbytes)) == 0) {
		snprintf(req_id, sizeof(req_id), "clip-%02x%02x%02x%02x-%02x%02x%02x%02x",
			 rbytes[0], rbytes[1], rbytes[2], rbytes[3], rbytes[4], rbytes[5],
			 rbytes[6], rbytes[7]);
	} else {
		snprintf(req_id, sizeof(req_id), "clip-%lld", (long long)k_uptime_get());
	}

	char head[384];
	int hlen = snprintf(head, sizeof(head),
			    "{\"node_id\":\"%s\",\"session_id\":\"%s\"," CLIP_SC_NOTE_FIELDS, node,
			    side_chat_id);

	if (hlen <= 0 || (size_t)hlen >= sizeof(head)) {
		return -ENOMEM;
	}

	const struct mg_env_header hdrs[3] = {
		{mg_env_str("x-request-id"), mg_env_str(req_id)},
		{mg_env_str("x-app-id"), mg_env_str("hatch-web")},
		{mg_env_str("Content-Type"), mg_env_str("application/json")},
	};
	int64_t sid = next_stream_id++;

	if (sid < 2) {
		sid = 2;
		next_stream_id = 3;
	}

	const struct mg_env_frame f = {
		.stream_id = sid,
		.kind = MG_ENV_REQUEST,
		.verb = mg_env_str("POST"),
		.path = mg_env_str("/chat/stream"),
		.headers = hdrs,
		.n_headers = ARRAY_SIZE(hdrs),
		.body = {(const uint8_t *)head, (size_t)hlen},
		.end_body = false,
	};

	int n = mg_env_encode_request_message(MG_ENV_DAEMON, &f, env_stage, sizeof(env_stage));

	if (n < 0) {
		return n;
	}
	if (mg_vm_session_tx_room() < (size_t)n) {
		return -EAGAIN;
	}
	const struct mg_vm_iov iov = {env_stage, (size_t)n};
	int err = mg_vm_session_sendv(&iov, 1);

	if (err == 0) {
		active_stream_id = sid;
		stream_opened = true;
		stream_http_status = 0;
		total_sent_bytes = (uint32_t)hlen;
		LOG_INF("clip_side_chat: opened stream %lld -> POST /chat/stream",
			(long long)active_stream_id);
	}
	return err;
}

static int send_body_chunk(const uint8_t *data, size_t len, bool end_body)
{
	const struct mg_env_frame f = {
		.stream_id = active_stream_id,
		.kind = MG_ENV_BODY_CHUNK,
		.body = {data, len},
		.end_body = end_body,
	};
	int n = mg_env_encode_request_message(MG_ENV_DAEMON, &f, env_stage, sizeof(env_stage));

	if (n < 0) {
		return n;
	}
	if (mg_vm_session_tx_room() < (size_t)n) {
		return -EAGAIN;
	}
	const struct mg_vm_iov iov = {env_stage, (size_t)n};
	int err = mg_vm_session_sendv(&iov, 1);

	if (err == 0) {
		total_sent_bytes += (uint32_t)len;
	}
	return err;
}

static void pump_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	enum sc_state st = (enum sc_state)atomic_get(&sc_state_atomic);

	if (st == SC_IDLE) {
		return;
	}
	int64_t now = k_uptime_get();

	if (st == SC_WAIT_REPLY) {
		if (now - state_since_ms >= CLIP_SC_REPLY_WAIT_MS) {
			finish_turn(false, "reply timeout");
			return;
		}
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(500));
		return;
	}

	/* 発話が確定するまではストリームも VM セッションも開かず待機し、無音なら破棄する */
	if (atomic_get(&voice_detected) == 0) {
		if (atomic_get(&audio_eof) != 0) {
			finish_no_voice();
			return;
		}
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(40));
		return;
	}

	/* 発話確定後に録音完了（最大長到達または解放直後の発話確定）していればアップロード状態へ遷移 */
	if (st == SC_CAPTURING && atomic_get(&audio_eof) != 0) {
		mg_led_set(MG_LED_STREAMING, false);
		set_state(SC_UPLOADING);
		st = SC_UPLOADING;
		mg_led_set_face(MG_LED_FACE_THINKING, "uploading to side chat");
	}

	/* 発話確定後: BLE を高速（active）モードに維持し、初回のみ VM セッションを起床させる */
	mg_connparam_busy(MG_XFER_WRITE);
	if (!vm_nudged) {
		vm_nudged = true;
		mg_vm_session_user_action();
	}

	if (!mg_vm_session_is_open()) {
		mg_vm_session_reason();
		if (st == SC_UPLOADING && (now - state_since_ms >= CLIP_SC_OPEN_WAIT_MS)) {
			finish_turn(false, "vm session unavailable");
			return;
		}
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(100));
		return;
	}

	if (!stream_opened) {
		int err = open_chat_stream();

		if (err == -EAGAIN || err == -ENOSPC) {
			k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(40));
			return;
		}
		if (err < 0) {
			finish_turn(false, "open stream failed");
			return;
		}
	}

	/* 送信キューに十分な空きがある限りチャンクを連続送出する */
	for (int iter = 0; iter < 4; iter++) {
		bool eof = (atomic_get(&audio_eof) != 0);
		uint32_t hdr_bytes = wav_hdr_pending ? CLIP_SC_WAV_HDR_LEN : 0U;
		uint32_t avail = ring_used() + hdr_bytes;

		if (st == SC_CAPTURING && eof) {
			/* 30 秒上限で自動停止した場合もアップロード状態へ遷移 */
			mg_led_set(MG_LED_STREAMING, false);
			set_state(SC_UPLOADING);
			st = SC_UPLOADING;
			mg_led_set_face(MG_LED_FACE_THINKING, "uploading to side chat");
		}
		if (!eof && avail < CLIP_SC_BIN_CHUNK) {
			/* 録音継続中でチャンク未満: 次の PCM 蓄積を待つ */
			k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(25));
			return;
		}

		/* 送信キューの余裕を事前確認（1チャンク + エンベロープ余白） */
		if (mg_vm_session_tx_room() < (CLIP_SC_B64_CHUNK + 64U)) {
			k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(25));
			return;
		}

		if (avail >= CLIP_SC_BIN_CHUNK) {
			bool is_last = eof && (avail == CLIP_SC_BIN_CHUNK);
			size_t offset = 0;

			if (wav_hdr_pending) {
				make_streaming_wav_header(bin_stage, CLIP_SC_SAMPLE_RATE);
				wav_hdr_pending = false;
				offset = CLIP_SC_WAV_HDR_LEN;
			}
			size_t got = offset + ring_pop(&bin_stage[offset], CLIP_SC_BIN_CHUNK - offset);
			size_t b64_len = base64_encode_std(bin_stage, got, b64_stage);

			if (is_last) {
				memcpy(&b64_stage[b64_len], CLIP_SC_NOTE_TAIL,
				       sizeof(CLIP_SC_NOTE_TAIL) - 1);
				b64_len += sizeof(CLIP_SC_NOTE_TAIL) - 1;
			}
			int err = send_body_chunk((const uint8_t *)b64_stage, b64_len, is_last);

			if (err < 0) {
				finish_turn(false, "chunk send failed");
				return;
			}
			if (is_last) {
				LOG_INF("clip_side_chat: upload complete (%u B, dropped %u B)",
					(unsigned int)total_sent_bytes, (unsigned int)ring_dropped);
				set_state(SC_WAIT_REPLY);
				k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(500));
				return;
			}
			continue;
		}

		/* eof == true かつ残りバイト数が CLIP_SC_BIN_CHUNK 未満（最終チャンク） */
		size_t offset = 0;

		if (wav_hdr_pending) {
			make_streaming_wav_header(bin_stage, CLIP_SC_SAMPLE_RATE);
			wav_hdr_pending = false;
			offset = CLIP_SC_WAV_HDR_LEN;
		}
		size_t got = offset + ring_pop(&bin_stage[offset], avail - offset);
		size_t b64_len = base64_encode_std(bin_stage, got, b64_stage);

		memcpy(&b64_stage[b64_len], CLIP_SC_NOTE_TAIL, sizeof(CLIP_SC_NOTE_TAIL) - 1);
		b64_len += sizeof(CLIP_SC_NOTE_TAIL) - 1;

		int err = send_body_chunk((const uint8_t *)b64_stage, b64_len, true);

		if (err < 0) {
			finish_turn(false, "final chunk send failed");
			return;
		}
		LOG_INF("clip_side_chat: upload complete (%u B, dropped %u B)",
			(unsigned int)total_sent_bytes, (unsigned int)ring_dropped);
		set_state(SC_WAIT_REPLY);
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(500));
		return;
	}

	k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(15));
}

/* ============================================================================
 * 音声キャプチャスレッド（録音中のみ稼働・待機時 0% CPU / 0uA）
 * ============================================================================ */

/* 整数平方根（診断ログ用の概算 RMS 算出） */
static uint32_t isqrt_u64(uint64_t x)
{
	uint64_t r = 0;
	uint64_t bit = 1ULL << 62;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

static void audio_thread_fn(void *p1, void *p2, void *p3)
{
	static int16_t pcm_block[MG_AUDIO_BLOCK_SAMPLES];
	static struct mg_hpf mic_hpf;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	mg_hpf_init(&mic_hpf, CONFIG_MG_MIC_HPF_HZ, CLIP_SC_SAMPLE_RATE);

	for (;;) {
		(void)k_sem_take(&audio_wake_sem, K_FOREVER);
		if (!atomic_get(&rec_want)) {
			continue;
		}

		ring_reset();
		mg_hpf_reset(&mic_hpf);
		atomic_set(&audio_eof, 0);
		atomic_set(&voice_detected, 0);
		atomic_set(&rec_active, 1);

		uint32_t active_blocks = 0;
		uint32_t active_streak = 0;
		uint32_t max_streak = 0;
		uint64_t max_mean_sq = 0;

		int err = mg_audio_src_start(CLIP_SC_SAMPLE_RATE);

		if (err < 0) {
			LOG_ERR("clip_side_chat: mic start failed (%d)", err);
			atomic_set(&rec_want, 0);
			atomic_set(&rec_active, 0);
			atomic_set(&audio_eof, 1);
			k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_NO_WAIT);
			continue;
		}

		int64_t start_ms = k_uptime_get();

		while (atomic_get(&rec_want)) {
			if (k_uptime_get() - start_ms >= CLIP_SC_MAX_REC_MS) {
				LOG_WRN("clip_side_chat: max recording duration reached");
				atomic_set(&rec_want, 0);
				break;
			}
			int r = mg_audio_src_read(pcm_block, 100);

			if (r > 0) {
				/* PDM マイク特有の DC オフセットを除去してから判定・蓄積する */
				mg_hpf_run(&mic_hpf, pcm_block, (size_t)r);

				bool voice_ok = (atomic_get(&voice_detected) != 0);

				if (!voice_ok) {
					uint64_t sum_sq = 0;

					for (int i = 0; i < r; i++) {
						int32_t s = pcm_block[i];

						sum_sq += (uint64_t)(s * s);
					}
					uint64_t mean_sq = sum_sq / (uint64_t)r;

					if (mean_sq > max_mean_sq) {
						max_mean_sq = mean_sq;
					}
					if (mean_sq >= CLIP_SC_VAD_MEAN_SQ_MIN) {
						active_blocks++;
						active_streak++;
						if (active_streak > max_streak) {
							max_streak = active_streak;
						}
						if (active_blocks >= CLIP_SC_VAD_MIN_BLOCKS &&
						    max_streak >= CLIP_SC_VAD_MIN_STREAK) {
							atomic_set(&voice_detected, 1);
							voice_ok = true;
							k_work_reschedule_for_queue(
								mg_app_wq(), &pump_work, K_NO_WAIT);
						}
					} else {
						active_streak = 0;
					}
				}

				ring_push((const uint8_t *)pcm_block, (size_t)r * sizeof(int16_t),
					  !voice_ok);
			} else if (r != -EAGAIN && r != -ETIMEDOUT) {
				LOG_WRN("clip_side_chat: mic read err (%d)", r);
				break;
			}
		}

		last_vad_active_blocks = active_blocks;
		last_vad_max_streak = max_streak;
		last_vad_peak_rms = isqrt_u64(max_mean_sq);

		/* 録音終了直後に PDM マイク電源（LDO1 + P1.14）を即遮断 */
		mg_audio_src_stop();
		atomic_set(&rec_active, 0);
		atomic_set(&audio_eof, 1);
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_NO_WAIT);
	}
}

K_THREAD_DEFINE(clip_sc_audio, 2048, audio_thread_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(4), 0, 0);

/* ============================================================================
 * ボタン長押し（Hold-to-Talk）制御（mg_app_wq コンテキスト）
 * ============================================================================ */

static void hold_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!btn_held) {
		return;
	}
	if (atomic_get(&sc_state_atomic) != SC_IDLE) {
		/* 前回の送信完了前なら無視して二重送信を防ぐ */
		LOG_WRN("clip_side_chat: previous turn still in progress");
		return;
	}
	turn_started = true;
	active_stream_id = 0;
	stream_opened = false;
	wav_hdr_pending = true;
	vm_nudged = false;
	stream_http_status = 0;
	no_voice_until_ms = 0;
	total_sent_bytes = 0;
	set_state(SC_CAPTURING);

	mg_led_set(MG_LED_STREAMING, true);

	atomic_set(&audio_eof, 0);
	atomic_set(&voice_detected, 0);
	atomic_set(&rec_want, 1);
	k_sem_give(&audio_wake_sem);
	k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_MSEC(50));
}

static void postroll_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	atomic_set(&rec_want, 0);
	mg_led_set(MG_LED_STREAMING, false);
	if ((enum sc_state)atomic_get(&sc_state_atomic) == SC_CAPTURING) {
		if (atomic_get(&voice_detected) != 0) {
			set_state(SC_UPLOADING);
			mg_led_set_face(MG_LED_FACE_THINKING, "uploading to side chat");
		}
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_NO_WAIT);
	}
}

/* ============================================================================
 * SDK フック実装（mg_core / mg_vm_link / mg_vm_session 連携）
 * ============================================================================ */

bool mg_board_ptt_intercept(bool pressed)
{
	if (pressed) {
		/* 新しい押下が始まったら切替直後の表示フラグを解除 */
		mode_switched_until_ms = 0;

		/* セットアップ未完了時またはメインチャットモード時は標準 BLE PTT へ委譲 */
		if (!mg_setup_store_complete()) {
			press_intercepted = false;
			return false;
		}
		ensure_chat_mode_loaded();
		if (atomic_get(&main_chat_mode) != 0) {
			press_intercepted = false;
			return false;
		}

		press_intercepted = true;
		btn_held = true;
		turn_started = false;
		(void)k_work_cancel_delayable(&postroll_work);
		k_work_reschedule_for_queue(mg_app_wq(), &hold_work, K_MSEC(CONFIG_MG_HOLD_MS));
		return true;
	}

	/* ボタン解放: 押下時と同じ経路（SIDECHAT / MAINCHAT）へ必ず対応させる */
	if (!press_intercepted) {
		return false;
	}
	press_intercepted = false;
	btn_held = false;
	(void)k_work_cancel_delayable(&hold_work);
	if (!turn_started) {
		/* 250 ms 未満の短押し: ステータス確認のみ（録音・送信しない） */
		return true;
	}
	turn_started = false;
	/* 語尾切れ防止のため 200 ms だけ続けてからマイク停止＆アップロード完了へ移行 */
	k_work_reschedule_for_queue(mg_app_wq(), &postroll_work, K_MSEC(CLIP_SC_POSTROLL_MS));
	return true;
}

bool mg_vm_wait_active(void)
{
	return (enum sc_state)atomic_get(&sc_state_atomic) != SC_IDLE &&
	       atomic_get(&voice_detected) != 0;
}

void mg_board_vm_link_open(void)
{
	if ((enum sc_state)atomic_get(&sc_state_atomic) != SC_IDLE) {
		k_work_reschedule_for_queue(mg_app_wq(), &pump_work, K_NO_WAIT);
	}
}

void mg_board_vm_link_close(void)
{
	if (stream_opened && active_stream_id != 0) {
		/* セッション切断でストリームも閉じたためクリーン終了 */
		finish_turn(false, "vm session closed");
	}
}

/* ボディ内に特定キーワードが含まれるか簡易チェック（NUL 非終端バッファ対応） */
static bool bytes_contain(const uint8_t *hay, size_t hay_len, const char *needle)
{
	size_t nlen = strlen(needle);

	if (!hay || nlen == 0 || hay_len < nlen) {
		return false;
	}
	for (size_t i = 0; i + nlen <= hay_len; i++) {
		if (memcmp(hay + i, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

void mg_board_vm_link_rx(const struct mg_env_frame *f)
{
	if (!f || !stream_opened || f->stream_id != active_stream_id) {
		return;
	}

	switch (f->kind) {
	case MG_ENV_RESPONSE:
		stream_http_status = f->status;
		LOG_INF("clip_side_chat: stream %lld HTTP %d (end=%d)", (long long)f->stream_id,
			(int)f->status, f->end_body ? 1 : 0);
		if (f->status == 400 || f->status == 404) {
			/* サイドチャットがアプリ側で削除されていた場合は次回用に新 UUID を発行 */
			generate_and_save_side_chat_id();
			finish_turn(false, "side chat rotated");
			return;
		}
		if (f->status != 200) {
			finish_turn(false, "http error");
			return;
		}
		if (f->end_body) {
			finish_turn(true, "side chat reply");
		}
		break;

	case MG_ENV_BODY_CHUNK:
		if (stream_http_status == 200 && f->body.n > 0) {
			if (bytes_contain(f->body.p, f->body.n, "delta.text") ||
			    bytes_contain(f->body.p, f->body.n, "message.assistant")) {
				mg_led_set_face(MG_LED_FACE_RESPONDING, "side chat streaming");
			}
		}
		if (f->end_body) {
			finish_turn(stream_http_status == 200, "side chat reply");
		}
		break;

	case MG_ENV_RESET:
		LOG_WRN("clip_side_chat: stream %lld reset (code %d)", (long long)f->stream_id,
			(int)f->reset_code);
		finish_turn(false, "stream reset");
		break;

	default:
		break;
	}
}

bool clip_side_chat_is_active(void)
{
	return (enum sc_state)atomic_get(&sc_state_atomic) != SC_IDLE;
}

bool clip_side_chat_is_uploading(void)
{
	return (enum sc_state)atomic_get(&sc_state_atomic) == SC_UPLOADING;
}

bool clip_side_chat_is_no_voice(void)
{
	return no_voice_until_ms != 0 && k_uptime_get() < no_voice_until_ms;
}

bool clip_side_chat_is_main_mode(void)
{
	if (mg_setup_store_complete()) {
		ensure_chat_mode_loaded();
	}
	return atomic_get(&main_chat_mode) != 0;
}

bool clip_side_chat_toggle_mode(void)
{
	if (!mg_setup_store_complete()) {
		return false;
	}
	/*
	 * サイドチャット送信中・ペアリング確認・リセット待機中は誤切替を防ぐため無視。
	 * なお MAINCHAT の短押しダブルクリック直後は、mg_core 側の先行プレロール
	 * （mg_audio_start_held -> mg_audio_discard）が非同期終了するまで数 ms だけ
	 * MG_AUDIO_LIVE / MG_LED_STREAMING が残るため、ここではブロックしない。
	 */
	uint32_t f = mg_led_flags();

	if (clip_side_chat_is_active() ||
	    (f & (MG_LED_PAIR_PENDING | MG_LED_RESET_ARMED | MG_LED_SAFE_ARMED))) {
		return false;
	}

	ensure_chat_mode_loaded();
	uint8_t next = (atomic_get(&main_chat_mode) == 0) ? 1U : 0U;

	atomic_set(&main_chat_mode, (atomic_val_t)next);
	(void)settings_save_one(CLIP_MODE_SETTINGS_KEY, &next, sizeof(next));
	no_voice_until_ms = 0;
	mode_switched_until_ms = k_uptime_get() + CLIP_MODE_SWITCH_MS;
	LOG_INF("clip_side_chat: switched target to %s", next ? "MAINCHAT" : "SIDECHAT");
	return true;
}

bool clip_side_chat_mode_just_switched(void)
{
	return mode_switched_until_ms != 0 && k_uptime_get() < mode_switched_until_ms;
}

static int clip_side_chat_init(void)
{
	k_work_init_delayable(&hold_work, hold_work_fn);
	k_work_init_delayable(&postroll_work, postroll_work_fn);
	k_work_init_delayable(&pump_work, pump_fn);
	return 0;
}

SYS_INIT(clip_side_chat_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
