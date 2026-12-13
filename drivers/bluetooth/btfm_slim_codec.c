// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2016-2018, The Linux Foundation. All rights reserved. */
#include <linux/module.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "btfm_slim.h"

static int bt_soc_status_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct btfmslim *btfmslim = dev_get_drvdata(component->dev);
	int i;

	ucontrol->value.integer.value[0] = 0;
	mutex_lock(&btfmslim->io_lock);
	for (i = 0; i < BTFM_SLIM_NUM_CODEC_DAIS; i++) {
		if (btfmslim->dais[i].active &&
		    btfmslim->dais[i].generation == atomic_read(&btfmslim->generation) &&
		    READ_ONCE(btfmslim->slim_pgd->is_laddr_valid)) {
			ucontrol->value.integer.value[0] = 1;
			break;
		}
	}
	mutex_unlock(&btfmslim->io_lock);
	return 0;
}

static int btfm_get_feedback_ch_setting(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct btfmslim *btfmslim = dev_get_drvdata(component->dev);

	mutex_lock(&btfmslim->io_lock);
	ucontrol->value.integer.value[0] = btfmslim->feedback;
	mutex_unlock(&btfmslim->io_lock);
	return 0;
}

static int btfm_put_feedback_ch_setting(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct btfmslim *btfmslim = dev_get_drvdata(component->dev);
	long value = ucontrol->value.integer.value[0];
	int changed;

	if (value != 0 && value != 1)
		return -EINVAL;
	mutex_lock(&btfmslim->io_lock);
	changed = btfmslim->feedback != value;
	btfmslim->feedback = value;
	mutex_unlock(&btfmslim->io_lock);
	return changed;
}

static const struct snd_kcontrol_new status_controls[] = {
	SOC_SINGLE_EXT("BT SOC status", 0, 0, 1, 0, bt_soc_status_get, NULL),
	SOC_SINGLE_EXT("BT set feedback channel", 0, 0, 1, 0,
		       btfm_get_feedback_ch_setting, btfm_put_feedback_ch_setting),
};

static bool btfm_slim_valid_dai(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	return dai->id >= 0 && dai->id < BTFM_SLIM_NUM_CODEC_DAIS &&
		(substream->stream == SNDRV_PCM_STREAM_PLAYBACK) ==
		(dai->id >= BTFM_BT_SCO_A2DP_SLIM_RX);
}

static int btfm_slim_dai_startup(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	int ret;

	if (!btfm_slim_valid_dai(substream, dai))
		return -EINVAL;
	mutex_lock(&btfmslim->io_lock);
	if (btfmslim->dais[dai->id].opened) {
		ret = -EBUSY;
		goto out;
	}
	ret = btfm_slim_disable_ch(btfmslim, dai->id);
	if (ret)
		goto out;
	ret = btfm_slim_hw_init(btfmslim);
	if (!ret) {
		btfmslim->dais[dai->id].opened = true;
		btfmslim->dais[dai->id].generation = btfmslim->init_generation;
	}
out:
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

static int btfm_slim_dai_hw_free(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	int ret;

	if (!btfm_slim_valid_dai(substream, dai))
		return -EINVAL;
	mutex_lock(&btfmslim->io_lock);
	ret = btfm_slim_disable_ch(btfmslim, dai->id);
	if (!ret)
		btfmslim->dais[dai->id].configured = false;
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

static void btfm_slim_dai_shutdown(struct snd_pcm_substream *substream,
				  struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_dai *state;
	int ret;

	if (!btfm_slim_valid_dai(substream, dai))
		return;
	mutex_lock(&btfmslim->io_lock);
	state = &btfmslim->dais[dai->id];
	ret = btfm_slim_disable_ch(btfmslim, dai->id);
	if (ret)
		dev_err(dai->dev, "DAI %d shutdown failed: %d\n", dai->id, ret);
	if (state->opened)
		btfm_slim_hw_deinit(btfmslim);
	if (!ret)
		memset(state, 0, sizeof(*state));
	else
		state->opened = false; /* Retry retained cleanup on the next startup. */
	mutex_unlock(&btfmslim->io_lock);
}

static int btfm_slim_dai_hw_params(struct snd_pcm_substream *substream,
				  struct snd_pcm_hw_params *params,
				  struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_dai *state;
	unsigned int rate = params_rate(params), channels = params_channels(params);
	int ret = 0;

	if (!btfm_slim_valid_dai(substream, dai) ||
	    params_format(params) != SNDRV_PCM_FORMAT_S16_LE || !channels ||
	    channels > (dai->id == BTFM_FM_SLIM_TX ? 2 : 1))
		return -EINVAL;
	if (dai->id == BTFM_FM_SLIM_TX || dai->id == BTFM_BT_SPLIT_A2DP_SLIM_RX) {
		if (rate != 48000)
			return -EINVAL;
	} else if (rate != 8000 && rate != 16000 && rate != 44100 &&
		   rate != 48000 && rate != 88200 && rate != 96000) {
		return -EINVAL;
	}

	mutex_lock(&btfmslim->io_lock);
	state = &btfmslim->dais[dai->id];
	if (!state->opened || btfmslim->removing) {
		ret = -ENODEV;
	} else if (state->generation != atomic_read(&btfmslim->generation)) {
		/* Do not resurrect an old open PCM after subsystem restart. */
		ret = -EPIPE;
	} else if (state->stream && (state->rate != rate || state->channels != channels)) {
		ret = -EBUSY;
	} else {
		state->rate = rate;
		state->channels = channels;
		state->generation = btfmslim->init_generation;
		state->configured = true;
	}
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

static int btfm_slim_dai_prepare(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	int ret;

	if (!btfm_slim_valid_dai(substream, dai))
		return -EINVAL;
	mutex_lock(&btfmslim->io_lock);
	ret = btfm_slim_enable_ch(btfmslim, dai->id);
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

static int btfm_slim_dai_get_channel_map(const struct snd_soc_dai *dai,
				       unsigned int *tx_num, unsigned int *tx_slot,
				       unsigned int *rx_num, unsigned int *rx_slot)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *ch = btfm_slim_get_ch(btfmslim, dai->id);
	unsigned int *slot, count, i;
	bool rxport = dai->id >= BTFM_BT_SCO_A2DP_SLIM_RX;

	if (!ch || !tx_num || !rx_num || (rxport ? !rx_slot : !tx_slot))
		return -EINVAL;
	mutex_lock(&btfmslim->io_lock);
	count = btfmslim->dais[dai->id].configured ?
		btfmslim->dais[dai->id].channels : (dai->id == BTFM_FM_SLIM_TX ? 2 : 1);
	*tx_num = rxport ? 0 : count;
	*rx_num = rxport ? count : 0;
	slot = rxport ? rx_slot : tx_slot;
	for (i = 0; i < count; i++)
		slot[i] = ch[i].ch;
	mutex_unlock(&btfmslim->io_lock);
	return 0;
}

/* These fixed bus channel IDs must agree with the AFE slave-port config. */
static int btfm_slim_dai_set_channel_map(struct snd_soc_dai *dai,
				       unsigned int tx_num, const unsigned int *tx_slot,
				       unsigned int rx_num, const unsigned int *rx_slot)
{
	struct btfmslim *btfmslim = dev_get_drvdata(dai->dev);
	struct btfmslim_ch *ch = btfm_slim_get_ch(btfmslim, dai->id);
	bool rxport = dai->id >= BTFM_BT_SCO_A2DP_SLIM_RX;
	const unsigned int *slot = rxport ? rx_slot : tx_slot;
	unsigned int count = rxport ? rx_num : tx_num;
	unsigned int i;

	if (!ch || !slot || !count || count > (dai->id == BTFM_FM_SLIM_TX ? 2 : 1) ||
	    (rxport ? tx_num : rx_num))
		return -EINVAL;
	for (i = 0; i < count; i++)
		if (slot[i] != ch[i].ch)
			return -EINVAL;
	return 0;
}

static const struct snd_soc_dai_ops btfmslim_dai_ops = {
	.startup = btfm_slim_dai_startup,
	.shutdown = btfm_slim_dai_shutdown,
	.hw_params = btfm_slim_dai_hw_params,
	.hw_free = btfm_slim_dai_hw_free,
	.prepare = btfm_slim_dai_prepare,
	.set_channel_map = btfm_slim_dai_set_channel_map,
	.get_channel_map = btfm_slim_dai_get_channel_map,
};

#define BTFM_BT_RATES (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 | \
		      SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000 | \
		      SNDRV_PCM_RATE_88200 | SNDRV_PCM_RATE_96000)

static struct snd_soc_dai_driver btfmslim_dai[] = {
	{
		.name = "btfm_fm_slim_tx",
		.id = BTFM_FM_SLIM_TX,
		.capture = {
			.stream_name = "FM TX Capture",
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_min = 48000, .rate_max = 48000,
			.channels_min = 1, .channels_max = 2,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		.name = "btfm_bt_sco_slim_tx",
		.id = BTFM_BT_SCO_SLIM_TX,
		.capture = {
			.stream_name = "SCO TX Capture",
			.rates = BTFM_BT_RATES,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_min = 8000, .rate_max = 96000,
			.channels_min = 1, .channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		/* Stock SLIMBUS7 RX carries both SCO and encoded SBC/AAC. */
		.name = "btfm_bt_sco_a2dp_slim_rx",
		.id = BTFM_BT_SCO_A2DP_SLIM_RX,
		.playback = {
			.stream_name = "SCO A2DP RX Playback",
			.rates = BTFM_BT_RATES,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_min = 8000, .rate_max = 96000,
			.channels_min = 1, .channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
	{
		/* One encoded wire, not the decoded stereo PCM channel count. */
		.name = "btfm_bt_split_a2dp_slim_rx",
		.id = BTFM_BT_SPLIT_A2DP_SLIM_RX,
		.playback = {
			.stream_name = "SPLIT A2DP Playback",
			.rates = SNDRV_PCM_RATE_48000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
			.rate_min = 48000, .rate_max = 48000,
			.channels_min = 1, .channels_max = 1,
		},
		.ops = &btfmslim_dai_ops,
	},
};

static const struct snd_soc_component_driver btfmslim_codec = {
	.controls = status_controls,
	.num_controls = ARRAY_SIZE(status_controls),
};

int btfm_slim_register_codec(struct device *dev)
{
	return devm_snd_soc_register_component(dev, &btfmslim_codec, btfmslim_dai,
					     ARRAY_SIZE(btfmslim_dai));
}
MODULE_DESCRIPTION("BTFM Slimbus Codec driver");
MODULE_LICENSE("GPL v2");
