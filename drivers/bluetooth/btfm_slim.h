/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2016-2018, The Linux Foundation. All rights reserved. */
#ifndef BTFM_SLIM_H
#define BTFM_SLIM_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/slimbus.h>

#define BTFMSLIM_DBG(fmt, arg...)  pr_debug("%s: " fmt "\n", __func__, ## arg)
#define BTFMSLIM_INFO(fmt, arg...) pr_info("%s: " fmt "\n", __func__, ## arg)
#define BTFMSLIM_ERR(fmt, arg...)  pr_err("%s: " fmt "\n", __func__, ## arg)

/* Overridden by the vendor header. */
#define SLIM_SLAVE_REG_OFFSET		0x0000
#define SLIM_SLAVE_RXPORT		NULL
#define SLIM_SLAVE_TXPORT		NULL
#define SLIM_SLAVE_INIT			NULL
#define SLIM_SLAVE_PORT_EN		NULL
#define SLIM_SLAVE_RW_MAX_TRIES		3
#define PGD	1
#define IFD	0

enum {
	BTFM_FM_SLIM_TX = 0,
	BTFM_BT_SCO_SLIM_TX,
	BTFM_BT_SCO_A2DP_SLIM_RX,
	BTFM_BT_SPLIT_A2DP_SLIM_RX,
	BTFM_SLIM_NUM_CODEC_DAIS
};

#define BTFM_SLIM_PGD_PORT_LAST		0xFF

/* Must also be supplied to the DSP AFE backend, via get_channel_map(). */
#define BTFM_SLIM_CH_FM_TX1		136
#define BTFM_SLIM_CH_FM_TX2		137
#define BTFM_SLIM_CH_BT_SCO_TX		138
#define BTFM_SLIM_CH_BT_SCO_A2DP_RX	139
#define BTFM_SLIM_CH_BT_SPLIT_A2DP_RX	140

struct btfmslim_ch {
	int id;
	char *name;
	u16 port;
	u8 ch;
};

struct btfmslim_dai {
	struct slim_stream_runtime *stream;
	unsigned int rate;
	unsigned int channels;
	unsigned int generation;
	bool opened;
	bool configured;
	bool channels_pending;
	bool active;
	unsigned long vendor_pending;
	unsigned long disconnected;
};

struct btfmslim {
	struct device *dev;
	struct slim_device *slim_pgd;
	struct slim_device *slim_ifd;
	/* Serializes DAI lifecycle, init refcount and vendor register RMW. */
	struct mutex io_lock;
	struct mutex xfer_lock;
	/* Status callbacks may run synchronously inside logical-address queries. */
	atomic_t generation;
	unsigned int init_generation;
	unsigned int users;
	bool initialized;
	bool removing;
	bool feedback;
	unsigned int port_rates[SLIM_DEVICE_MAX_PORTS];
	struct btfmslim_ch *rx_chs;
	struct btfmslim_ch *tx_chs;
	struct btfmslim_dai dais[BTFM_SLIM_NUM_CODEC_DAIS];
	int (*vendor_init)(struct btfmslim *btfmslim);
	int (*vendor_port_en)(struct btfmslim *btfmslim, u8 port_num,
			      u8 rxport, u8 enable);
};

/* The lifecycle helpers below require io_lock, and never run in status callbacks. */
int btfm_slim_hw_init(struct btfmslim *btfmslim);
void btfm_slim_hw_deinit(struct btfmslim *btfmslim);
struct btfmslim_ch *btfm_slim_get_ch(struct btfmslim *btfmslim, int id);
int btfm_slim_enable_ch(struct btfmslim *btfmslim, int id);
int btfm_slim_disable_ch(struct btfmslim *btfmslim, int id);

int btfm_slim_write(struct btfmslim *btfmslim, u16 reg, int bytes,
		    void *src, u8 pgd);
int btfm_slim_write_pgd(struct btfmslim *btfmslim, u16 reg, int bytes, void *src);
int btfm_slim_write_inf(struct btfmslim *btfmslim, u16 reg, int bytes, void *src);
int btfm_slim_read(struct btfmslim *btfmslim, u16 reg, int bytes,
		   void *dest, u8 pgd);
int btfm_slim_read_pgd(struct btfmslim *btfmslim, u16 reg, int bytes, void *dest);
int btfm_slim_read_inf(struct btfmslim *btfmslim, u16 reg, int bytes, void *dest);
int btfm_slim_register_codec(struct device *dev);

#endif /* BTFM_SLIM_H */
