// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2018, The Linux Foundation. All rights reserved.
 */

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <sound/core.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <uapi/linux/input-event-codes.h>
#include "common.h"
#include "qdsp6/q6afe.h"
#include "../codecs/ia6xx.h"

#define DRIVER_NAME "sdm670"
#define MI2S_BCLK_RATE 1536000
#define CODEC_MCLK_RATE 9600000

struct sdm670_snd_data {
	struct snd_soc_jack jack;
	struct snd_soc_component *jack_component;
	struct mutex lock;
	unsigned int users[AFE_PORT_MAX];
	unsigned int bt_rate;
	bool jack_setup;
	struct pinctrl *pinctrl;
	struct pinctrl_state *sec_active;
	struct pinctrl_state *sec_sleep;
	struct pinctrl_state *ter_active;
	struct pinctrl_state *ter_sleep;
};

static struct snd_soc_jack_pin sdm670_jack_pins[] = {
	{ .pin = "Headphone Jack", .mask = SND_JACK_HEADPHONE },
	{ .pin = "Headset Mic", .mask = SND_JACK_MICROPHONE },
};

static int sdm670_dai_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *codec_dai;
	int i, ret;

	if (rtd->dai_link->id != LPI_MI2S_RX_0)
		return 0;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		struct snd_soc_component *component = codec_dai->component;

		if (!of_device_is_compatible(component->dev->of_node,
					     "qcom,pm660l-wcd-analog-codec"))
			continue;

		if (!data->jack_setup) {
			ret = snd_soc_card_jack_new_pins(rtd->card, "Headset Jack",
				SND_JACK_HEADSET | SND_JACK_MECHANICAL |
					SND_JACK_BTN_0 | SND_JACK_BTN_1 | SND_JACK_BTN_2 |
					SND_JACK_BTN_3 | SND_JACK_BTN_4,
				&data->jack, sdm670_jack_pins,
				ARRAY_SIZE(sdm670_jack_pins));
			if (ret)
				return ret;
			snd_jack_set_key(data->jack.jack, SND_JACK_BTN_0, KEY_MEDIA);
			snd_jack_set_key(data->jack.jack, SND_JACK_BTN_1, KEY_VOICECOMMAND);
			snd_jack_set_key(data->jack.jack, SND_JACK_BTN_2, KEY_VOLUMEUP);
			snd_jack_set_key(data->jack.jack, SND_JACK_BTN_3, KEY_VOLUMEDOWN);
			data->jack_setup = true;
		}
		ret = snd_soc_component_set_jack(component, &data->jack, NULL);
		if (ret) {
			data->jack_setup = false;
			return ret;
		}
		data->jack_component = component;
	}

	return data->jack_component ? 0 : -ENODEV;
}

static void sdm670_dai_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (rtd->dai_link->id == LPI_MI2S_RX_0 && data->jack_component) {
		snd_soc_component_set_jack(data->jack_component, NULL, NULL);
		data->jack_component = NULL;
		data->jack_setup = false;
	}
}

static unsigned int sdm670_bitclk_id(unsigned int id)
{
	switch (id) {
	case LPI_MI2S_RX_0:
		return Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT;
	case LPI_MI2S_TX_2:
		return Q6AFE_LPASS_CLK_ID_INT2_MI2S_IBIT;
	case LPI_MI2S_TX_3:
		return Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT;
	case SECONDARY_MI2S_RX:
		return Q6AFE_LPASS_CLK_ID_SEC_MI2S_EBIT;
	case TERTIARY_MI2S_RX:
		return Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT;
	default:
		return 0;
	}
}

static int sdm670_codec_fmt(struct snd_soc_pcm_runtime *rtd, unsigned int fmt)
{
	struct snd_soc_dai *dai;
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, dai) {
		if (rtd->dai_link->id == SECONDARY_MI2S_RX) {
			ret = snd_soc_dai_set_bclk_ratio(dai, 32);
			if (ret)
				return ret;
		}
		ret = snd_soc_dai_set_fmt(dai, fmt);
		if (ret && ret != -ENOTSUPP)
			return ret;
	}
	return 0;
}

static int sdm670_select_pins(struct sdm670_snd_data *data, unsigned int id,
			     bool active)
{
	struct pinctrl_state *state;

	if (id == SECONDARY_MI2S_RX)
		state = active ? data->sec_active : data->sec_sleep;
	else if (id == TERTIARY_MI2S_RX)
		state = active ? data->ter_active : data->ter_sleep;
	else
		return 0;

	return pinctrl_select_state(data->pinctrl, state);
}

static const unsigned int sdm670_capture_channels[] = { 1, 2, 4 };

static const struct snd_pcm_hw_constraint_list sdm670_capture_constraints = {
	.count = ARRAY_SIZE(sdm670_capture_channels),
	.list = sdm670_capture_channels,
};

static int sdm670_snd_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int clk_id = sdm670_bitclk_id(cpu->id);
	unsigned int codec_fmt = SND_SOC_DAIFMT_BC_FC;
	unsigned int cpu_fmt = SND_SOC_DAIFMT_BP_FP;
	int ret;

	if (cpu->id == SLIMBUS_7_RX || cpu->id == SLIMBUS_7_TX) {
		mutex_lock(&data->lock);
		data->users[cpu->id]++;
		mutex_unlock(&data->lock);
		return 0;
	}
	if (!clk_id)
		return 0;
	if (cpu->id == LPI_MI2S_TX_2 || cpu->id == LPI_MI2S_TX_3) {
		ret = snd_pcm_hw_constraint_list(substream->runtime, 0,
					 SNDRV_PCM_HW_PARAM_CHANNELS,
					 &sdm670_capture_constraints);
		if (ret)
			return ret;
	}

	mutex_lock(&data->lock);
	if (data->users[cpu->id]) {
		data->users[cpu->id]++;
		ret = 0;
		goto unlock;
	}

	if (cpu->id == SECONDARY_MI2S_RX) {
		cpu_fmt = SND_SOC_DAIFMT_BC_FC;
		codec_fmt = SND_SOC_DAIFMT_BP_FP;
		ret = snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_MCLK_2,
					     CODEC_MCLK_RATE, substream->stream);
		if (ret)
			goto unlock;
	}

	ret = snd_soc_dai_set_sysclk(cpu, clk_id, MI2S_BCLK_RATE,
				     substream->stream);
	if (ret)
		goto disable_mclk;
	ret = sdm670_select_pins(data, cpu->id, true);
	if (ret)
		goto disable_bitclk;
	ret = snd_soc_dai_set_fmt(cpu, cpu_fmt | SND_SOC_DAIFMT_I2S |
				 SND_SOC_DAIFMT_NB_NF);
	if (ret)
		goto sleep_pins;
	ret = sdm670_codec_fmt(rtd, codec_fmt | SND_SOC_DAIFMT_I2S |
				 SND_SOC_DAIFMT_NB_NF);
	if (ret)
		goto sleep_pins;

	data->users[cpu->id] = 1;
	goto unlock;

sleep_pins:
	sdm670_select_pins(data, cpu->id, false);
disable_bitclk:
	snd_soc_dai_set_sysclk(cpu, clk_id, 0, substream->stream);
disable_mclk:
	if (cpu->id == SECONDARY_MI2S_RX)
		snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_MCLK_2, 0,
				       substream->stream);
unlock:
	mutex_unlock(&data->lock);
	return ret;
}

static void sdm670_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int clk_id = sdm670_bitclk_id(cpu->id);
	int ret;

	if (cpu->id == SLIMBUS_7_RX || cpu->id == SLIMBUS_7_TX) {
		mutex_lock(&data->lock);
		if (data->users[cpu->id])
			data->users[cpu->id]--;
		mutex_unlock(&data->lock);
		return;
	}
	if (!clk_id)
		return;
	mutex_lock(&data->lock);
	if (!data->users[cpu->id] || --data->users[cpu->id])
		goto unlock;

	ret = sdm670_select_pins(data, cpu->id, false);
	if (ret)
		dev_warn(rtd->dev, "failed to idle MI2S pins: %d\n", ret);
	ret = snd_soc_dai_set_sysclk(cpu, clk_id, 0, substream->stream);
	if (ret)
		dev_warn(rtd->dev, "failed to release MI2S clock: %d\n", ret);
	if (cpu->id == SECONDARY_MI2S_RX) {
		ret = snd_soc_dai_set_sysclk(cpu, Q6AFE_LPASS_CLK_ID_MCLK_2, 0,
					     substream->stream);
		if (ret)
			dev_warn(rtd->dev, "failed to release codec MCLK: %d\n", ret);
	}
unlock:
	mutex_unlock(&data->lock);
}

static int sdm670_snd_hw_params(struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec = snd_soc_rtd_to_codec(rtd, 0);
	unsigned int tx_num = 0, rx_num = 0;
	unsigned int tx_slot[8], rx_slot[8];
	int ret;

	if (cpu->id != SLIMBUS_7_RX && cpu->id != SLIMBUS_7_TX)
		return 0;

	ret = snd_soc_dai_get_channel_map(codec, &tx_num, tx_slot,
					 &rx_num, rx_slot);
	if (ret)
		return ret;
	/* The WCN stream has one bus channel, independent of encoder input. */
	if (cpu->id == SLIMBUS_7_RX) {
		if (rx_num != 1 || tx_num)
			return -EINVAL;
		return snd_soc_dai_set_channel_map(cpu, 0, NULL, rx_num, rx_slot);
	}
	if (tx_num != 1 || rx_num)
		return -EINVAL;
	return snd_soc_dai_set_channel_map(cpu, tx_num, tx_slot, 0, NULL);
}

static int sdm670_snd_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *component;
	unsigned int id = rtd->dai_link->id;

	if (substream->stream != SNDRV_PCM_STREAM_CAPTURE ||
	    (id != LPI_MI2S_TX_2 && id != LPI_MI2S_TX_3))
		return 0;
	if (cmd != SNDRV_PCM_TRIGGER_START && cmd != SNDRV_PCM_TRIGGER_RESUME &&
	    cmd != SNDRV_PCM_TRIGGER_PAUSE_RELEASE)
		return 0;

	/* DAPM logs event failures; reject capture before either DAI is started. */
	for_each_card_auxs(rtd->card, component) {
		if (!of_device_is_compatible(component->dev->of_node, "knowles,ia6xx"))
			continue;
		return ia6xx_pdm_status(component);
	}
	return 0;
}

static const struct snd_soc_ops sdm670_be_ops = {
	.startup = sdm670_snd_startup,
	.shutdown = sdm670_snd_shutdown,
	.hw_params = sdm670_snd_hw_params,
	.trigger = sdm670_snd_trigger,
};

static int sdm670_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				    struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	unsigned int id = rtd->dai_link->id;
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (id == SLIMBUS_7_RX || id == SLIMBUS_7_TX) {
		mutex_lock(&data->lock);
		if (id == SLIMBUS_7_TX && data->bt_rate > 16000) {
			mutex_unlock(&data->lock);
			return -EINVAL;
		}
		rate->min = rate->max = data->bt_rate;
		mutex_unlock(&data->lock);
		channels->min = channels->max = 1;
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
		return 0;
	}
	if (!sdm670_bitclk_id(id))
		return 0;
	rate->min = rate->max = 48000;
	if (id == LPI_MI2S_TX_2 || id == LPI_MI2S_TX_3) {
		channels->min = max(channels->min, 1U);
		channels->max = min(channels->max, id == LPI_MI2S_TX_2 ? 2U : 4U);
	} else {
		channels->min = channels->max = 2;
	}
	snd_mask_none(fmt);
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
	if (id == LPI_MI2S_TX_2 || id == LPI_MI2S_TX_3)
		return snd_interval_list(channels, ARRAY_SIZE(sdm670_capture_channels),
					 sdm670_capture_channels, 0) < 0 ? -EINVAL : 0;
	return 0;
}

static const struct snd_soc_dapm_widget sdm670_snd_widgets[] = {
	SND_SOC_DAPM_HP("Headphone Jack", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
	SND_SOC_DAPM_MIC("Int Mic", NULL),
	SND_SOC_DAPM_MIC("Secondary Mic", NULL),
	SND_SOC_DAPM_MIC("Digital Mic1", NULL),
	SND_SOC_DAPM_MIC("Digital Mic2", NULL),
	SND_SOC_DAPM_MIC("Digital Mic3", NULL),
	SND_SOC_DAPM_MIC("Digital Mic4", NULL),
	SND_SOC_DAPM_SPK("Earpiece", NULL),
	SND_SOC_DAPM_SPK("Speaker", NULL),
};

static const unsigned int sdm670_bt_rates[] = {
	8000, 16000, 44100, 48000, 88200, 96000,
};

static const char * const sdm670_bt_rate_text[] = {
	"8000", "16000", "44100", "48000", "88200", "96000",
};

static SOC_ENUM_SINGLE_EXT_DECL(sdm670_bt_rate_enum, sdm670_bt_rate_text);

static int sdm670_bt_rate_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(card);
	unsigned int i;

	mutex_lock(&data->lock);
	for (i = 0; i < ARRAY_SIZE(sdm670_bt_rates); i++)
		if (data->bt_rate == sdm670_bt_rates[i])
			break;
	mutex_unlock(&data->lock);
	if (i == ARRAY_SIZE(sdm670_bt_rates))
		return -EINVAL;
	ucontrol->value.enumerated.item[0] = i;
	return 0;
}

static int sdm670_bt_rate_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sdm670_snd_data *data = snd_soc_card_get_drvdata(card);
	unsigned int item = ucontrol->value.enumerated.item[0];
	int ret = 0;

	if (item >= ARRAY_SIZE(sdm670_bt_rates))
		return -EINVAL;
	mutex_lock(&data->lock);
	if (data->bt_rate == sdm670_bt_rates[item])
		goto unlock;
	if (data->users[SLIMBUS_7_RX] || data->users[SLIMBUS_7_TX]) {
		ret = -EBUSY;
		goto unlock;
	}
	data->bt_rate = sdm670_bt_rates[item];
	ret = 1;
unlock:
	mutex_unlock(&data->lock);
	return ret;
}

static const struct snd_kcontrol_new sdm670_snd_controls[] = {
	SOC_ENUM_EXT("BT SampleRate", sdm670_bt_rate_enum,
		     sdm670_bt_rate_get, sdm670_bt_rate_put),
	SOC_DAPM_PIN_SWITCH("Headphone Jack"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
	SOC_DAPM_PIN_SWITCH("Int Mic"),
	SOC_DAPM_PIN_SWITCH("Secondary Mic"),
	SOC_DAPM_PIN_SWITCH("Earpiece"),
	SOC_DAPM_PIN_SWITCH("Speaker"),
};

static int sdm670_snd_late_probe(struct snd_soc_card *card)
{
	dev_info(card->dev, "internal CDC sound card ready, %d DAI links\n",
		 card->num_links);
	return 0;
}

static int sdm670_snd_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sdm670_snd_data *data;
	struct snd_soc_card *card;
	int i, ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	mutex_init(&data->lock);
	data->bt_rate = 8000;
	data->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(data->pinctrl))
		return dev_err_probe(dev, PTR_ERR(data->pinctrl), "missing MI2S pinctrl\n");
	data->sec_active = pinctrl_lookup_state(data->pinctrl, "sec-active");
	data->sec_sleep = pinctrl_lookup_state(data->pinctrl, "sec-sleep");
	data->ter_active = pinctrl_lookup_state(data->pinctrl, "ter-active");
	data->ter_sleep = pinctrl_lookup_state(data->pinctrl, "ter-sleep");
	if (IS_ERR(data->sec_active) || IS_ERR(data->sec_sleep) ||
	    IS_ERR(data->ter_active) || IS_ERR(data->ter_sleep))
		return -EINVAL;

	card->driver_name = DRIVER_NAME;
	card->late_probe = sdm670_snd_late_probe;
	card->dapm_widgets = sdm670_snd_widgets;
	card->num_dapm_widgets = ARRAY_SIZE(sdm670_snd_widgets);
	card->controls = sdm670_snd_controls;
	card->num_controls = ARRAY_SIZE(sdm670_snd_controls);
	card->dev = dev;
	card->owner = THIS_MODULE;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	for (i = 0; i < card->num_links; i++) {
		struct snd_soc_dai_link *link = &card->dai_link[i];

		if (!link->no_pcm)
			continue;
		link->ops = &sdm670_be_ops;
		link->be_hw_params_fixup = sdm670_be_hw_params_fixup;
		link->init = sdm670_dai_init;
		link->exit = sdm670_dai_exit;
	}
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id sdm670_snd_device_id[] = {
	{ .compatible = "qcom,sdm670-sndcard" },
	{},
};
MODULE_DEVICE_TABLE(of, sdm670_snd_device_id);

static struct platform_driver sdm670_snd_driver = {
	.probe = sdm670_snd_platform_probe,
	.driver = {
		.name = "msm-snd-sdm670",
		.of_match_table = sdm670_snd_device_id,
	},
};
module_platform_driver(sdm670_snd_driver);

MODULE_DESCRIPTION("sdm670 ASoC Machine Driver");
MODULE_LICENSE("GPL");
