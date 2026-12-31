// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/regulator/consumer.h>
#include <sound/cs48l32.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000

/* Secondary TDM on the Galaxy Tab S6: four CS35L41 amps share one bus. */
#define TDM_SLOTS		4

/*
 * 32 bit slots, which with 4 slots at 48 kHz is the 6.144 MHz Samsung's own
 * overlay programs (qcom,msm-cpudai-tdm-clk-rate = <0x5dc000>).
 *
 * The subtlety is that the DSP and the amps do not agree on what a slot is.
 * cs35l41_pcm_hw_params() writes params_width() into the amp's ASP slot width,
 * and the amp supports only S16_LE and S24_LE, so with 16 bit samples each amp
 * counts the frame in 16 bit slots while the DSP lays it out in 32 bit ones.
 * Amp N's data therefore starts at amp-slot N * (32 / 16), not at slot N.
 *
 * Getting that wrong is not silence, it is noise: with slots 0,1,2,3 the first
 * amp gets real audio, the second gets the padding half of the first channel,
 * the third gets the second channel, and it plays out of every speaker while
 * sounding like loud crunching.
 */
#define TDM_SLOT_WIDTH		32

/*
 * Which slot each channel goes in, as BYTE offsets into the frame: slot n
 * starts at byte n * TDM_SLOT_WIDTH / 8.
 *
 * These are not slot indices, and the DSP is emphatic about it. Feeding it
 * { 0, 1, 2, 3 } puts channel 1 one byte into slot 0 rather than at the start
 * of slot 1, and AFE_PORT_CMD_SET_PARAM_V2 (0x100ef) comes back "DSP returned
 * error[2]" with no audio at all. Same array shape as the downstream machine
 * drivers, and for the same reason.
 */
static unsigned int tdm_slot_offset[TDM_SLOTS] = { 0, 4, 8, 12 };


struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
};

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	switch (cpu_dai->id) {
	case SECONDARY_TDM_RX_0:
	case SECONDARY_TDM_TX_0:
		/*
		 * Pin the wire format so the amp slot scaling stays a known
		 * factor of two. A 24 bit stream would divide 32 unevenly and
		 * silently misplace every amp.
		 */
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
		break;
	default:
		break;
	}

	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_TX_3:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_TDM_RX_0:
	case SECONDARY_TDM_TX_0: {
		struct snd_soc_dai *cdai;
		int j;

		fmt |= SND_SOC_DAIFMT_IB_NF | SND_SOC_DAIFMT_DSP_A;
		codec_dai_fmt |= SND_SOC_DAIFMT_IB_NF | SND_SOC_DAIFMT_DSP_A;

		snd_soc_dai_set_fmt(cpu_dai, fmt);

		for_each_rtd_codec_dais(rtd, j, cdai)
			snd_soc_dai_set_fmt(cdai, codec_dai_fmt);

		/* clocks, slot geometry and channel maps: see hw_params */
		break;
	}
	case QUINARY_MI2S_RX:
	case QUINARY_MI2S_TX: {
		struct snd_soc_dai *cdai;
		int j, ret;

		/*
		 * The microphone path. The CS48L33 sits on this port, not on the
		 * Secondary TDM bus the speaker amps use.
		 */
		fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;

		snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT,
				       MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);

		for_each_rtd_codec_dais(rtd, j, cdai) {
			snd_soc_dai_set_fmt(cdai, codec_dai_fmt);

			/*
			 * This codec needs its own clock tree started, which the
			 * speaker amps never did: FLL1 locked to the ASP bit
			 * clock and running at 49.152 MHz, then SYSCLK_1 taken
			 * from FLL1 at 98.304 MHz. Both numbers are Samsung's,
			 * out of cirrus,fll1-refclk-bclk and cirrus,sysclk in
			 * their own card node.
			 */
			ret = snd_soc_component_set_pll(cdai->component,
							CS48L32_FLL1_REFCLK,
							CS48L32_FLL_SRC_ASP1_BCLK,
							MI2S_BCLK_RATE, 49152000);
			if (ret && ret != -ENOTSUPP)
				return ret;

			ret = snd_soc_component_set_sysclk(cdai->component,
							   CS48L32_CLK_SYSCLK_1,
							   CS48L32_CLK_SRC_FLL1,
							   98304000,
							   SND_SOC_CLOCK_IN);
			if (ret && ret != -ENOTSUPP)
				return ret;
		}
		break;
	}
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static int sm8250_tdm_hw_params(struct snd_soc_pcm_runtime *rtd,
				struct snd_pcm_hw_params *params,
				int stream)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int channels = params_channels(params);
	unsigned int width = params_width(params);
	unsigned int bclk, mask, per_slot;
	struct snd_soc_dai *cdai;
	int ret, j;

	if (!channels || channels > TDM_SLOTS)
		return -EINVAL;

	/*
	 * The fixup pins the backend to S16_LE, so this is a clean factor of
	 * two. Guard it anyway: a sample width that does not divide the slot
	 * width would silently misplace every amp.
	 */
	if (!width || TDM_SLOT_WIDTH % width)
		return -EINVAL;
	per_slot = TDM_SLOT_WIDTH / width;

	mask = GENMASK(channels - 1, 0);
	bclk = TDM_SLOTS * TDM_SLOT_WIDTH * params_rate(params);

	ret = snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_SEC_TDM_IBIT,
				     bclk, SNDRV_PCM_STREAM_PLAYBACK);
	if (ret)
		return ret;

	/*
	 * The DSP needs both halves of this: the slot geometry, and a slot
	 * mapping for every channel. Without the mapping,
	 * afe_param_id_slot_mapping_cfg goes out all zeroes and
	 * AFE_PORT_CMD_SET_PARAM_V2 (0x100ef) comes straight back as
	 * "DSP returned error[2]", which says nothing about which half is wrong.
	 */
	if (stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, mask,
					       TDM_SLOTS, TDM_SLOT_WIDTH);
		if (ret)
			return ret;

		ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
						  channels, tdm_slot_offset);
	} else {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, mask, 0,
					       TDM_SLOTS, TDM_SLOT_WIDTH);
		if (ret)
			return ret;

		ret = snd_soc_dai_set_channel_map(cpu_dai, channels,
						  tdm_slot_offset, 0, NULL);
	}
	if (ret)
		return ret;

	for_each_rtd_codec_dais(rtd, j, cdai) {
		/*
		 * Four amps, a stereo stream, and only `channels` slots carry
		 * anything, so the two speaker pairs each take the same two
		 * channels: amps 0 and 2 get channel 0, amps 1 and 3 get
		 * channel 1. Mapping amp N to slot N instead parks half the
		 * amps on slots nothing was written to, and on this tablet both
		 * of the amps that did get audio sit at the same end, so it
		 * plays out of one side only.
		 *
		 * The result is then scaled into the amp's own slot width, per
		 * the TDM_SLOT_WIDTH comment. cs35l41 has no set_tdm_slot op, so
		 * this goes in through set_channel_map.
		 */
		unsigned int slot = (j % channels) * per_slot;

		/*
		 * cs35l41 has TWO clock entry points and needs both. The
		 * component one points its PLL at the ASP bit clock (clk id 0
		 * is CS35L41_CLKID_SCLK), the DAI one sets the clock monitor
		 * window. Miss them and the amp never finishes powering up:
		 * cs35l41_global_enable() polls for PUP_DONE and gives up with
		 * "Enable(1) failed: -110", which reads like a dead amp rather
		 * than an unconfigured clock.
		 */
		ret = snd_soc_component_set_sysclk(cdai->component, 0, 0,
						   bclk, SND_SOC_CLOCK_IN);
		if (ret && ret != -ENOTSUPP)
			return ret;

		ret = snd_soc_dai_set_sysclk(cdai, 0, bclk, SND_SOC_CLOCK_IN);
		if (ret && ret != -ENOTSUPP)
			return ret;

		ret = snd_soc_dai_set_channel_map(cdai, 1, &slot, 1, &slot);
		if (ret && ret != -ENOTSUPP)
			return ret;
	}

	return 0;
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case SECONDARY_TDM_RX_0:
	case SECONDARY_TDM_TX_0:
		return sm8250_tdm_hw_params(rtd, params, substream->stream);
	default:
		return 0;
	}
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.hw_params = sm8250_snd_hw_params,
	.shutdown = qcom_snd_sdw_shutdown,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "qcom,qrb2210-sndcard", .data = "qcm2290" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sdm660-sndcard", .data = "sdm660" },
	/* Galaxy Tab S6: keep the driver name the UCM conf.d is keyed by. */
	{ .compatible = "qcom,sm8150-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
