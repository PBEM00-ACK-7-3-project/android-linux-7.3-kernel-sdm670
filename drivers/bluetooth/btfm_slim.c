// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2016-2018, The Linux Foundation. All rights reserved. */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <sound/pcm.h>
#include <sound/soc.h>
#include "btfm_slim.h"
#include "btfm_slim_wcn3990.h"
/* The public stream API cannot yet describe data format or discard lost ports. */
#include "../slimbus/slimbus.h"

int btfm_slim_write(struct btfmslim *btfmslim, u16 reg, int bytes,
		    void *src, u8 pgd)
{
	struct slim_device *sdev;
	int ret = -EINVAL, i, attempt;

	if (!btfmslim || !src || bytes <= 0 ||
	    reg + bytes > 0xc00 - SLIM_SLAVE_REG_OFFSET)
		return -EINVAL;
	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev || !READ_ONCE(sdev->is_laddr_valid))
		return -ENODEV;

	mutex_lock(&btfmslim->xfer_lock);
	for (attempt = 0; attempt < SLIM_SLAVE_RW_MAX_TRIES; attempt++) {
		for (i = 0, ret = 0; i < bytes && !ret; i++)
			ret = slim_writeb(sdev, SLIM_SLAVE_REG_OFFSET + reg + i,
					 ((u8 *)src)[i]);
		if (!ret || !READ_ONCE(sdev->is_laddr_valid))
			break;
		if (attempt + 1 < SLIM_SLAVE_RW_MAX_TRIES)
			usleep_range(5000, 5100);
	}
	mutex_unlock(&btfmslim->xfer_lock);
	return ret;
}

int btfm_slim_write_pgd(struct btfmslim *btfmslim, u16 reg, int bytes, void *src)
{
	return btfm_slim_write(btfmslim, reg, bytes, src, PGD);
}

int btfm_slim_write_inf(struct btfmslim *btfmslim, u16 reg, int bytes, void *src)
{
	return btfm_slim_write(btfmslim, reg, bytes, src, IFD);
}

int btfm_slim_read(struct btfmslim *btfmslim, u16 reg, int bytes,
		   void *dest, u8 pgd)
{
	struct slim_device *sdev;
	int ret = -EINVAL, i, val, attempt;

	if (!btfmslim || !dest || bytes <= 0 ||
	    reg + bytes > 0xc00 - SLIM_SLAVE_REG_OFFSET)
		return -EINVAL;
	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev || !READ_ONCE(sdev->is_laddr_valid))
		return -ENODEV;

	mutex_lock(&btfmslim->xfer_lock);
	for (attempt = 0; attempt < SLIM_SLAVE_RW_MAX_TRIES; attempt++) {
		ret = 0;
		for (i = 0; i < bytes; i++) {
			val = slim_readb(sdev, SLIM_SLAVE_REG_OFFSET + reg + i);
			if (val < 0) {
				ret = val;
				break;
			}
			((u8 *)dest)[i] = val;
		}
		if (!ret || !READ_ONCE(sdev->is_laddr_valid))
			break;
		if (attempt + 1 < SLIM_SLAVE_RW_MAX_TRIES)
			usleep_range(5000, 5100);
	}
	mutex_unlock(&btfmslim->xfer_lock);
	return ret;
}

int btfm_slim_read_pgd(struct btfmslim *btfmslim, u16 reg, int bytes, void *dest)
{
	return btfm_slim_read(btfmslim, reg, bytes, dest, PGD);
}

int btfm_slim_read_inf(struct btfmslim *btfmslim, u16 reg, int bytes, void *dest)
{
	return btfm_slim_read(btfmslim, reg, bytes, dest, IFD);
}

struct btfmslim_ch *btfm_slim_get_ch(struct btfmslim *btfmslim, int id)
{
	struct btfmslim_ch *ch;
	int i;

	if (id < 0 || id >= BTFM_SLIM_NUM_CODEC_DAIS)
		return NULL;
	ch = id < BTFM_BT_SCO_A2DP_SLIM_RX ? btfmslim->tx_chs :
		btfmslim->rx_chs;
	for (i = 0; ch && i < BTFM_SLIM_NUM_CODEC_DAIS; i++, ch++) {
		if (ch->port == BTFM_SLIM_PGD_PORT_LAST)
			break;
		if (ch->id == id)
			return ch;
	}
	return NULL;
}

static bool btfm_slim_stream_live(struct btfmslim *btfmslim,
				struct btfmslim_dai *state)
{
	return state->generation == atomic_read(&btfmslim->generation) &&
		READ_ONCE(btfmslim->slim_pgd->is_laddr_valid) &&
		READ_ONCE(btfmslim->slim_ifd->is_laddr_valid) &&
		device_is_registered(&btfmslim->slim_ifd->dev);
}

/* All callers hold io_lock, including failure unwind and component teardown. */
int btfm_slim_disable_ch(struct btfmslim *btfmslim, int id)
{
	struct btfmslim_dai *state = &btfmslim->dais[id];
	struct slim_stream_runtime *stream = state->stream;
	struct btfmslim_ch *ch = btfm_slim_get_ch(btfmslim, id);
	bool rxport = id >= BTFM_BT_SCO_A2DP_SLIM_RX;
	int ret = 0, err, i;

	lockdep_assert_held(&btfmslim->io_lock);
	if (!stream)
		return 0;
	state->active = false;

	if (btfm_slim_stream_live(btfmslim, state)) {
		/* Stock requires disconnect before removal for PUSH A2DP RX. */
		if (state->channels_pending && rxport &&
		    (state->rate == 44100 || state->rate == 88200)) {
			/* Keep ports for the remote channel-removal request. */
			for (i = 0; i < stream->num_ports; i++) {
				u8 port = stream->ports[i].id;
				struct slim_val_inf msg = {0, 1, NULL, &port, NULL};
				DEFINE_SLIM_LDEST_TXN(txn, SLIM_MSG_MC_DISCONNECT_PORT,
						     5, stream->dev->laddr, &msg);

				if (state->disconnected & BIT(i))
					continue;
				err = slim_do_transfer(stream->dev->ctrl, &txn);
				if (!err)
					state->disconnected |= BIT(i);
				if (!ret)
					ret = err;
			}
		}
		if (state->channels_pending) {
			err = slim_stream_disable(stream);
			if (!err)
				state->channels_pending = false;
			if (!ret)
				ret = err;
		}
		for (i = 0; ch && i < state->channels; i++) {
			if (!(state->vendor_pending & BIT(i)))
				continue;
			err = btfmslim->vendor_port_en(btfmslim, ch[i].port, rxport, 0);
			if (!err)
				state->vendor_pending &= ~BIT(i);
			if (!ret)
				ret = err;
		}
		/* Preserve ports needed to retry ambiguous remote removal. */
		if (!state->channels_pending && !state->vendor_pending && stream->ports) {
			/* Avoid a second DISCONNECT for the stock PUSH teardown order. */
			for (i = 0; i < stream->num_ports; i++)
				if (state->disconnected & BIT(i))
					stream->ports[i].ch.state = SLIM_CH_STATE_DISCONNECTED;
			err = slim_stream_unprepare(stream);
			if (!ret)
				ret = err;
		}
		if (state->channels_pending || state->vendor_pending || stream->ports)
			return ret ?: -EBUSY;
	} else {
		/* No DMA references these CPU-only ports; io_lock excludes all users.
		 * The lost logical address prevents a meaningful remote teardown.
		 */
		dev_warn(btfmslim->dev, "DAI %d discarding stream after bus loss\n", id);
		ret = -EPIPE;
		kfree(stream->ports);
		stream->ports = NULL;
		stream->num_ports = 0;
	}
	err = slim_stream_free(stream);
	if (err)
		return err;
	state->stream = NULL;
	state->channels_pending = false;
	state->vendor_pending = 0;
	state->disconnected = 0;
	for (i = 0; ch && i < state->channels; i++)
		btfmslim->port_rates[ch[i].port] = 0;
	return ret;
}

int btfm_slim_enable_ch(struct btfmslim *btfmslim, int id)
{
	struct btfmslim_dai *state = &btfmslim->dais[id];
	struct btfmslim_ch *ch = btfm_slim_get_ch(btfmslim, id);
	struct slim_stream_config cfg = {0};
	struct slim_stream_runtime *stream;
	unsigned int ch_ids[2];
	bool rxport = id >= BTFM_BT_SCO_A2DP_SLIM_RX;
	bool feedback = btfmslim->feedback;
	int ret, err, i;

	lockdep_assert_held(&btfmslim->io_lock);
	if (!ch || !state->configured || !state->channels || state->channels > 2)
		return -EINVAL;
	if (btfmslim->removing || !btfm_slim_stream_live(btfmslim, state))
		return -EPIPE;
	/* ALSA may prepare again after XRUN without a new hw_params. */
	if (state->active)
		return 0;
	if (state->stream) {
		ret = btfm_slim_disable_ch(btfmslim, id);
		if (ret)
			return ret;
	}

	for (i = 0; i < state->channels; i++) {
		if (ch[i].id != id || ch[i].port >= SLIM_DEVICE_MAX_PORTS)
			return -EINVAL;
		ch_ids[i] = ch[i].ch;
		cfg.port_mask |= BIT(ch[i].port);
	}
	stream = slim_stream_allocate(btfmslim->slim_pgd, ch->name);
	if (IS_ERR(stream))
		return PTR_ERR(stream);
	state->stream = stream;
	for (i = 0; i < state->channels; i++)
		btfmslim->port_rates[ch[i].port] = state->rate;
	cfg.rate = state->rate;
	cfg.bps = 16;
	cfg.ch_count = state->channels;
	cfg.chs = ch_ids;
	cfg.direction = rxport ? SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE;
	ret = slim_stream_prepare(stream, &cfg);
	if (ret)
		goto disable;

	/* Stock uses LPCM for SCO, undefined format for the encoded A2DP wire. */
	for (i = 0; i < stream->num_ports; i++)
		stream->ports[i].ch.data_fmt = !feedback &&
			(state->rate == 8000 || state->rate == 16000) ?
			SLIM_CH_DATA_FMT_LPCM_AUDIO : SLIM_CH_DATA_FMT_NOT_DEFINED;

	for (i = 0; i < state->channels; i++) {
		/* A failed write may still have reached the interface device. */
		state->vendor_pending |= BIT(i);
		ret = btfmslim->vendor_port_en(btfmslim, ch[i].port, rxport, 1);
		if (ret)
			goto disable;
	}
	state->channels_pending = true;
	ret = slim_stream_enable(stream);
	if (ret)
		goto disable;
	if (!btfm_slim_stream_live(btfmslim, state)) {
		ret = -EPIPE;
		goto disable;
	}
	state->active = true;
	btfmslim->feedback = false;
	return 0;

disable:
	/* Remove even after a failed activate: the remote may have accepted it. */
	err = btfm_slim_disable_ch(btfmslim, id);
	if (err)
		dev_err(btfmslim->dev, "DAI %d unwind failed: %d (original %d)\n",
			id, err, ret);
	return ret;
}

int btfm_slim_hw_init(struct btfmslim *btfmslim)
{
	unsigned int generation;
	int ret;

	lockdep_assert_held(&btfmslim->io_lock);
	if (btfmslim->removing || !device_is_registered(&btfmslim->slim_ifd->dev))
		return -ENODEV;
	if (btfmslim->initialized && btfmslim->users &&
	    btfmslim->init_generation == atomic_read(&btfmslim->generation) &&
	    READ_ONCE(btfmslim->slim_pgd->is_laddr_valid) &&
	    READ_ONCE(btfmslim->slim_ifd->is_laddr_valid)) {
		btfmslim->users++;
		return 0;
	}
	/* HCI powers WCN3990 on demand; binding the codec must not power it. */
	ret = slim_get_logical_addr(btfmslim->slim_pgd);
	if (ret)
		return ret;
	ret = slim_get_logical_addr(btfmslim->slim_ifd);
	if (ret)
		return ret;
	generation = atomic_read(&btfmslim->generation);
	if (!btfmslim->initialized || btfmslim->init_generation != generation) {
		ret = btfmslim->vendor_init(btfmslim);
		if (ret)
			return ret;
		if (generation != atomic_read(&btfmslim->generation))
			return -EPIPE;
		btfmslim->init_generation = generation;
		btfmslim->initialized = true;
	}
	btfmslim->users++;
	return 0;
}

void btfm_slim_hw_deinit(struct btfmslim *btfmslim)
{
	lockdep_assert_held(&btfmslim->io_lock);
	if (WARN_ON(!btfmslim->users))
		return;
	if (!--btfmslim->users)
		btfmslim->initialized = false;
}

static void btfm_slim_put_ifd(void *data)
{
	struct slim_device *ifd = data;

	put_device(&ifd->dev);
}

static void btfm_slim_cleanup(void *data)
{
	struct btfmslim *btfmslim = data;
	int i, ret;

	mutex_lock(&btfmslim->io_lock);
	for (i = 0; i < BTFM_SLIM_NUM_CODEC_DAIS; i++) {
		ret = btfm_slim_disable_ch(btfmslim, i);
		if (ret)
			dev_err(btfmslim->dev, "DAI %d cleanup failed: %d\n", i, ret);
		if (btfmslim->dais[i].stream) {
			struct slim_stream_runtime *stream = btfmslim->dais[i].stream;

			/* Final devres teardown cannot retain CPU-only bookkeeping.
			 * Log the remote leak; never pretend that removal succeeded.
			 */
			dev_err(btfmslim->dev, "DAI %d orphaned remote state on remove\n", i);
			kfree(stream->ports);
			stream->ports = NULL;
			stream->num_ports = 0;
			slim_stream_free(stream);
			btfmslim->dais[i].stream = NULL;
		}
	}
	mutex_unlock(&btfmslim->io_lock);
	dev_set_drvdata(btfmslim->dev, NULL);
}

static int btfm_slim_probe(struct slim_device *slim)
{
	struct btfmslim *btfmslim;
	struct device_node *ifd_np;
	int ret;

	/* OF matching ignores dev_index: both IFD and PGD use slim217,220. */
	if (slim->e_addr.dev_index != 1 || slim->e_addr.instance != 0)
		return -ENODEV;
	ifd_np = of_parse_phandle(slim->dev.of_node, "slim-ifc-dev", 0);
	if (!ifd_np)
		return dev_err_probe(&slim->dev, -EINVAL, "missing slim-ifc-dev\n");
	btfmslim = devm_kzalloc(&slim->dev, sizeof(*btfmslim), GFP_KERNEL);
	if (!btfmslim) {
		of_node_put(ifd_np);
		return -ENOMEM;
	}
	btfmslim->slim_ifd = of_slim_get_device(slim->ctrl, ifd_np);
	of_node_put(ifd_np);
	if (!btfmslim->slim_ifd)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(&slim->dev, btfm_slim_put_ifd,
				       btfmslim->slim_ifd);
	if (ret)
		return ret;
	if (btfmslim->slim_ifd->e_addr.dev_index != 0 ||
	    btfmslim->slim_ifd->e_addr.instance != slim->e_addr.instance ||
	    btfmslim->slim_ifd->e_addr.manf_id != slim->e_addr.manf_id ||
	    btfmslim->slim_ifd->e_addr.prod_code != slim->e_addr.prod_code)
		return dev_err_probe(&slim->dev, -EINVAL, "invalid interface device\n");

	btfmslim->dev = &slim->dev;
	btfmslim->slim_pgd = slim;
	btfmslim->rx_chs = SLIM_SLAVE_RXPORT;
	btfmslim->tx_chs = SLIM_SLAVE_TXPORT;
	btfmslim->vendor_init = SLIM_SLAVE_INIT;
	btfmslim->vendor_port_en = SLIM_SLAVE_PORT_EN;
	mutex_init(&btfmslim->io_lock);
	mutex_init(&btfmslim->xfer_lock);
	atomic_set(&btfmslim->generation, 0);
	slim_set_devicedata(slim, btfmslim);
	ret = devm_add_action_or_reset(&slim->dev, btfm_slim_cleanup, btfmslim);
	if (ret)
		return ret;
	/* Managed registration also unwinds a later SLIMbus-core probe deferral. */
	return btfm_slim_register_codec(&slim->dev);
}

static int btfm_slim_device_status(struct slim_device *slim,
				 enum slim_device_status status)
{
	struct btfmslim *btfmslim = slim_get_devicedata(slim);

	/* No locks/I/O: slim_get_logical_addr() can invoke this under io_lock. */
	if (btfmslim && status == SLIM_DEVICE_STATUS_DOWN)
		atomic_inc(&btfmslim->generation);
	return 0;
}

static void btfm_slim_remove(struct slim_device *slim)
{
	struct btfmslim *btfmslim = slim_get_devicedata(slim);

	mutex_lock(&btfmslim->io_lock);
	btfmslim->removing = true;
	mutex_unlock(&btfmslim->io_lock);
	/* devres unregisters ASoC first, then discards streams and the IFD ref. */
}

static const struct of_device_id btfm_slim_of_match[] = {
	{ .compatible = "slim217,220" },
	{ }
};
MODULE_DEVICE_TABLE(of, btfm_slim_of_match);

static const struct slim_device_id btfm_slim_id[] = {
	{ 0x217, 0x220, 1, 0 },
	{ }
};
MODULE_DEVICE_TABLE(slim, btfm_slim_id);

static struct slim_driver btfm_slim_driver = {
	.driver = {
		.name = "btfmslim-driver",
		.of_match_table = btfm_slim_of_match,
	},
	.probe = btfm_slim_probe,
	.remove = btfm_slim_remove,
	.device_status = btfm_slim_device_status,
	.probe_without_laddr = true,
	.id_table = btfm_slim_id,
};
module_slim_driver(btfm_slim_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("BTFM Slimbus Slave driver");
