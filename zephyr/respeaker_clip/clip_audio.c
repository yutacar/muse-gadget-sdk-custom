/*
 * Seeed Studio reSpeaker Clip 向け PDM マイク音声ソース（電源ゲート付き）
 *
 * 待機時の消費電力を抑えるため、録音開始時（mg_audio_src_start）のみ
 * nPM1300 LDO1 (1.8V) と PDM レベルシフタ (P1.14) を有効化し、
 * 録音終了時（mg_audio_src_stop）に即座に電源を遮断する。
 */

#include <errno.h>
#include <string.h>

#include <zephyr/audio/dmic.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <hal/nrf_pdm.h>

#include "mg_audio.h"
#if defined(CONFIG_MG_LC3_24K)
#include "mg_resample.h"
#endif

LOG_MODULE_REGISTER(clip_audio, CONFIG_MG_LOG_LEVEL);

/* 16kHz モノラル 10ms = 160 サンプル（320 バイト）単位で取得 */
#define CLIP_AUDIO_BLOCK_BYTES (MG_AUDIO_BLOCK_SAMPLES * sizeof(int16_t))
#define CLIP_AUDIO_BLOCKS      8
#define CLIP_PDM_EN_PIN        14 /* P1.14: PDM レベルシフタ有効化ピン */

K_MEM_SLAB_DEFINE_STATIC(clip_dmic_slab, CLIP_AUDIO_BLOCK_BYTES, CLIP_AUDIO_BLOCKS, 4);

static const struct device *const pdm_dev = DEVICE_DT_GET(DT_NODELABEL(pdm0));
static const struct device *const mic_ldo = DEVICE_DT_GET(DT_NODELABEL(npm1300_ldo1));
static const struct device *const gpio1_dev = DEVICE_DT_GET(DT_NODELABEL(gpio1));

static bool mic_running;
static bool mic_powered;
static int skip_blocks;
static uint16_t output_rate;
#if defined(CONFIG_MG_LC3_24K)
static struct mg_resample resampler;
#endif

/* マイク電源（nPM1300 LDO1 1.8V ＋ P1.14 PDM_EN）の ON/OFF 制御 */
static int set_mic_power(bool enable)
{
	int err = 0;

	if (enable == mic_powered) {
		return 0;
	}

	if (enable) {
		if (device_is_ready(mic_ldo)) {
			err = regulator_enable(mic_ldo);
			if (err < 0) {
				LOG_ERR("mic LDO1 enable failed: %d", err);
				return err;
			}
		}
		if (device_is_ready(gpio1_dev)) {
			(void)gpio_pin_configure(gpio1_dev, CLIP_PDM_EN_PIN, GPIO_OUTPUT_HIGH);
		}
		mic_powered = true;
		/* LDO 立ち上がり＋マイク安定待ち */
		k_msleep(20);
	} else {
		if (device_is_ready(gpio1_dev)) {
			(void)gpio_pin_configure(gpio1_dev, CLIP_PDM_EN_PIN, GPIO_OUTPUT_LOW);
		}
		if (device_is_ready(mic_ldo)) {
			(void)regulator_disable(mic_ldo);
		}
		mic_powered = false;
	}

	return 0;
}

int mg_audio_src_probe(void)
{
	/* 起動時にマイク電源ピンを確実に LOW へ固定（待機電力削減） */
	if (device_is_ready(gpio1_dev)) {
		(void)gpio_pin_configure(gpio1_dev, CLIP_PDM_EN_PIN, GPIO_OUTPUT_LOW);
	}
	return device_is_ready(pdm_dev) ? 0 : -ENODEV;
}

int mg_audio_src_start(uint16_t rate)
{
	uint32_t pdm_rate = rate;

	if (rate != 16000 && !(IS_ENABLED(CONFIG_MG_LC3_24K) && rate == 24000)) {
		return -ENOTSUP;
	}
	if (rate == 24000) {
		pdm_rate = 32000;
	}
	if (!device_is_ready(pdm_dev)) {
		return -ENODEV;
	}

	int err = set_mic_power(true);

	if (err < 0) {
		return err;
	}

	struct pcm_stream_cfg stream = {
		.pcm_rate = pdm_rate,
		.pcm_width = 16,
		.block_size = CLIP_AUDIO_BLOCK_BYTES,
		.mem_slab = &clip_dmic_slab,
	};
	struct dmic_cfg cfg = {
		.io = {
			.min_pdm_clk_freq = 1000000,
			.max_pdm_clk_freq = 3500000,
			.min_pdm_clk_dc = 40,
			.max_pdm_clk_dc = 60,
		},
		.streams = &stream,
		.channel = {
			.req_num_streams = 1,
			.req_num_chan = 1,
		},
	};

	cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);
	err = dmic_configure(pdm_dev, &cfg);
	if (err < 0) {
		LOG_ERR("dmic_configure failed: %d", err);
		(void)set_mic_power(false);
		return err;
	}

	/* nRF PDM ハードウェアゲインを適用（0.5 dB 刻み、+16 dB = 0x48 相当） */
	nrf_pdm_gain_t hw_gain =
		(nrf_pdm_gain_t)(NRF_PDM_GAIN_DEFAULT + 2 * CONFIG_MG_DMIC_HW_GAIN_DB);

	nrf_pdm_gain_set((NRF_PDM_Type *)DT_REG_ADDR(DT_NODELABEL(pdm0)), hw_gain, hw_gain);

	err = dmic_trigger(pdm_dev, DMIC_TRIGGER_START);
	if (err < 0) {
		LOG_ERR("dmic start failed: %d", err);
		(void)set_mic_power(false);
		return err;
	}

	mic_running = true;
	output_rate = rate;
	/* 起動直後の過渡ノイズ（先頭 30ms 分）を破棄 */
	skip_blocks = (rate == 24000) ? 6 : 3;
#if defined(CONFIG_MG_LC3_24K)
	mg_resample_reset(&resampler);
#endif
	return 0;
}

static int read_single_block(int16_t *pcm, int timeout_ms)
{
	void *buf;
	uint32_t size;
	int err;

	do {
		err = dmic_read(pdm_dev, 0, &buf, &size, timeout_ms);
		if (err < 0) {
			return err;
		}
		if (skip_blocks > 0) {
			skip_blocks--;
			k_mem_slab_free(&clip_dmic_slab, buf);
			continue;
		}
		break;
	} while (true);

	memcpy(pcm, buf, MIN(size, CLIP_AUDIO_BLOCK_BYTES));
	if (size < CLIP_AUDIO_BLOCK_BYTES) {
		memset((uint8_t *)pcm + size, 0, CLIP_AUDIO_BLOCK_BYTES - size);
	}
	k_mem_slab_free(&clip_dmic_slab, buf);
	return 0;
}

int mg_audio_src_read(int16_t *pcm, int timeout_ms)
{
#if defined(CONFIG_MG_LC3_24K)
	if (output_rate == 24000) {
		int16_t input_32k[2 * MG_AUDIO_BLOCK_SAMPLES];
		int err = read_single_block(input_32k, timeout_ms);

		if (err < 0) {
			return err;
		}
		err = read_single_block(&input_32k[MG_AUDIO_BLOCK_SAMPLES], timeout_ms);
		if (err < 0) {
			return err;
		}
		return (int)mg_resample_32_to_24(&resampler, input_32k, ARRAY_SIZE(input_32k), pcm);
	}
#endif
	int err = read_single_block(pcm, timeout_ms);

	return (err < 0) ? err : MG_AUDIO_BLOCK_SAMPLES;
}

void mg_audio_src_stop(void)
{
	void *buf;
	uint32_t size;

	if (!mic_running) {
		(void)set_mic_power(false);
		return;
	}

	(void)dmic_trigger(pdm_dev, DMIC_TRIGGER_STOP);
	while (dmic_read(pdm_dev, 0, &buf, &size, 0) == 0) {
		k_mem_slab_free(&clip_dmic_slab, buf);
	}
	mic_running = false;
	/* マイク電源を即時遮断して待機消費電力を最小化 */
	(void)set_mic_power(false);
}
