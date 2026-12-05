/* Copyright (c) 2016-2018, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "btfm_slim.h"
#include "btfm_slim_wcn3990.h"

int btfm_slim_write(struct btfmslim *btfmslim,
		uint16_t reg, int bytes, void *src, uint8_t pgd)
{
	int ret = 0, i;
	struct slim_device *sdev;
	int slim_write_tries = SLIM_SLAVE_RW_MAX_TRIES;

	BTFMSLIM_DBG("Write to %s", pgd ? "PGD" : "IFD");
	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev)
		return -ENODEV;

	for ( ; slim_write_tries != 0; slim_write_tries--) {
		mutex_lock(&btfmslim->xfer_lock);
		ret = 0;
		for (i = 0; i < bytes && ret == 0; i++)
			ret = slim_writeb(sdev,
				SLIM_SLAVE_REG_OFFSET + reg + i,
				((uint8_t *)src)[i]);
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret == 0)
			break;
		usleep_range(5000, 5100);
	}

	if (ret) {
		BTFMSLIM_ERR("failed (%d)", ret);
		return ret;
	}

	for (i = 0; i < bytes; i++)
		BTFMSLIM_DBG("Write 0x%02x to reg 0x%x", ((uint8_t *)src)[i],
			reg + i);
	return 0;
}

int btfm_slim_write_pgd(struct btfmslim *btfmslim,
		uint16_t reg, int bytes, void *src)
{
	return btfm_slim_write(btfmslim, reg, bytes, src, PGD);
}

int btfm_slim_write_inf(struct btfmslim *btfmslim,
		uint16_t reg, int bytes, void *src)
{
	return btfm_slim_write(btfmslim, reg, bytes, src, IFD);
}

int btfm_slim_read(struct btfmslim *btfmslim, unsigned short reg,
				int bytes, void *dest, uint8_t pgd)
{
	int ret = 0, i;
	struct slim_device *sdev;
	int slim_read_tries = SLIM_SLAVE_RW_MAX_TRIES;

	BTFMSLIM_DBG("Read from %s", pgd ? "PGD" : "IFD");
	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev)
		return -ENODEV;

	for ( ; slim_read_tries != 0; slim_read_tries--) {
		mutex_lock(&btfmslim->xfer_lock);
		ret = 0;
		for (i = 0; i < bytes && ret == 0; i++) {
			int val = slim_readb(sdev,
				SLIM_SLAVE_REG_OFFSET + reg + i);
			if (val < 0)
				ret = val;
			else
				((uint8_t *)dest)[i] = val;
		}
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret == 0)
			break;
		usleep_range(5000, 5100);
	}

	if (ret)
		BTFMSLIM_ERR("failed (%d)", ret);

	for (i = 0; i < bytes; i++)
		BTFMSLIM_DBG("Read 0x%02x from reg 0x%x", ((uint8_t *)dest)[i],
			reg + i);

	return ret;
}

int btfm_slim_read_pgd(struct btfmslim *btfmslim,
		uint16_t reg, int bytes, void *dest)
{
	return btfm_slim_read(btfmslim, reg, bytes, dest, PGD);
}

int btfm_slim_read_inf(struct btfmslim *btfmslim,
		uint16_t reg, int bytes, void *dest)
{
	return btfm_slim_read(btfmslim, reg, bytes, dest, IFD);
}

int btfm_slim_enable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
	uint8_t rxport, uint32_t rates, uint8_t grp, uint8_t nchan)
{
	struct slim_stream_config cfg;
	struct slim_stream_runtime *stream;
	unsigned int ch_ids[2];
	unsigned long port_mask = 0;
	int ret, i;

	if (!btfmslim || !ch || nchan > 2)
		return -EINVAL;

	BTFMSLIM_DBG("port: %d ch: %d", ch->port, ch->ch);

	for (i = 0; i < nchan; i++) {
		ch_ids[i] = (ch + i)->ch;
		port_mask |= BIT((ch + i)->port);
	}

	/* single-channel compressed stream for A2DP offload, PCM else */
	stream = slim_stream_allocate(btfmslim->slim_pgd, ch->name);
	if (IS_ERR(stream)) {
		ret = PTR_ERR(stream);
		BTFMSLIM_ERR("slim_stream_allocate failed ret[%d]", ret);
		return ret;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.rate = rates;
	cfg.bps = 16;
	cfg.ch_count = nchan;
	cfg.chs = ch_ids;
	cfg.port_mask = port_mask;
	cfg.direction = rxport ? SNDRV_PCM_STREAM_PLAYBACK :
				 SNDRV_PCM_STREAM_CAPTURE;

	BTFMSLIM_INFO("stream prepare - rate:%d, chs:%d, ports:0x%lx",
			cfg.rate, cfg.ch_count, cfg.port_mask);

	ret = slim_stream_prepare(stream, &cfg);
	if (ret < 0) {
		BTFMSLIM_ERR("slim_stream_prepare failed ret[%d]", ret);
		goto free_stream;
	}

	/* Enable port through registration setting */
	if (btfmslim->vendor_port_en) {
		for (i = 0; i < nchan; i++) {
			ret = btfmslim->vendor_port_en(btfmslim,
					(ch + i)->port, rxport, 1);
			if (ret < 0) {
				BTFMSLIM_ERR("vendor_port_en failed ret[%d]",
					ret);
				goto unprepare;
			}
		}
	}

	ret = slim_stream_enable(stream);
	if (ret < 0) {
		BTFMSLIM_ERR("slim_stream_enable failed ret[%d]", ret);
		goto unprepare;
	}

	btfmslim->streams[ch->id] = stream;

	return 0;

unprepare:
	slim_stream_unprepare(stream);
free_stream:
	slim_stream_free(stream);
	return ret;
}

int btfm_slim_disable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
	uint8_t rxport, uint8_t grp, uint8_t nchan)
{
	struct slim_stream_runtime *stream;
	int ret = 0, i;

	if (!btfmslim || !ch || nchan > 2)
		return -EINVAL;

	BTFMSLIM_INFO("port:%d, grp: %d, ch: %d", ch->port, grp, ch->ch);

	stream = btfmslim->streams[ch->id];
	if (!stream) {
		BTFMSLIM_DBG("no active stream for dai %d", ch->id);
		return 0;
	}
	btfmslim->streams[ch->id] = NULL;

	ret = slim_stream_disable(stream);
	if (ret < 0)
		BTFMSLIM_ERR("slim_stream_disable failed ret[%d]", ret);

	slim_stream_unprepare(stream);
	slim_stream_free(stream);

	/* Disable port through registration setting */
	if (btfmslim->vendor_port_en) {
		for (i = 0; i < nchan; i++) {
			ret = btfmslim->vendor_port_en(btfmslim,
					(ch + i)->port, rxport, 0);
			if (ret < 0) {
				BTFMSLIM_ERR("vendor_port_en failed ret[%d]",
					ret);
				break;
			}
		}
	}

	return ret;
}

int btfm_slim_hw_init(struct btfmslim *btfmslim)
{
	int ret = 0;

	BTFMSLIM_DBG("");
	if (!btfmslim)
		return -EINVAL;

	if (btfmslim->enabled) {
		BTFMSLIM_DBG("Already enabled");
		return 0;
	}
	mutex_lock(&btfmslim->io_lock);

	/*
	 * Logical addresses are assigned by the slimbus core before
	 * probe; ports and channels are self-held by the slim_stream
	 * runtime per dai. Only vendor register initialization remains.
	 */

	/* Start vendor specific initialization and get port information */
	if (btfmslim->vendor_init)
		ret = btfmslim->vendor_init(btfmslim);

	/* Only when all registers read/write successfully, it set to
	 * enabled status
	 */
	if (ret == 0)
		btfmslim->enabled = 1;
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

int btfm_slim_hw_deinit(struct btfmslim *btfmslim)
{
	int ret = 0;

	if (!btfmslim)
		return -EINVAL;

	if (!btfmslim->enabled) {
		BTFMSLIM_DBG("Already disabled");
		return 0;
	}
	mutex_lock(&btfmslim->io_lock);
	btfmslim->enabled = 0;
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

static int btfm_slim_probe(struct slim_device *slim)
{
	int ret = 0;
	struct btfmslim *btfm_slim;
	struct device_node *ifd_np;

	BTFMSLIM_DBG("");
	if (!slim->ctrl)
		return -EINVAL;

	/* Allocation btfmslim data pointer */
	btfm_slim = devm_kzalloc(&slim->dev, sizeof(struct btfmslim),
				 GFP_KERNEL);
	if (btfm_slim == NULL) {
		BTFMSLIM_ERR("error, allocation failed");
		return -ENOMEM;
	}
	/* BTFM Slimbus driver control data configuration */
	btfm_slim->slim_pgd = slim;

	/* Assign vendor specific function */
	btfm_slim->rx_chs = SLIM_SLAVE_RXPORT;
	btfm_slim->tx_chs = SLIM_SLAVE_TXPORT;
	btfm_slim->vendor_init = SLIM_SLAVE_INIT;
	btfm_slim->vendor_port_en = SLIM_SLAVE_PORT_EN;

	/* Created Mutex for slimbus data transfer */
	mutex_init(&btfm_slim->io_lock);
	mutex_init(&btfm_slim->xfer_lock);

	/* Interface device comes from the DT slim-ifc-dev phandle */
	ifd_np = of_parse_phandle(slim->dev.of_node, "slim-ifc-dev", 0);
	if (!ifd_np) {
		BTFMSLIM_ERR("error, missing slim-ifc-dev phandle");
		return -ENODEV;
	}
	btfm_slim->slim_ifd = of_slim_get_device(slim->ctrl, ifd_np);
	of_node_put(ifd_np);
	if (!btfm_slim->slim_ifd) {
		BTFMSLIM_ERR("error, interface device not found");
		return -ENODEV;
	}

	/* Platform driver data allocation */
	slim->dev.platform_data = btfm_slim;

	/* Driver specific data allocation */
	btfm_slim->dev = &slim->dev;
	ret = btfm_slim_register_codec(&slim->dev);
	if (ret) {
		BTFMSLIM_ERR("error, registering slimbus codec failed");
		return ret;
	}

	return ret;
}

static void btfm_slim_remove(struct slim_device *slim)
{
	struct btfmslim *btfm_slim = slim->dev.platform_data;

	BTFMSLIM_DBG("");
	mutex_destroy(&btfm_slim->io_lock);
	mutex_destroy(&btfm_slim->xfer_lock);

	btfm_slim_unregister_codec(&slim->dev);
}

static const struct of_device_id btfm_slim_of_match[] = {
	/* WCN3990 Cherokee eaddr [00 01 20 02 17 02] => slim217,220 */
	{ .compatible = "slim217,220" },
	{ }
};
MODULE_DEVICE_TABLE(of, btfm_slim_of_match);

static struct slim_driver btfm_slim_driver = {
	.driver = {
		.name = "btfmslim-driver",
		.of_match_table = btfm_slim_of_match,
	},
	.probe = btfm_slim_probe,
	.remove = btfm_slim_remove,
};

module_slim_driver(btfm_slim_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("BTFM Slimbus Slave driver");
