// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2016, The Linux Foundation. All rights reserved.

#include <linux/module.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/types.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <sound/soc.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/tlv.h>

#define LPASS_CDC_CLK_RX_RESET_CTL		(0x000)
#define LPASS_CDC_CLK_TX_RESET_B1_CTL		(0x004)
#define CLK_RX_RESET_B1_CTL_TX1_RESET_MASK	BIT(0)
#define CLK_RX_RESET_B1_CTL_TX2_RESET_MASK	BIT(1)
#define LPASS_CDC_CLK_DMIC_B1_CTL		(0x008)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_MASK		GENMASK(3, 1)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_DIV2		(0x0 << 1)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_DIV3		(0x1 << 1)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_DIV4		(0x2 << 1)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_DIV6		(0x3 << 1)
#define DMIC_B1_CTL_DMIC0_CLK_SEL_DIV16		(0x4 << 1)
#define DMIC_B1_CTL_DMIC0_CLK_EN_MASK		BIT(0)
#define DMIC_B1_CTL_DMIC0_CLK_EN_ENABLE		BIT(0)

#define LPASS_CDC_CLK_RX_I2S_CTL		(0x00C)
#define RX_I2S_CTL_RX_I2S_MODE_MASK		BIT(5)
#define RX_I2S_CTL_RX_I2S_MODE_16		BIT(5)
#define RX_I2S_CTL_RX_I2S_MODE_32		0
#define RX_I2S_CTL_RX_I2S_FS_RATE_MASK		GENMASK(2, 0)
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_8_KHZ	0x0
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_16_KHZ	0x1
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_32_KHZ	0x2
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_48_KHZ	0x3
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_96_KHZ	0x4
#define RX_I2S_CTL_RX_I2S_FS_RATE_F_192_KHZ	0x5
#define LPASS_CDC_CLK_TX_I2S_CTL		(0x010)
#define TX_I2S_CTL_TX_I2S_MODE_MASK		BIT(5)
#define TX_I2S_CTL_TX_I2S_MODE_16		BIT(5)
#define TX_I2S_CTL_TX_I2S_MODE_32		0
#define TX_I2S_CTL_TX_I2S_FS_RATE_MASK		GENMASK(2, 0)
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_8_KHZ	0x0
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_16_KHZ	0x1
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_32_KHZ	0x2
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_48_KHZ	0x3
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_96_KHZ	0x4
#define TX_I2S_CTL_TX_I2S_FS_RATE_F_192_KHZ	0x5

#define LPASS_CDC_CLK_OTHR_RESET_B1_CTL		(0x014)
#define LPASS_CDC_CLK_TX_CLK_EN_B1_CTL		(0x018)
#define LPASS_CDC_CLK_OTHR_CTL			(0x01C)
#define LPASS_CDC_CLK_RX_B1_CTL			(0x020)
#define LPASS_CDC_CLK_MCLK_CTL			(0x024)
#define MCLK_CTL_MCLK_EN_MASK			BIT(0)
#define MCLK_CTL_MCLK_EN_ENABLE			BIT(0)
#define MCLK_CTL_MCLK_EN_DISABLE		0
#define LPASS_CDC_CLK_PDM_CTL			(0x028)
#define LPASS_CDC_CLK_PDM_CTL_PDM_EN_MASK	BIT(0)
#define LPASS_CDC_CLK_PDM_CTL_PDM_EN		BIT(0)
#define LPASS_CDC_CLK_PDM_CTL_PDM_CLK_SEL_MASK	BIT(1)
#define LPASS_CDC_CLK_PDM_CTL_PDM_CLK_SEL_FB	BIT(1)
#define LPASS_CDC_CLK_PDM_CTL_PDM_CLK_PDM_CLK	0

#define LPASS_CDC_CLK_SD_CTL			(0x02C)
/* SDM660 has a second DMIC clock and an independent TX serial interface. */
#define LPASS_CDC_CLK_DMIC_B2_CTL			(0x030)
#define LPASS_CDC_CLK_TX2_I2S_CTL			(0x038)
#define LPASS_CDC_RX1_B1_CTL			(0x040)
#define LPASS_CDC_RX2_B1_CTL			(0x060)
#define LPASS_CDC_RX3_B1_CTL			(0x080)
#define LPASS_CDC_RX1_B2_CTL			(0x044)
#define LPASS_CDC_RX2_B2_CTL			(0x064)
#define LPASS_CDC_RX3_B2_CTL			(0x084)
#define LPASS_CDC_RX1_B3_CTL			(0x048)
#define LPASS_CDC_RX2_B3_CTL			(0x068)
#define LPASS_CDC_RX3_B3_CTL			(0x088)
#define LPASS_CDC_RX1_B4_CTL			(0x04C)
#define LPASS_CDC_RX2_B4_CTL			(0x06C)
#define LPASS_CDC_RX3_B4_CTL			(0x08C)
#define LPASS_CDC_RX1_B5_CTL			(0x050)
#define LPASS_CDC_RX2_B5_CTL			(0x070)
#define LPASS_CDC_RX3_B5_CTL			(0x090)
#define LPASS_CDC_RX1_B6_CTL			(0x054)
#define RXn_B6_CTL_MUTE_MASK			BIT(0)
#define RXn_B6_CTL_MUTE_ENABLE			BIT(0)
#define RXn_B6_CTL_MUTE_DISABLE			0
#define LPASS_CDC_RX2_B6_CTL			(0x074)
#define LPASS_CDC_RX3_B6_CTL			(0x094)
#define LPASS_CDC_RX1_VOL_CTL_B1_CTL		(0x058)
#define LPASS_CDC_RX2_VOL_CTL_B1_CTL		(0x078)
#define LPASS_CDC_RX3_VOL_CTL_B1_CTL		(0x098)
#define LPASS_CDC_RX1_VOL_CTL_B2_CTL		(0x05C)
#define LPASS_CDC_RX2_VOL_CTL_B2_CTL		(0x07C)
#define LPASS_CDC_RX3_VOL_CTL_B2_CTL		(0x09C)
#define LPASS_CDC_TOP_GAIN_UPDATE		(0x0A0)
#define LPASS_CDC_TOP_CTL			(0x0A4)
#define TOP_CTL_DIG_MCLK_FREQ_MASK		BIT(0)
#define TOP_CTL_DIG_MCLK_FREQ_F_12_288MHZ	0
#define TOP_CTL_DIG_MCLK_FREQ_F_9_6MHZ		BIT(0)

#define LPASS_CDC_DEBUG_DESER1_CTL		(0x0E0)
#define LPASS_CDC_DEBUG_DESER2_CTL		(0x0E4)
#define LPASS_CDC_DEBUG_B1_CTL_CFG		(0x0E8)
#define LPASS_CDC_DEBUG_B2_CTL_CFG		(0x0EC)
#define LPASS_CDC_DEBUG_B3_CTL_CFG		(0x0F0)
#define LPASS_CDC_IIR1_GAIN_B1_CTL		(0x100)
#define LPASS_CDC_IIR2_GAIN_B1_CTL		(0x140)
#define LPASS_CDC_IIR1_GAIN_B2_CTL		(0x104)
#define LPASS_CDC_IIR2_GAIN_B2_CTL		(0x144)
#define LPASS_CDC_IIR1_GAIN_B3_CTL		(0x108)
#define LPASS_CDC_IIR2_GAIN_B3_CTL		(0x148)
#define LPASS_CDC_IIR1_GAIN_B4_CTL		(0x10C)
#define LPASS_CDC_IIR2_GAIN_B4_CTL		(0x14C)
#define LPASS_CDC_IIR1_GAIN_B5_CTL		(0x110)
#define LPASS_CDC_IIR2_GAIN_B5_CTL		(0x150)
#define LPASS_CDC_IIR1_GAIN_B6_CTL		(0x114)
#define LPASS_CDC_IIR2_GAIN_B6_CTL		(0x154)
#define LPASS_CDC_IIR1_GAIN_B7_CTL		(0x118)
#define LPASS_CDC_IIR2_GAIN_B7_CTL		(0x158)
#define LPASS_CDC_IIR1_GAIN_B8_CTL		(0x11C)
#define LPASS_CDC_IIR2_GAIN_B8_CTL		(0x15C)
#define LPASS_CDC_IIR1_CTL			(0x120)
#define LPASS_CDC_IIR2_CTL			(0x160)
#define LPASS_CDC_IIR1_GAIN_TIMER_CTL		(0x124)
#define LPASS_CDC_IIR2_GAIN_TIMER_CTL		(0x164)
#define LPASS_CDC_IIR1_COEF_B1_CTL		(0x128)
#define LPASS_CDC_IIR2_COEF_B1_CTL		(0x168)
#define LPASS_CDC_IIR1_COEF_B2_CTL		(0x12C)
#define LPASS_CDC_IIR2_COEF_B2_CTL		(0x16C)
#define LPASS_CDC_CONN_RX1_B1_CTL		(0x180)
#define LPASS_CDC_CONN_RX1_B2_CTL		(0x184)
#define LPASS_CDC_CONN_RX1_B3_CTL		(0x188)
#define LPASS_CDC_CONN_RX2_B1_CTL		(0x18C)
#define LPASS_CDC_CONN_RX2_B2_CTL		(0x190)
#define LPASS_CDC_CONN_RX2_B3_CTL		(0x194)
#define LPASS_CDC_CONN_RX3_B1_CTL		(0x198)
#define LPASS_CDC_CONN_RX3_B2_CTL		(0x19C)
#define LPASS_CDC_CONN_TX_B1_CTL		(0x1A0)
#define LPASS_CDC_CONN_TX_B2_CTL		(0x1A4)
#define LPASS_CDC_CONN_TX_B3_CTL		(0x1CC)
/* DEC5 is not contiguous with DEC1..4. */
#define LPASS_CDC_TX5_VOL_CTL_GAIN		(0x1E4)
#define LPASS_CDC_TX5_VOL_CTL_CFG			(0x1E8)
#define LPASS_CDC_TX5_MUX_CTL			(0x1EC)
#define LPASS_CDC_TX5_CLK_FS_CTL			(0x1F0)
#define LPASS_CDC_TX3_VOL_CTL_GAIN		(0x2C4)
#define LPASS_CDC_TX4_VOL_CTL_GAIN		(0x2E4)
#define LPASS_CDC_TX3_MUX_CTL			(0x2CC)
#define LPASS_CDC_TX4_MUX_CTL			(0x2EC)
#define LPASS_CDC_TX4_DMIC_CTL			(0x2F4)
#define LPASS_CDC_CONN_EQ1_B1_CTL		(0x1A8)
#define LPASS_CDC_CONN_EQ1_B2_CTL		(0x1AC)
#define LPASS_CDC_CONN_EQ1_B3_CTL		(0x1B0)
#define LPASS_CDC_CONN_EQ1_B4_CTL		(0x1B4)
#define LPASS_CDC_CONN_EQ2_B1_CTL		(0x1B8)
#define LPASS_CDC_CONN_EQ2_B2_CTL		(0x1BC)
#define LPASS_CDC_CONN_EQ2_B3_CTL		(0x1C0)
#define LPASS_CDC_CONN_EQ2_B4_CTL		(0x1C4)
#define LPASS_CDC_CONN_TX_I2S_SD1_CTL		(0x1C8)
#define LPASS_CDC_TX1_VOL_CTL_TIMER		(0x280)
#define LPASS_CDC_TX2_VOL_CTL_TIMER		(0x2A0)
#define LPASS_CDC_TX1_VOL_CTL_GAIN		(0x284)
#define LPASS_CDC_TX2_VOL_CTL_GAIN		(0x2A4)
#define LPASS_CDC_TX1_VOL_CTL_CFG		(0x288)
#define TX_VOL_CTL_CFG_MUTE_EN_MASK		BIT(0)
#define TX_VOL_CTL_CFG_MUTE_EN_ENABLE		BIT(0)

#define LPASS_CDC_TX2_VOL_CTL_CFG		(0x2A8)
#define LPASS_CDC_TX1_MUX_CTL			(0x28C)
#define TX_MUX_CTL_CUT_OFF_FREQ_MASK		GENMASK(5, 4)
#define TX_MUX_CTL_CUT_OFF_FREQ_SHIFT		4
#define TX_MUX_CTL_CF_NEG_3DB_4HZ		(0x0 << 4)
#define TX_MUX_CTL_CF_NEG_3DB_75HZ		(0x1 << 4)
#define TX_MUX_CTL_CF_NEG_3DB_150HZ		(0x2 << 4)
#define TX_MUX_CTL_HPF_BP_SEL_MASK		BIT(3)
#define TX_MUX_CTL_HPF_BP_SEL_BYPASS		BIT(3)
#define TX_MUX_CTL_HPF_BP_SEL_NO_BYPASS		0

#define LPASS_CDC_TX2_MUX_CTL			(0x2AC)
#define LPASS_CDC_TX1_CLK_FS_CTL		(0x290)
#define LPASS_CDC_TX2_CLK_FS_CTL		(0x2B0)
#define LPASS_CDC_TX1_DMIC_CTL			(0x294)
#define LPASS_CDC_TX2_DMIC_CTL			(0x2B4)
#define TXN_DMIC_CTL_CLK_SEL_MASK		GENMASK(2, 0)
#define TXN_DMIC_CTL_CLK_SEL_DIV2		0x0
#define TXN_DMIC_CTL_CLK_SEL_DIV3		0x1
#define TXN_DMIC_CTL_CLK_SEL_DIV4		0x2
#define TXN_DMIC_CTL_CLK_SEL_DIV6		0x3
#define TXN_DMIC_CTL_CLK_SEL_DIV16		0x4

#define MSM8916_WCD_DIGITAL_RATES (SNDRV_PCM_RATE_8000 | \
				   SNDRV_PCM_RATE_16000 | \
				   SNDRV_PCM_RATE_32000 | \
				   SNDRV_PCM_RATE_48000)
#define MSM8916_WCD_DIGITAL_FORMATS (SNDRV_PCM_FMTBIT_S16_LE |\
				     SNDRV_PCM_FMTBIT_S32_LE)

/* Codec supports 2 IIR filters */
enum {
	IIR1 = 0,
	IIR2,
	IIR_MAX,
};

/* Codec supports 5 bands */
enum {
	BAND1 = 0,
	BAND2,
	BAND3,
	BAND4,
	BAND5,
	BAND_MAX,
};

#define WCD_IIR_FILTER_SIZE	(sizeof(u32)*BAND_MAX)

#define WCD_IIR_FILTER_CTL(xname, iidx, bidx) \
{       .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = xname, \
	.info = wcd_iir_filter_info, \
	.get = msm8x16_wcd_get_iir_band_audio_mixer, \
	.put = msm8x16_wcd_put_iir_band_audio_mixer, \
	.private_value = (unsigned long)&(struct wcd_iir_filter_ctl) { \
		.iir_idx = iidx, \
		.band_idx = bidx, \
		.bytes_ext = {.max = WCD_IIR_FILTER_SIZE, }, \
	} \
}

struct wcd_iir_filter_ctl {
	unsigned int iir_idx;
	unsigned int band_idx;
	struct soc_bytes_ext bytes_ext;
};

struct msm8916_wcd_digital_variant {
	bool sdm660;
	unsigned int max_register;
};

struct msm8916_wcd_digital_priv;

struct msm8916_wcd_decimator {
	struct msm8916_wcd_digital_priv *priv;
	struct delayed_work unmute_work;
	struct delayed_work hpf_work;
	unsigned int index;
	unsigned int hpf;
};

struct msm8916_wcd_digital_priv {
	struct device *dev;
	const struct msm8916_wcd_digital_variant *variant;
	void __iomem *base;
	resource_size_t size;
	struct regmap *regmap;
	struct clk *ahbclk, *mclk;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_active, *pins_sleep;
	struct mutex stream_lock;
	struct mutex iir_lock;
	/* Runtime replay never takes the regmap lock (a bus callback may resume us). */
	struct mutex state_lock;
	u32 state[LPASS_CDC_TX4_DMIC_CTL / 4 + 1];
	DECLARE_BITMAP(state_valid, LPASS_CDC_TX4_DMIC_CTL / 4 + 1);
	u8 iir_addr[IIR_MAX];
	u8 iir_data[IIR_MAX][128];
	unsigned long iir_valid[IIR_MAX][BITS_TO_LONGS(128)];
	unsigned int streams;
	bool dapm_pm_ref; /* Serialized by the DAPM mutex. */
	struct msm8916_wcd_decimator dec[5];
};

static unsigned int msm8916_wcd_dec_reg(unsigned int index, unsigned int reg)
{
	if (index == 4)
		return reg - LPASS_CDC_TX1_VOL_CTL_TIMER + 0x1e0;

	return reg + index * 0x20;
}

static const unsigned long rx_gain_reg[] = {
	LPASS_CDC_RX1_VOL_CTL_B2_CTL,
	LPASS_CDC_RX2_VOL_CTL_B2_CTL,
	LPASS_CDC_RX3_VOL_CTL_B2_CTL,
};

static const unsigned long tx_gain_reg[] = {
	LPASS_CDC_TX1_VOL_CTL_GAIN,
	LPASS_CDC_TX2_VOL_CTL_GAIN,
	LPASS_CDC_TX3_VOL_CTL_GAIN,
	LPASS_CDC_TX4_VOL_CTL_GAIN,
	LPASS_CDC_TX5_VOL_CTL_GAIN,
};

static const char *const rx_mix1_text[] = {
	"ZERO", "IIR1", "IIR2", "RX1", "RX2", "RX3"
};

static const char * const rx_mix2_text[] = {
	"ZERO", "IIR1", "IIR2"
};

static const char *const dec_mux_text[] = {
	"ZERO", "ADC1", "ADC2", "ADC3", "DMIC1", "DMIC2"
};

static const char *const cic_mux_text[] = { "AMIC", "DMIC" };

/* RX1 MIX1 */
static const struct soc_enum rx_mix1_inp_enum[] = {
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX1_B1_CTL, 0, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX1_B1_CTL, 3, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX1_B2_CTL, 0, 6, rx_mix1_text),
};

/* RX2 MIX1 */
static const struct soc_enum rx2_mix1_inp_enum[] = {
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX2_B1_CTL, 0, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX2_B1_CTL, 3, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX2_B2_CTL, 0, 6, rx_mix1_text),
};

/* RX3 MIX1 */
static const struct soc_enum rx3_mix1_inp_enum[] = {
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX3_B1_CTL, 0, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX3_B1_CTL, 3, 6, rx_mix1_text),
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX3_B2_CTL, 0, 6, rx_mix1_text),
};

/* RX1 MIX2 */
static const struct soc_enum rx_mix2_inp1_chain_enum =
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX1_B3_CTL,
		0, 3, rx_mix2_text);

/* RX2 MIX2 */
static const struct soc_enum rx2_mix2_inp1_chain_enum =
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_RX2_B3_CTL,
		0, 3, rx_mix2_text);

/* DEC */
static const struct soc_enum dec1_mux_enum = SOC_ENUM_SINGLE(
				LPASS_CDC_CONN_TX_B1_CTL, 0, 6, dec_mux_text);
static const struct soc_enum dec2_mux_enum = SOC_ENUM_SINGLE(
				LPASS_CDC_CONN_TX_B1_CTL, 3, 6, dec_mux_text);

/* CIC */
static const struct soc_enum cic1_mux_enum = SOC_ENUM_SINGLE(
				LPASS_CDC_TX1_MUX_CTL, 0, 2, cic_mux_text);
static const struct soc_enum cic2_mux_enum = SOC_ENUM_SINGLE(
				LPASS_CDC_TX2_MUX_CTL, 0, 2, cic_mux_text);

/* RDAC2 MUX */
static const struct snd_kcontrol_new dec1_mux = SOC_DAPM_ENUM(
				"DEC1 MUX Mux", dec1_mux_enum);
static const struct snd_kcontrol_new dec2_mux = SOC_DAPM_ENUM(
				"DEC2 MUX Mux",	dec2_mux_enum);
static const struct snd_kcontrol_new cic1_mux = SOC_DAPM_ENUM(
				"CIC1 MUX Mux", cic1_mux_enum);
static const struct snd_kcontrol_new cic2_mux = SOC_DAPM_ENUM(
				"CIC2 MUX Mux",	cic2_mux_enum);
static const struct snd_kcontrol_new rx_mix1_inp1_mux = SOC_DAPM_ENUM(
				"RX1 MIX1 INP1 Mux", rx_mix1_inp_enum[0]);
static const struct snd_kcontrol_new rx_mix1_inp2_mux = SOC_DAPM_ENUM(
				"RX1 MIX1 INP2 Mux", rx_mix1_inp_enum[1]);
static const struct snd_kcontrol_new rx_mix1_inp3_mux = SOC_DAPM_ENUM(
				"RX1 MIX1 INP3 Mux", rx_mix1_inp_enum[2]);
static const struct snd_kcontrol_new rx2_mix1_inp1_mux = SOC_DAPM_ENUM(
				"RX2 MIX1 INP1 Mux", rx2_mix1_inp_enum[0]);
static const struct snd_kcontrol_new rx2_mix1_inp2_mux = SOC_DAPM_ENUM(
				"RX2 MIX1 INP2 Mux", rx2_mix1_inp_enum[1]);
static const struct snd_kcontrol_new rx2_mix1_inp3_mux = SOC_DAPM_ENUM(
				"RX2 MIX1 INP3 Mux", rx2_mix1_inp_enum[2]);
static const struct snd_kcontrol_new rx3_mix1_inp1_mux = SOC_DAPM_ENUM(
				"RX3 MIX1 INP1 Mux", rx3_mix1_inp_enum[0]);
static const struct snd_kcontrol_new rx3_mix1_inp2_mux = SOC_DAPM_ENUM(
				"RX3 MIX1 INP2 Mux", rx3_mix1_inp_enum[1]);
static const struct snd_kcontrol_new rx3_mix1_inp3_mux = SOC_DAPM_ENUM(
				"RX3 MIX1 INP3 Mux", rx3_mix1_inp_enum[2]);
static const struct snd_kcontrol_new rx1_mix2_inp1_mux = SOC_DAPM_ENUM(
				"RX1 MIX2 INP1 Mux", rx_mix2_inp1_chain_enum);
static const struct snd_kcontrol_new rx2_mix2_inp1_mux = SOC_DAPM_ENUM(
				"RX2 MIX2 INP1 Mux", rx2_mix2_inp1_chain_enum);

/* Digital Gain control -84 dB to +40 dB in 1 dB steps */
static const DECLARE_TLV_DB_SCALE(digital_gain, -8400, 100, -8400);

/* Cutoff Freq for High Pass Filter at -3dB */
static const char * const hpf_cutoff_text[] = {
	"4Hz", "75Hz", "150Hz",
};

static SOC_ENUM_SINGLE_DECL(tx1_hpf_cutoff_enum, LPASS_CDC_TX1_MUX_CTL, 4,
			    hpf_cutoff_text);
static SOC_ENUM_SINGLE_DECL(tx2_hpf_cutoff_enum, LPASS_CDC_TX2_MUX_CTL, 4,
			    hpf_cutoff_text);

/* cut off for dc blocker inside rx chain */
static const char * const dc_blocker_cutoff_text[] = {
	"4Hz", "75Hz", "150Hz",
};

static SOC_ENUM_SINGLE_DECL(rx1_dcb_cutoff_enum, LPASS_CDC_RX1_B4_CTL, 0,
			    dc_blocker_cutoff_text);
static SOC_ENUM_SINGLE_DECL(rx2_dcb_cutoff_enum, LPASS_CDC_RX2_B4_CTL, 0,
			    dc_blocker_cutoff_text);
static SOC_ENUM_SINGLE_DECL(rx3_dcb_cutoff_enum, LPASS_CDC_RX3_B4_CTL, 0,
			    dc_blocker_cutoff_text);

static int msm8916_wcd_reapply_gain(struct msm8916_wcd_digital_priv *priv,
				   unsigned int reg)
{
	unsigned int value;
	int ret;

	ret = regmap_read(priv->regmap, reg, &value);
	if (ret)
		return ret;

	return regmap_write(priv->regmap, reg, value);
}

static int msm8x16_wcd_codec_set_iir_gain(struct snd_soc_dapm_widget *w,
		struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);

	return msm8916_wcd_reapply_gain(priv, LPASS_CDC_IIR1_GAIN_B1_CTL + 64 * w->shift);
}

static int msm8x16_wcd_get_iir_band_audio_mixer(struct snd_kcontrol *kcontrol,
					    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	struct wcd_iir_filter_ctl *ctl = (void *)kcontrol->private_value;
	unsigned int addr = LPASS_CDC_IIR1_COEF_B1_CTL + 64 * ctl->iir_idx;
	unsigned int data = LPASS_CDC_IIR1_COEF_B2_CTL + 64 * ctl->iir_idx;
	u32 coeff[BAND_MAX] = {};
	unsigned int value;
	int i, byte, ret;

	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret < 0)
		return ret;
	mutex_lock(&priv->iir_lock);
	for (i = 0; i < BAND_MAX; i++) {
		for (byte = 0; byte < sizeof(u32); byte++) {
			ret = regmap_write(priv->regmap, addr,
				((ctl->band_idx * BAND_MAX + i) * sizeof(u32) + byte) & 0x7f);
			if (ret)
				goto out;
			ret = regmap_read(priv->regmap, data, &value);
			if (ret)
				goto out;
			coeff[i] |= (value & (byte == 3 ? 0x3f : 0xff)) << (byte * 8);
		}
	}
	memcpy(ucontrol->value.bytes.data, coeff, sizeof(coeff));
out:
	mutex_unlock(&priv->iir_lock);
	pm_runtime_put_autosuspend(priv->dev);
	return ret;
}

static int msm8x16_wcd_put_iir_band_audio_mixer(struct snd_kcontrol *kcontrol,
					    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	struct wcd_iir_filter_ctl *ctl = (void *)kcontrol->private_value;
	unsigned int addr = LPASS_CDC_IIR1_COEF_B1_CTL + 64 * ctl->iir_idx;
	unsigned int data = LPASS_CDC_IIR1_COEF_B2_CTL + 64 * ctl->iir_idx;
	u32 coeff[BAND_MAX];
	int i, byte, ret;

	memcpy(coeff, ucontrol->value.bytes.data, sizeof(coeff));
	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret < 0)
		return ret;
	mutex_lock(&priv->iir_lock);
	ret = regmap_write(priv->regmap, addr,
			   (ctl->band_idx * BAND_MAX * sizeof(u32)) & 0x7f);
	if (ret)
		goto out;
	for (i = 0; i < BAND_MAX; i++) {
		for (byte = 0; byte < sizeof(u32); byte++) {
			ret = regmap_write(priv->regmap, data,
				(coeff[i] >> (byte * 8)) & (byte == 3 ? 0x3f : 0xff));
			if (ret)
				goto out;
		}
	}
out:
	mutex_unlock(&priv->iir_lock);
	pm_runtime_put_autosuspend(priv->dev);
	return ret;
}

static int wcd_iir_filter_info(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_info *ucontrol)
{
	struct wcd_iir_filter_ctl *ctl =
		(struct wcd_iir_filter_ctl *)kcontrol->private_value;
	struct soc_bytes_ext *params = &ctl->bytes_ext;

	ucontrol->type = SNDRV_CTL_ELEM_TYPE_BYTES;
	ucontrol->count = params->max;

	return 0;
}

static const struct snd_kcontrol_new msm8916_wcd_digital_snd_controls[] = {
	SOC_SINGLE_S8_TLV("RX1 Digital Volume", LPASS_CDC_RX1_VOL_CTL_B2_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("RX2 Digital Volume", LPASS_CDC_RX2_VOL_CTL_B2_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("RX3 Digital Volume", LPASS_CDC_RX3_VOL_CTL_B2_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("TX1 Digital Volume", LPASS_CDC_TX1_VOL_CTL_GAIN,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("TX2 Digital Volume", LPASS_CDC_TX2_VOL_CTL_GAIN,
			-84, 40, digital_gain),
	SOC_ENUM("TX1 HPF Cutoff", tx1_hpf_cutoff_enum),
	SOC_ENUM("TX2 HPF Cutoff", tx2_hpf_cutoff_enum),
	SOC_SINGLE("TX1 HPF Switch", LPASS_CDC_TX1_MUX_CTL, 3, 1, 0),
	SOC_SINGLE("TX2 HPF Switch", LPASS_CDC_TX2_MUX_CTL, 3, 1, 0),
	SOC_ENUM("RX1 DCB Cutoff", rx1_dcb_cutoff_enum),
	SOC_ENUM("RX2 DCB Cutoff", rx2_dcb_cutoff_enum),
	SOC_ENUM("RX3 DCB Cutoff", rx3_dcb_cutoff_enum),
	SOC_SINGLE("RX1 DCB Switch", LPASS_CDC_RX1_B5_CTL, 2, 1, 0),
	SOC_SINGLE("RX2 DCB Switch", LPASS_CDC_RX2_B5_CTL, 2, 1, 0),
	SOC_SINGLE("RX3 DCB Switch", LPASS_CDC_RX3_B5_CTL, 2, 1, 0),
	SOC_SINGLE("RX1 Mute Switch", LPASS_CDC_RX1_B6_CTL, 0, 1, 0),
	SOC_SINGLE("RX2 Mute Switch", LPASS_CDC_RX2_B6_CTL, 0, 1, 0),
	SOC_SINGLE("RX3 Mute Switch", LPASS_CDC_RX3_B6_CTL, 0, 1, 0),

	SOC_SINGLE("IIR1 Band1 Switch", LPASS_CDC_IIR1_CTL, 0, 1, 0),
	SOC_SINGLE("IIR1 Band2 Switch", LPASS_CDC_IIR1_CTL, 1, 1, 0),
	SOC_SINGLE("IIR1 Band3 Switch", LPASS_CDC_IIR1_CTL, 2, 1, 0),
	SOC_SINGLE("IIR1 Band4 Switch", LPASS_CDC_IIR1_CTL, 3, 1, 0),
	SOC_SINGLE("IIR1 Band5 Switch", LPASS_CDC_IIR1_CTL, 4, 1, 0),
	SOC_SINGLE("IIR2 Band1 Switch", LPASS_CDC_IIR2_CTL, 0, 1, 0),
	SOC_SINGLE("IIR2 Band2 Switch", LPASS_CDC_IIR2_CTL, 1, 1, 0),
	SOC_SINGLE("IIR2 Band3 Switch", LPASS_CDC_IIR2_CTL, 2, 1, 0),
	SOC_SINGLE("IIR2 Band4 Switch", LPASS_CDC_IIR2_CTL, 3, 1, 0),
	SOC_SINGLE("IIR2 Band5 Switch", LPASS_CDC_IIR2_CTL, 4, 1, 0),
	WCD_IIR_FILTER_CTL("IIR1 Band1", IIR1, BAND1),
	WCD_IIR_FILTER_CTL("IIR1 Band2", IIR1, BAND2),
	WCD_IIR_FILTER_CTL("IIR1 Band3", IIR1, BAND3),
	WCD_IIR_FILTER_CTL("IIR1 Band4", IIR1, BAND4),
	WCD_IIR_FILTER_CTL("IIR1 Band5", IIR1, BAND5),
	WCD_IIR_FILTER_CTL("IIR2 Band1", IIR2, BAND1),
	WCD_IIR_FILTER_CTL("IIR2 Band2", IIR2, BAND2),
	WCD_IIR_FILTER_CTL("IIR2 Band3", IIR2, BAND3),
	WCD_IIR_FILTER_CTL("IIR2 Band4", IIR2, BAND4),
	WCD_IIR_FILTER_CTL("IIR2 Band5", IIR2, BAND5),
	SOC_SINGLE_S8_TLV("IIR1 INP1 Volume", LPASS_CDC_IIR1_GAIN_B1_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR1 INP2 Volume", LPASS_CDC_IIR1_GAIN_B2_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR1 INP3 Volume", LPASS_CDC_IIR1_GAIN_B3_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR1 INP4 Volume", LPASS_CDC_IIR1_GAIN_B4_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR2 INP1 Volume", LPASS_CDC_IIR2_GAIN_B1_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR2 INP2 Volume", LPASS_CDC_IIR2_GAIN_B2_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR2 INP3 Volume", LPASS_CDC_IIR2_GAIN_B3_CTL,
			-84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("IIR2 INP4 Volume", LPASS_CDC_IIR2_GAIN_B4_CTL,
			-84, 40, digital_gain),

};

static int msm8916_wcd_digital_enable_interpolator(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	int ret;

	if (event == SND_SOC_DAPM_POST_PMU) {
		usleep_range(10000, 10100);
		return msm8916_wcd_reapply_gain(priv, rx_gain_reg[w->shift]);
	}
	ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_RX_RESET_CTL,
				 BIT(w->shift), BIT(w->shift));
	if (ret)
		return ret;
	return regmap_update_bits(priv->regmap, LPASS_CDC_CLK_RX_RESET_CTL,
				  BIT(w->shift), 0);
}

static void msm8916_wcd_unmute_work(struct work_struct *work)
{
	struct msm8916_wcd_decimator *dec = container_of(to_delayed_work(work),
				struct msm8916_wcd_decimator, unmute_work);
	int ret;

	ret = regmap_update_bits(dec->priv->regmap,
		msm8916_wcd_dec_reg(dec->index, LPASS_CDC_TX1_VOL_CTL_CFG),
		TX_VOL_CTL_CFG_MUTE_EN_MASK, 0);
	if (ret)
		dev_err_ratelimited(dec->priv->dev, "DEC%u unmute failed: %d\n",
				    dec->index + 1, ret);
}

static void msm8916_wcd_hpf_work(struct work_struct *work)
{
	struct msm8916_wcd_decimator *dec = container_of(to_delayed_work(work),
				struct msm8916_wcd_decimator, hpf_work);
	int ret;

	ret = regmap_update_bits(dec->priv->regmap,
		msm8916_wcd_dec_reg(dec->index, LPASS_CDC_TX1_MUX_CTL),
		TX_MUX_CTL_CUT_OFF_FREQ_MASK, dec->hpf);
	if (ret)
		dev_err_ratelimited(dec->priv->dev, "DEC%u HPF restore failed: %d\n",
				    dec->index + 1, ret);
}

static int msm8916_wcd_digital_enable_dec(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	struct msm8916_wcd_decimator *dec = &priv->dec[w->shift];
	unsigned int cfg = msm8916_wcd_dec_reg(w->shift, LPASS_CDC_TX1_VOL_CTL_CFG);
	unsigned int mux = msm8916_wcd_dec_reg(w->shift, LPASS_CDC_TX1_MUX_CTL);
	unsigned int value;
	int ret;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		ret = regmap_read(priv->regmap, mux, &value);
		if (ret)
			return ret;
		dec->hpf = value & TX_MUX_CTL_CUT_OFF_FREQ_MASK;
		ret = regmap_update_bits(priv->regmap, cfg, TX_VOL_CTL_CFG_MUTE_EN_MASK,
					 TX_VOL_CTL_CFG_MUTE_EN_ENABLE);
		if (ret)
			return ret;
		return regmap_update_bits(priv->regmap, mux, TX_MUX_CTL_CUT_OFF_FREQ_MASK,
					  TX_MUX_CTL_CF_NEG_3DB_150HZ);
	case SND_SOC_DAPM_POST_PMU:
		ret = regmap_update_bits(priv->regmap, mux, TX_MUX_CTL_HPF_BP_SEL_MASK, 0);
		if (ret)
			return ret;
		ret = msm8916_wcd_reapply_gain(priv, tx_gain_reg[w->shift]);
		if (ret)
			return ret;
		if (priv->variant->sdm660) {
			/* Keep donor settling times without blocking each channel for 50 ms. */
			schedule_delayed_work(&dec->unmute_work, msecs_to_jiffies(50));
			schedule_delayed_work(&dec->hpf_work, msecs_to_jiffies(300));
			return 0;
		}
		return regmap_update_bits(priv->regmap, cfg, TX_VOL_CTL_CFG_MUTE_EN_MASK, 0);
	case SND_SOC_DAPM_PRE_PMD:
		cancel_delayed_work_sync(&dec->unmute_work);
		cancel_delayed_work_sync(&dec->hpf_work);
		ret = regmap_update_bits(priv->regmap, cfg, TX_VOL_CTL_CFG_MUTE_EN_MASK,
					 TX_VOL_CTL_CFG_MUTE_EN_ENABLE);
		if (ret)
			return ret;
		if (priv->variant->sdm660)
			msleep(20);
		return regmap_update_bits(priv->regmap, mux, TX_MUX_CTL_HPF_BP_SEL_MASK,
					  TX_MUX_CTL_HPF_BP_SEL_BYPASS);
	case SND_SOC_DAPM_POST_PMD:
		ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_TX_RESET_B1_CTL,
					 BIT(w->shift), BIT(w->shift));
		if (ret)
			return ret;
		ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_TX_RESET_B1_CTL,
					 BIT(w->shift), 0);
		if (ret)
			return ret;
		ret = regmap_update_bits(priv->regmap, mux,
			TX_MUX_CTL_HPF_BP_SEL_MASK | TX_MUX_CTL_CUT_OFF_FREQ_MASK,
			TX_MUX_CTL_HPF_BP_SEL_BYPASS | dec->hpf);
		if (ret)
			return ret;
		return regmap_update_bits(priv->regmap, cfg, TX_VOL_CTL_CFG_MUTE_EN_MASK, 0);
	}
	return 0;
}

static int msm8916_wcd_digital_enable_dmic(struct snd_soc_dapm_widget *w,
					 struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	unsigned int dmic, div = priv->variant->sdm660 ? 2 : 1;
	unsigned int reg;
	const char *num = strpbrk(w->name, "1234");
	int ret;

	if (!num || kstrtouint(num, 10, &dmic) || dmic < 1 ||
	    dmic > (priv->variant->sdm660 ? 4 : 2))
		return -EINVAL;
	if (event != SND_SOC_DAPM_PRE_PMU)
		return 0;
	reg = dmic <= 2 ? LPASS_CDC_CLK_DMIC_B1_CTL : LPASS_CDC_CLK_DMIC_B2_CTL;
	ret = regmap_update_bits(priv->regmap, reg, DMIC_B1_CTL_DMIC0_CLK_SEL_MASK,
				 div << 1);
	if (ret)
		return ret;
	return regmap_update_bits(priv->regmap, LPASS_CDC_TX1_DMIC_CTL + (dmic - 1) * 0x20,
				  TXN_DMIC_CTL_CLK_SEL_MASK, div);
}

static int msm8916_wcd_mclk_event(struct snd_soc_dapm_widget *w,
				 struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	int ret, err;

	/* Keep the real clock on across DAPM's delayed playback powerdown too. */
	if (event == SND_SOC_DAPM_PRE_PMU) {
		if (priv->dapm_pm_ref)
			return 0;
		ret = pm_runtime_resume_and_get(priv->dev);
		if (ret < 0)
			return ret;
		ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_MCLK_CTL,
					 MCLK_CTL_MCLK_EN_MASK, MCLK_CTL_MCLK_EN_ENABLE);
		if (ret)
			goto put;
		ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_PDM_CTL,
			LPASS_CDC_CLK_PDM_CTL_PDM_CLK_SEL_MASK,
			LPASS_CDC_CLK_PDM_CTL_PDM_CLK_SEL_FB);
		if (!ret) {
			priv->dapm_pm_ref = true;
			return 0;
		}
		regmap_update_bits(priv->regmap, LPASS_CDC_CLK_MCLK_CTL,
				   MCLK_CTL_MCLK_EN_MASK, 0);
	} else {
		/* DAPM may call POST_PMD even when PRE_PMU failed. */
		if (!priv->dapm_pm_ref)
			return 0;
		priv->dapm_pm_ref = false;
		/* DAPM aggregates all playback, capture and sidetone users. */
		ret = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_PDM_CTL,
					 LPASS_CDC_CLK_PDM_CTL_PDM_CLK_SEL_MASK, 0);
		err = regmap_update_bits(priv->regmap, LPASS_CDC_CLK_MCLK_CTL,
					 MCLK_CTL_MCLK_EN_MASK, 0);
		if (!ret)
			ret = err;
	}
put:
	pm_runtime_put_autosuspend(priv->dev);
	return ret;
}

static const char * const iir_inp1_text[] = {
	"ZERO", "DEC1", "DEC2", "RX1", "RX2", "RX3"
};

static const struct soc_enum iir1_inp1_mux_enum =
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_EQ1_B1_CTL,
		0, 6, iir_inp1_text);

static const struct soc_enum iir2_inp1_mux_enum =
	SOC_ENUM_SINGLE(LPASS_CDC_CONN_EQ2_B1_CTL,
		0, 6, iir_inp1_text);

static const struct snd_kcontrol_new iir1_inp1_mux =
	SOC_DAPM_ENUM("IIR1 INP1 Mux", iir1_inp1_mux_enum);

static const struct snd_kcontrol_new iir2_inp1_mux =
	SOC_DAPM_ENUM("IIR2 INP1 Mux", iir2_inp1_mux_enum);

static const struct snd_soc_dapm_widget msm8916_wcd_digital_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("I2S RX1", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("I2S RX2", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("I2S RX3", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("PDM_RX1"),
	SND_SOC_DAPM_OUTPUT("PDM_RX2"),
	SND_SOC_DAPM_OUTPUT("PDM_RX3"),
	SND_SOC_DAPM_INPUT("LPASS_PDM_TX"),
	SND_SOC_DAPM_MIXER("RX1 MIX1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("RX2 MIX1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("RX3 MIX1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER_E("RX1 INT", LPASS_CDC_CLK_RX_B1_CTL, 0, 0, NULL,
			     0, msm8916_wcd_digital_enable_interpolator,
			     SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("RX2 INT", LPASS_CDC_CLK_RX_B1_CTL, 1, 0, NULL,
			     0, msm8916_wcd_digital_enable_interpolator,
			     SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("RX3 INT", LPASS_CDC_CLK_RX_B1_CTL, 2, 0, NULL,
			     0, msm8916_wcd_digital_enable_interpolator,
			     SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MUX("RX1 MIX1 INP1", SND_SOC_NOPM, 0, 0,
			 &rx_mix1_inp1_mux),
	SND_SOC_DAPM_MUX("RX1 MIX1 INP2", SND_SOC_NOPM, 0, 0,
			 &rx_mix1_inp2_mux),
	SND_SOC_DAPM_MUX("RX1 MIX1 INP3", SND_SOC_NOPM, 0, 0,
			 &rx_mix1_inp3_mux),
	SND_SOC_DAPM_MUX("RX2 MIX1 INP1", SND_SOC_NOPM, 0, 0,
			 &rx2_mix1_inp1_mux),
	SND_SOC_DAPM_MUX("RX2 MIX1 INP2", SND_SOC_NOPM, 0, 0,
			 &rx2_mix1_inp2_mux),
	SND_SOC_DAPM_MUX("RX2 MIX1 INP3", SND_SOC_NOPM, 0, 0,
			 &rx2_mix1_inp3_mux),
	SND_SOC_DAPM_MUX("RX3 MIX1 INP1", SND_SOC_NOPM, 0, 0,
			 &rx3_mix1_inp1_mux),
	SND_SOC_DAPM_MUX("RX3 MIX1 INP2", SND_SOC_NOPM, 0, 0,
			 &rx3_mix1_inp2_mux),
	SND_SOC_DAPM_MUX("RX3 MIX1 INP3", SND_SOC_NOPM, 0, 0,
			 &rx3_mix1_inp3_mux),
	SND_SOC_DAPM_MUX("RX1 MIX2 INP1", SND_SOC_NOPM, 0, 0,
			 &rx1_mix2_inp1_mux),
	SND_SOC_DAPM_MUX("RX2 MIX2 INP1", SND_SOC_NOPM, 0, 0,
			 &rx2_mix2_inp1_mux),
	SND_SOC_DAPM_MIXER("ADC1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("ADC2", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("ADC3", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("RX_I2S_CLK", LPASS_CDC_CLK_RX_I2S_CTL,
			    4, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("MCLK", -3, SND_SOC_NOPM, 0, 0,
		msm8916_wcd_mclk_event, SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("PDM_CLK", LPASS_CDC_CLK_PDM_CTL, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("CDC_CONN", -2, LPASS_CDC_CLK_OTHR_CTL, 2, 0,
			      NULL, 0),
	SND_SOC_DAPM_PGA_E("IIR1", LPASS_CDC_CLK_SD_CTL, 0, 0, NULL, 0,
		msm8x16_wcd_codec_set_iir_gain, SND_SOC_DAPM_POST_PMU),
	SND_SOC_DAPM_PGA_E("IIR2", LPASS_CDC_CLK_SD_CTL, 1, 0, NULL, 0,
		msm8x16_wcd_codec_set_iir_gain, SND_SOC_DAPM_POST_PMU),
};

static const struct snd_soc_dapm_widget msm8916_capture_widgets[] = {
	SND_SOC_DAPM_MUX("CIC1 MUX", SND_SOC_NOPM, 0, 0, &cic1_mux),
	SND_SOC_DAPM_MUX("CIC2 MUX", SND_SOC_NOPM, 0, 0, &cic2_mux),
	SND_SOC_DAPM_MUX_E("DEC1 MUX", LPASS_CDC_CLK_TX_CLK_EN_B1_CTL, 0, 0,
			   &dec1_mux, msm8916_wcd_digital_enable_dec,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MUX_E("DEC2 MUX", LPASS_CDC_CLK_TX_CLK_EN_B1_CTL, 1, 0,
			   &dec2_mux, msm8916_wcd_digital_enable_dec,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			   SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_AIF_OUT("I2S TX1", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX2", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX3", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_ADC_E("DMIC1", NULL, SND_SOC_NOPM, 0, 0,
			   msm8916_wcd_digital_enable_dmic,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_ADC_E("DMIC2", NULL, SND_SOC_NOPM, 0, 0,
			   msm8916_wcd_digital_enable_dmic,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("DMIC_CLK", LPASS_CDC_CLK_DMIC_B1_CTL, 0, 0,
			    NULL, 0),
	SND_SOC_DAPM_SUPPLY("TX_I2S_CLK", LPASS_CDC_CLK_TX_I2S_CTL, 4, 0,
			    NULL, 0),
	SND_SOC_DAPM_MIC("Digital Mic1", NULL),
	SND_SOC_DAPM_MIC("Digital Mic2", NULL),
	SND_SOC_DAPM_MUX("IIR1 INP1 MUX", SND_SOC_NOPM, 0, 0, &iir1_inp1_mux),
	SND_SOC_DAPM_MUX("IIR2 INP1 MUX", SND_SOC_NOPM, 0, 0, &iir2_inp1_mux),
};



static const struct snd_soc_dapm_route msm8916_wcd_digital_audio_map[] = {
	{"CDC_CONN", NULL, "MCLK"},
	{"IIR1", NULL, "MCLK"},
	{"IIR2", NULL, "MCLK"},
	{"I2S RX1",  NULL, "AIF1 Playback"},
	{"I2S RX2",  NULL, "AIF1 Playback"},
	{"I2S RX3",  NULL, "AIF1 Playback"},
	{"ADC1", NULL, "LPASS_PDM_TX"},
	{"ADC2", NULL, "LPASS_PDM_TX"},
	{"ADC3", NULL, "LPASS_PDM_TX"},
	{"I2S RX1", NULL, "RX_I2S_CLK"},
	{"I2S RX2", NULL, "RX_I2S_CLK"},
	{"I2S RX3", NULL, "RX_I2S_CLK"},
	{"RX_I2S_CLK", NULL, "PDM_CLK"},
	{"RX_I2S_CLK", NULL, "MCLK"},
	{"RX_I2S_CLK", NULL, "CDC_CONN"},
	{"PDM_RX1", NULL, "RX1 INT"},
	{"RX1 MIX1", NULL, "RX1 MIX1 INP1"},
	{"RX1 MIX1", NULL, "RX1 MIX1 INP2"},
	{"RX1 MIX1", NULL, "RX1 MIX1 INP3"},
	{"RX1 MIX1 INP1", "RX1", "I2S RX1"},
	{"RX1 MIX1 INP1", "RX2", "I2S RX2"},
	{"RX1 MIX1 INP1", "RX3", "I2S RX3"},
	{"RX1 MIX1 INP1", "IIR1", "IIR1"},
	{"RX1 MIX1 INP1", "IIR2", "IIR2"},
	{"RX1 MIX1 INP2", "RX1", "I2S RX1"},
	{"RX1 MIX1 INP2", "RX2", "I2S RX2"},
	{"RX1 MIX1 INP2", "RX3", "I2S RX3"},
	{"RX1 MIX1 INP2", "IIR1", "IIR1"},
	{"RX1 MIX1 INP2", "IIR2", "IIR2"},
	{"RX1 MIX1 INP3", "RX1", "I2S RX1"},
	{"RX1 MIX1 INP3", "RX2", "I2S RX2"},
	{"RX1 MIX1 INP3", "RX3", "I2S RX3"},
	{"PDM_RX2", NULL, "RX2 INT"},
	{"RX2 MIX1", NULL, "RX2 MIX1 INP1"},
	{"RX2 MIX1", NULL, "RX2 MIX1 INP2"},
	{"RX2 MIX1", NULL, "RX2 MIX1 INP3"},
	{"RX2 MIX1 INP1", "RX1", "I2S RX1"},
	{"RX2 MIX1 INP1", "RX2", "I2S RX2"},
	{"RX2 MIX1 INP1", "RX3", "I2S RX3"},
	{"RX2 MIX1 INP1", "IIR1", "IIR1"},
	{"RX2 MIX1 INP1", "IIR2", "IIR2"},
	{"RX2 MIX1 INP2", "RX1", "I2S RX1"},
	{"RX2 MIX1 INP2", "RX2", "I2S RX2"},
	{"RX2 MIX1 INP2", "RX3", "I2S RX3"},
	{"RX2 MIX1 INP2", "IIR1", "IIR1"},
	{"RX2 MIX1 INP2", "IIR2", "IIR2"},
	{"RX2 MIX1 INP3", "RX1", "I2S RX1"},
	{"RX2 MIX1 INP3", "RX2", "I2S RX2"},
	{"RX2 MIX1 INP3", "RX3", "I2S RX3"},
	{"PDM_RX3", NULL, "RX3 INT"},
	{"RX3 INT", NULL, "RX3 MIX1"},
	{"RX3 MIX1", NULL, "RX3 MIX1 INP1"},
	{"RX3 MIX1", NULL, "RX3 MIX1 INP2"},
	{"RX3 MIX1", NULL, "RX3 MIX1 INP3"},
	{"RX3 MIX1 INP1", "RX1", "I2S RX1"},
	{"RX3 MIX1 INP1", "RX2", "I2S RX2"},
	{"RX3 MIX1 INP1", "RX3", "I2S RX3"},
	{"RX3 MIX1 INP1", "IIR1", "IIR1"},
	{"RX3 MIX1 INP1", "IIR2", "IIR2"},
	{"RX3 MIX1 INP2", "RX1", "I2S RX1"},
	{"RX3 MIX1 INP2", "RX2", "I2S RX2"},
	{"RX3 MIX1 INP2", "RX3", "I2S RX3"},
	{"RX3 MIX1 INP2", "IIR1", "IIR1"},
	{"RX3 MIX1 INP2", "IIR2", "IIR2"},
	{"RX1 MIX2 INP1", "IIR1", "IIR1"},
	{"RX2 MIX2 INP1", "IIR1", "IIR1"},
	{"RX1 MIX2 INP1", "IIR2", "IIR2"},
	{"RX2 MIX2 INP1", "IIR2", "IIR2"},
	{"IIR1", NULL, "IIR1 INP1 MUX"},
	{"IIR2", NULL, "IIR2 INP1 MUX"},
	{"RX3 MIX1 INP3", "RX1", "I2S RX1"},
	{"RX3 MIX1 INP3", "RX2", "I2S RX2"},
	{"RX3 MIX1 INP3", "RX3", "I2S RX3"},
};

static const struct snd_soc_dapm_route msm8916_capture_routes[] = {
	{"RX1 INT", NULL, "RX1 MIX1"},
	{"RX2 INT", NULL, "RX2 MIX1"},
	{"AIF1 Capture", NULL, "I2S TX1"},
	{"AIF1 Capture", NULL, "I2S TX2"},
	{"AIF1 Capture", NULL, "I2S TX3"},
	{"CIC1 MUX", "DMIC", "DEC1 MUX"},
	{"CIC1 MUX", "AMIC", "DEC1 MUX"},
	{"CIC2 MUX", "DMIC", "DEC2 MUX"},
	{"CIC2 MUX", "AMIC", "DEC2 MUX"},
	{"DEC1 MUX", "DMIC1", "DMIC1"},
	{"DEC1 MUX", "DMIC2", "DMIC2"},
	{"DEC1 MUX", "ADC1", "ADC1"},
	{"DEC1 MUX", "ADC2", "ADC2"},
	{"DEC1 MUX", "ADC3", "ADC3"},
	{"DEC1 MUX", NULL, "CDC_CONN"},
	{"DEC2 MUX", "DMIC1", "DMIC1"},
	{"DEC2 MUX", "DMIC2", "DMIC2"},
	{"DEC2 MUX", "ADC1", "ADC1"},
	{"DEC2 MUX", "ADC2", "ADC2"},
	{"DEC2 MUX", "ADC3", "ADC3"},
	{"DEC2 MUX", NULL, "CDC_CONN"},
	{"DMIC1", NULL, "DMIC_CLK"},
	{"DMIC2", NULL, "DMIC_CLK"},
	{"I2S TX1", NULL, "CIC1 MUX"},
	{"I2S TX2", NULL, "CIC2 MUX"},
	{"I2S TX1", NULL, "TX_I2S_CLK"},
	{"I2S TX2", NULL, "TX_I2S_CLK"},
	{"TX_I2S_CLK", NULL, "MCLK"},
	{"TX_I2S_CLK", NULL, "PDM_CLK"},
	{"IIR1 INP1 MUX", "DEC1", "DEC1 MUX"},
	{"IIR1 INP1 MUX", "DEC2", "DEC2 MUX"},
	{"IIR2 INP1 MUX", "DEC1", "DEC1 MUX"},
	{"IIR2 INP1 MUX", "DEC2", "DEC2 MUX"},
};

/* SDM660 uses automatic AMIC/DMIC selection, not the MSM8916 CIC controls. */
static const char * const sdm660_dec_text[] = {
	"ZERO", "ADC1", "ADC2", "ADC3", "DMIC1", "DMIC2", "DMIC3", "DMIC4",
};

static int sdm660_wcd_put_dec_mux(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_widget *w = snd_soc_dapm_kcontrol_to_widget(kcontrol);
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	const struct soc_enum *e = (void *)kcontrol->private_value;
	unsigned int item = ucontrol->value.enumerated.item[0];
	int ret;

	if (item >= e->items)
		return -EINVAL;
	ret = regmap_update_bits(priv->regmap,
		msm8916_wcd_dec_reg(w->shift, LPASS_CDC_TX1_MUX_CTL), BIT(0),
		item >= 4 ? BIT(0) : 0);
	if (ret)
		return ret;
	return snd_soc_dapm_put_enum_double(kcontrol, ucontrol);
}

#define SDM660_DEC_MUX(n, reg, shift) \
static SOC_ENUM_SINGLE_DECL(sdm660_dec##n##_enum, reg, shift, sdm660_dec_text); \
static const struct snd_kcontrol_new sdm660_dec##n##_mux = \
	SOC_DAPM_ENUM_EXT("DEC" #n " MUX Mux", sdm660_dec##n##_enum, \
			snd_soc_dapm_get_enum_double, sdm660_wcd_put_dec_mux)

SDM660_DEC_MUX(1, LPASS_CDC_CONN_TX_B1_CTL, 0);
SDM660_DEC_MUX(2, LPASS_CDC_CONN_TX_B1_CTL, 3);
SDM660_DEC_MUX(3, LPASS_CDC_CONN_TX_B2_CTL, 0);
SDM660_DEC_MUX(4, LPASS_CDC_CONN_TX_B2_CTL, 3);
SDM660_DEC_MUX(5, LPASS_CDC_CONN_TX_B3_CTL, 0);

static const char * const sdm660_tx2_inp1_text[] = { "ZERO", "RX_MIX1", "DEC3" };
static const char * const sdm660_tx2_inp2_text[] = { "ZERO", "RX_MIX2", "RX_MIX3", "DEC4" };
static const char * const sdm660_tx3_inp2_text[] = { "DEC4", "DEC5" };
static SOC_ENUM_SINGLE_DECL(sdm660_tx2_inp1_enum, LPASS_CDC_CONN_TX_I2S_SD1_CTL,
			    2, sdm660_tx2_inp1_text);
static SOC_ENUM_SINGLE_DECL(sdm660_tx2_inp2_enum, LPASS_CDC_CONN_TX_I2S_SD1_CTL,
			    0, sdm660_tx2_inp2_text);
static SOC_ENUM_SINGLE_DECL(sdm660_tx3_inp2_enum, LPASS_CDC_CONN_TX_I2S_SD1_CTL,
			    4, sdm660_tx3_inp2_text);
static const struct snd_kcontrol_new sdm660_tx2_inp1_mux =
	SOC_DAPM_ENUM("I2S TX2 INP1 Mux", sdm660_tx2_inp1_enum);
static const struct snd_kcontrol_new sdm660_tx2_inp2_mux =
	SOC_DAPM_ENUM("I2S TX2 INP2 Mux", sdm660_tx2_inp2_enum);
static const struct snd_kcontrol_new sdm660_tx3_inp2_mux =
	SOC_DAPM_ENUM("I2S TX3 INP2 Mux", sdm660_tx3_inp2_enum);
static const char * const sdm660_iir_text[] = {
	"ZERO", "DEC1", "DEC2", "RX1", "RX2", "RX3", "DEC3", "DEC4",
};
static SOC_ENUM_SINGLE_DECL(sdm660_iir1_enum, LPASS_CDC_CONN_EQ1_B1_CTL, 0, sdm660_iir_text);
static SOC_ENUM_SINGLE_DECL(sdm660_iir2_enum, LPASS_CDC_CONN_EQ2_B1_CTL, 0, sdm660_iir_text);
static const struct snd_kcontrol_new sdm660_iir1_mux =
	SOC_DAPM_ENUM("IIR1 INP1 Mux", sdm660_iir1_enum);
static const struct snd_kcontrol_new sdm660_iir2_mux =
	SOC_DAPM_ENUM("IIR2 INP1 Mux", sdm660_iir2_enum);

#define SDM660_DEC_WIDGET(n) \
	SND_SOC_DAPM_MUX_E("DEC" #n " MUX", LPASS_CDC_CLK_TX_CLK_EN_B1_CTL, n - 1, 0, \
		&sdm660_dec##n##_mux, msm8916_wcd_digital_enable_dec, \
		SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU | \
		SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_POST_PMD)
static const struct snd_soc_dapm_widget sdm660_capture_widgets[] = {
	SDM660_DEC_WIDGET(1),
	SDM660_DEC_WIDGET(2),
	SDM660_DEC_WIDGET(3),
	SDM660_DEC_WIDGET(4),
	SDM660_DEC_WIDGET(5),
	SND_SOC_DAPM_ADC_E("DMIC1", NULL, SND_SOC_NOPM, 0, 0,
		msm8916_wcd_digital_enable_dmic, SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_INPUT("DMIC1 IN"),
	SND_SOC_DAPM_ADC_E("DMIC2", NULL, SND_SOC_NOPM, 0, 0,
		msm8916_wcd_digital_enable_dmic, SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_INPUT("DMIC2 IN"),
	SND_SOC_DAPM_ADC_E("DMIC3", NULL, SND_SOC_NOPM, 0, 0,
		msm8916_wcd_digital_enable_dmic, SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_INPUT("DMIC3 IN"),
	SND_SOC_DAPM_ADC_E("DMIC4", NULL, SND_SOC_NOPM, 0, 0,
		msm8916_wcd_digital_enable_dmic, SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_INPUT("DMIC4 IN"),
	SND_SOC_DAPM_SUPPLY("DMIC_CLK", LPASS_CDC_CLK_DMIC_B1_CTL, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("DMIC2_CLK", LPASS_CDC_CLK_DMIC_B2_CTL, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("TX_I2S_CLK", LPASS_CDC_CLK_TX_I2S_CTL, 4, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("TX2_I2S_CLK", LPASS_CDC_CLK_TX2_I2S_CTL, 4, 0, NULL, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX1", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX2", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX3", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX4", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX5", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("I2S TX6", NULL, 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_MUX("I2S TX2 INP1", SND_SOC_NOPM, 0, 0, &sdm660_tx2_inp1_mux),
	SND_SOC_DAPM_MUX("I2S TX2 INP2", SND_SOC_NOPM, 0, 0, &sdm660_tx2_inp2_mux),
	SND_SOC_DAPM_MUX("I2S TX3 INP2", SND_SOC_NOPM, 0, 0, &sdm660_tx3_inp2_mux),
	SND_SOC_DAPM_MIXER("RX1 MIX2", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("RX2 MIX2", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MUX("IIR1 INP1 MUX", SND_SOC_NOPM, 0, 0, &sdm660_iir1_mux),
	SND_SOC_DAPM_MUX("IIR2 INP1 MUX", SND_SOC_NOPM, 0, 0, &sdm660_iir2_mux),
};

static const struct snd_soc_dapm_route sdm660_capture_routes[] = {
	{"RX1 INT", NULL, "RX1 MIX2"},
	{"RX2 INT", NULL, "RX2 MIX2"},
	{"DEC1 MUX", "ADC1", "ADC1"},
	{"DEC1 MUX", "ADC2", "ADC2"},
	{"DEC1 MUX", "ADC3", "ADC3"},
	{"DEC1 MUX", "DMIC1", "DMIC1"},
	{"DEC1 MUX", "DMIC2", "DMIC2"},
	{"DEC1 MUX", "DMIC3", "DMIC3"},
	{"DEC1 MUX", "DMIC4", "DMIC4"},
	{"DEC1 MUX", NULL, "CDC_CONN"},
	{"DEC2 MUX", "ADC1", "ADC1"},
	{"DEC2 MUX", "ADC2", "ADC2"},
	{"DEC2 MUX", "ADC3", "ADC3"},
	{"DEC2 MUX", "DMIC1", "DMIC1"},
	{"DEC2 MUX", "DMIC2", "DMIC2"},
	{"DEC2 MUX", "DMIC3", "DMIC3"},
	{"DEC2 MUX", "DMIC4", "DMIC4"},
	{"DEC2 MUX", NULL, "CDC_CONN"},
	{"DEC3 MUX", "ADC1", "ADC1"},
	{"DEC3 MUX", "ADC2", "ADC2"},
	{"DEC3 MUX", "ADC3", "ADC3"},
	{"DEC3 MUX", "DMIC1", "DMIC1"},
	{"DEC3 MUX", "DMIC2", "DMIC2"},
	{"DEC3 MUX", "DMIC3", "DMIC3"},
	{"DEC3 MUX", "DMIC4", "DMIC4"},
	{"DEC3 MUX", NULL, "CDC_CONN"},
	{"DEC4 MUX", "ADC1", "ADC1"},
	{"DEC4 MUX", "ADC2", "ADC2"},
	{"DEC4 MUX", "ADC3", "ADC3"},
	{"DEC4 MUX", "DMIC1", "DMIC1"},
	{"DEC4 MUX", "DMIC2", "DMIC2"},
	{"DEC4 MUX", "DMIC3", "DMIC3"},
	{"DEC4 MUX", "DMIC4", "DMIC4"},
	{"DEC4 MUX", NULL, "CDC_CONN"},
	{"DEC5 MUX", "ADC1", "ADC1"},
	{"DEC5 MUX", "ADC2", "ADC2"},
	{"DEC5 MUX", "ADC3", "ADC3"},
	{"DEC5 MUX", "DMIC1", "DMIC1"},
	{"DEC5 MUX", "DMIC2", "DMIC2"},
	{"DEC5 MUX", "DMIC3", "DMIC3"},
	{"DEC5 MUX", "DMIC4", "DMIC4"},
	{"DEC5 MUX", NULL, "CDC_CONN"},
	{"DMIC1", NULL, "DMIC1 IN"},
	{"DMIC2", NULL, "DMIC2 IN"},
	{"DMIC3", NULL, "DMIC3 IN"},
	{"DMIC4", NULL, "DMIC4 IN"},
	{"DMIC1", NULL, "DMIC_CLK"},
	{"DMIC2", NULL, "DMIC_CLK"},
	{"DMIC3", NULL, "DMIC2_CLK"},
	{"DMIC4", NULL, "DMIC2_CLK"},
	{"DMIC_CLK", NULL, "MCLK"},
	{"DMIC2_CLK", NULL, "MCLK"},
	{"AIF1 Capture", NULL, "I2S TX1"},
	{"AIF1 Capture", NULL, "I2S TX2"},
	{"AIF1 Capture", NULL, "I2S TX3"},
	{"AIF1 Capture", NULL, "I2S TX4"},
	/* TX5/6 are the second serial interface, not extra TX1 channels. */
	{"AIF2 Capture", NULL, "I2S TX5"},
	{"AIF2 Capture", NULL, "I2S TX6"},
	{"I2S TX1", NULL, "DEC1 MUX"},
	{"I2S TX2", NULL, "DEC2 MUX"},
	{"I2S TX3", NULL, "I2S TX2 INP1"},
	{"I2S TX4", NULL, "I2S TX2 INP2"},
	{"I2S TX5", NULL, "DEC3 MUX"},
	{"I2S TX6", NULL, "I2S TX3 INP2"},
	{"I2S TX2 INP1", "RX_MIX1", "RX1 MIX2"},
	{"I2S TX2 INP1", "DEC3", "DEC3 MUX"},
	{"I2S TX2 INP2", "RX_MIX2", "RX2 MIX2"},
	{"I2S TX2 INP2", "RX_MIX3", "RX3 MIX1"},
	{"I2S TX2 INP2", "DEC4", "DEC4 MUX"},
	{"I2S TX3 INP2", "DEC4", "DEC4 MUX"},
	{"I2S TX3 INP2", "DEC5", "DEC5 MUX"},
	{"I2S TX1", NULL, "TX_I2S_CLK"},
	{"I2S TX2", NULL, "TX_I2S_CLK"},
	{"I2S TX3", NULL, "TX_I2S_CLK"},
	{"I2S TX4", NULL, "TX_I2S_CLK"},
	{"I2S TX5", NULL, "TX2_I2S_CLK"},
	{"I2S TX6", NULL, "TX2_I2S_CLK"},
	{"TX_I2S_CLK", NULL, "MCLK"},
	{"TX_I2S_CLK", NULL, "PDM_CLK"},
	{"TX2_I2S_CLK", NULL, "MCLK"},
	{"TX2_I2S_CLK", NULL, "PDM_CLK"},
	{"RX1 MIX2", NULL, "RX1 MIX1"},
	{"RX1 MIX2", NULL, "RX1 MIX2 INP1"},
	{"RX2 MIX2", NULL, "RX2 MIX1"},
	{"RX2 MIX2", NULL, "RX2 MIX2 INP1"},
	{"IIR1 INP1 MUX", "DEC1", "DEC1 MUX"},
	{"IIR1 INP1 MUX", "DEC2", "DEC2 MUX"},
	{"IIR1 INP1 MUX", "DEC3", "DEC3 MUX"},
	{"IIR1 INP1 MUX", "DEC4", "DEC4 MUX"},
	{"IIR2 INP1 MUX", "DEC1", "DEC1 MUX"},
	{"IIR2 INP1 MUX", "DEC2", "DEC2 MUX"},
	{"IIR2 INP1 MUX", "DEC3", "DEC3 MUX"},
	{"IIR2 INP1 MUX", "DEC4", "DEC4 MUX"},
};

static SOC_ENUM_SINGLE_DECL(sdm660_tx3_hpf_enum, LPASS_CDC_TX3_MUX_CTL, 4, hpf_cutoff_text);
static SOC_ENUM_SINGLE_DECL(sdm660_tx4_hpf_enum, LPASS_CDC_TX4_MUX_CTL, 4, hpf_cutoff_text);
static SOC_ENUM_SINGLE_DECL(sdm660_tx5_hpf_enum, LPASS_CDC_TX5_MUX_CTL, 4, hpf_cutoff_text);
static const struct snd_kcontrol_new sdm660_controls[] = {
	SOC_SINGLE_S8_TLV("TX3 Digital Volume", LPASS_CDC_TX3_VOL_CTL_GAIN, -84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("TX4 Digital Volume", LPASS_CDC_TX4_VOL_CTL_GAIN, -84, 40, digital_gain),
	SOC_SINGLE_S8_TLV("TX5 Digital Volume", LPASS_CDC_TX5_VOL_CTL_GAIN, -84, 40, digital_gain),
	SOC_ENUM("TX3 HPF Cutoff", sdm660_tx3_hpf_enum),
	SOC_ENUM("TX4 HPF Cutoff", sdm660_tx4_hpf_enum),
	SOC_ENUM("TX5 HPF Cutoff", sdm660_tx5_hpf_enum),
	SOC_SINGLE("TX3 HPF Switch", LPASS_CDC_TX3_MUX_CTL, 3, 1, 0),
	SOC_SINGLE("TX4 HPF Switch", LPASS_CDC_TX4_MUX_CTL, 3, 1, 0),
	SOC_SINGLE("TX5 HPF Switch", LPASS_CDC_TX5_MUX_CTL, 3, 1, 0),
};

static int msm8916_wcd_digital_component_probe(struct snd_soc_component *component)
{
	struct msm8916_wcd_digital_priv *priv = dev_get_drvdata(component->dev);
	struct snd_soc_dapm_context *dapm = snd_soc_component_to_dapm(component);
	int ret;

	snd_soc_component_set_drvdata(component, priv);
	if (priv->variant->sdm660) {
		ret = snd_soc_add_component_controls(component, sdm660_controls,
						     ARRAY_SIZE(sdm660_controls));
		if (ret)
			return ret;
		ret = snd_soc_dapm_new_controls(dapm, sdm660_capture_widgets,
						ARRAY_SIZE(sdm660_capture_widgets));
		if (ret)
			return ret;
		return snd_soc_dapm_add_routes(dapm, sdm660_capture_routes,
					       ARRAY_SIZE(sdm660_capture_routes));
	}
	ret = snd_soc_dapm_new_controls(dapm, msm8916_capture_widgets,
						ARRAY_SIZE(msm8916_capture_widgets));
	if (ret)
		return ret;
	return snd_soc_dapm_add_routes(dapm, msm8916_capture_routes,
					       ARRAY_SIZE(msm8916_capture_routes));
}

static void msm8916_wcd_digital_component_remove(struct snd_soc_component *component)
{
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	int i;

	for (i = 0; i < ARRAY_SIZE(priv->dec); i++) {
		cancel_delayed_work_sync(&priv->dec[i].unmute_work);
		cancel_delayed_work_sync(&priv->dec[i].hpf_work);
	}
}

static int msm8916_wcd_digital_component_set_sysclk(struct snd_soc_component *component,
				int clk_id, int source, unsigned int freq, int dir)
{
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(component);
	int ret;

	if (freq != 9600000 && (priv->variant->sdm660 || freq != 12288000))
		return -EINVAL;
	mutex_lock(&priv->stream_lock);
	if (priv->streams && freq != clk_get_rate(priv->mclk))
		ret = -EBUSY;
	else
		ret = clk_set_rate(priv->mclk, freq);
	mutex_unlock(&priv->stream_lock);
	return ret;
}

static int msm8916_wcd_digital_startup(struct snd_pcm_substream *substream,
				      struct snd_soc_dai *dai)
{
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(dai->component);
	unsigned long rate;
	unsigned int value;
	int ret;

	mutex_lock(&priv->stream_lock);
	rate = clk_get_rate(priv->mclk);
	if (rate == 9600000)
		value = TOP_CTL_DIG_MCLK_FREQ_F_9_6MHZ;
	else if (rate == 12288000 && !priv->variant->sdm660)
		value = TOP_CTL_DIG_MCLK_FREQ_F_12_288MHZ;
	else {
		ret = dev_err_probe(priv->dev, -EINVAL, "Invalid mclk rate %lu\n", rate);
		goto out;
	}
	ret = regmap_update_bits(priv->regmap, LPASS_CDC_TOP_CTL,
				 TOP_CTL_DIG_MCLK_FREQ_MASK, value);
	if (!ret)
		priv->streams++;
out:
	mutex_unlock(&priv->stream_lock);
	return ret;
}

static void msm8916_wcd_digital_shutdown(struct snd_pcm_substream *substream,
					struct snd_soc_dai *dai)
{
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(dai->component);

	mutex_lock(&priv->stream_lock);
	if (priv->streams)
		priv->streams--;
	mutex_unlock(&priv->stream_lock);
	/* Shared MCLK/PDM gates belong to DAPM, never an individual stream. */
}

static int msm8916_wcd_digital_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct msm8916_wcd_digital_priv *priv = snd_soc_component_get_drvdata(dai->component);
	unsigned int fs, mode, reg, i;
	bool capture = substream->stream == SNDRV_PCM_STREAM_CAPTURE;
	int ret;

	switch (params_rate(params)) {
	case 8000:
		fs = 0;
		break;
	case 16000:
		fs = 1;
		break;
	case 32000:
		fs = 2;
		break;
	case 48000:
		fs = 3;
		break;
	default:
		return -EINVAL;
	}
	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		mode = BIT(5);
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		mode = 0;
		break;
	default:
		return -EINVAL;
	}
	reg = capture ? (dai->id == 2 ? LPASS_CDC_CLK_TX2_I2S_CTL : LPASS_CDC_CLK_TX_I2S_CTL) :
		LPASS_CDC_CLK_RX_I2S_CTL;
	mutex_lock(&priv->stream_lock);
	if (priv->variant->sdm660 && capture && params_rate(params) != 48000) {
		ret = -EINVAL;
		goto out;
	}
	ret = regmap_update_bits(priv->regmap, reg, GENMASK(2, 0) | BIT(5), fs | mode);
	if (ret)
		goto out;
	if (priv->variant->sdm660) {
		if (!capture) {
			for (i = 0; i < 3; i++) {
				ret = regmap_update_bits(priv->regmap,
					LPASS_CDC_RX1_B5_CTL + i * 0x20,
					GENMASK(7, 4), fs << 5);
				if (ret)
					goto out;
			}
		}
	}
out:
	mutex_unlock(&priv->stream_lock);
	return ret;
}

static const struct snd_soc_dai_ops msm8916_wcd_digital_dai_ops = {
	.startup = msm8916_wcd_digital_startup,
	.shutdown = msm8916_wcd_digital_shutdown,
	.hw_params = msm8916_wcd_digital_hw_params,
};

#define WCD_DIGITAL_DAI_RX(channels) { \
	.name = "msm8916_wcd_digital_i2s_rx1", .id = 0, \
	.playback = { .stream_name = "AIF1 Playback", \
		.rates = MSM8916_WCD_DIGITAL_RATES, .formats = MSM8916_WCD_DIGITAL_FORMATS, \
		.channels_min = 1, .channels_max = channels }, \
	.ops = &msm8916_wcd_digital_dai_ops }
#define WCD_DIGITAL_DAI_TX(n, channels, fmts, rate_mask) { \
	.name = "msm8916_wcd_digital_i2s_tx" #n, .id = n, \
	.capture = { .stream_name = "AIF" #n " Capture", \
		.rates = rate_mask, .formats = fmts, \
		.channels_min = 1, .channels_max = channels }, \
	.ops = &msm8916_wcd_digital_dai_ops }

static struct snd_soc_dai_driver msm8916_wcd_digital_dai[] = {
	WCD_DIGITAL_DAI_RX(3),
	WCD_DIGITAL_DAI_TX(1, 4, MSM8916_WCD_DIGITAL_FORMATS, MSM8916_WCD_DIGITAL_RATES),
};

static struct snd_soc_dai_driver sdm660_wcd_digital_dai[] = {
	WCD_DIGITAL_DAI_RX(2),
	/* Keep the donor's 48 kHz decimator reset configuration; no guessed FS bits. */
	/* Stock INT3 MI2S TX, device 10. */
	WCD_DIGITAL_DAI_TX(1, 4, SNDRV_PCM_FMTBIT_S16_LE, SNDRV_PCM_RATE_48000),
	/* Stock INT2 MI2S TX, device 9: a separate serial interface. */
	WCD_DIGITAL_DAI_TX(2, 2, SNDRV_PCM_FMTBIT_S16_LE, SNDRV_PCM_RATE_48000),
};

static const struct snd_soc_component_driver msm8916_wcd_digital = {
	.probe = msm8916_wcd_digital_component_probe,
	.remove = msm8916_wcd_digital_component_remove,
	.set_sysclk = msm8916_wcd_digital_component_set_sysclk,
	.controls = msm8916_wcd_digital_snd_controls,
	.num_controls = ARRAY_SIZE(msm8916_wcd_digital_snd_controls),
	.dapm_widgets = msm8916_wcd_digital_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(msm8916_wcd_digital_dapm_widgets),
	.dapm_routes = msm8916_wcd_digital_audio_map,
	.num_dapm_routes = ARRAY_SIZE(msm8916_wcd_digital_audio_map),
	.idle_bias_on = 0,
	.use_pmdown_time = 1,
	.endianness = 1,
};

static unsigned int msm8916_wcd_digital_gate_mask(unsigned int reg)
{
	switch (reg) {
	case LPASS_CDC_CLK_DMIC_B1_CTL:
	case LPASS_CDC_CLK_DMIC_B2_CTL:
	case LPASS_CDC_CLK_MCLK_CTL:
		return BIT(0);
	case LPASS_CDC_CLK_RX_I2S_CTL:
	case LPASS_CDC_CLK_TX_I2S_CTL:
	case LPASS_CDC_CLK_TX2_I2S_CTL:
		return BIT(4);
	case LPASS_CDC_CLK_TX_CLK_EN_B1_CTL:
		return GENMASK(4, 0);
	case LPASS_CDC_CLK_OTHR_CTL:
		return BIT(2);
	case LPASS_CDC_CLK_RX_B1_CTL:
		return GENMASK(2, 0);
	case LPASS_CDC_CLK_PDM_CTL:
		return BIT(0);
	case LPASS_CDC_CLK_SD_CTL:
		return GENMASK(1, 0);
	default:
		return 0;
	}
}

static bool msm8916_wcd_digital_replayable_reg(unsigned int reg)
{
	/* Never replay reset strobes, debug registers, or indirect ports as state. */
	return reg != LPASS_CDC_CLK_RX_RESET_CTL &&
		reg != LPASS_CDC_CLK_TX_RESET_B1_CTL &&
		reg != LPASS_CDC_CLK_OTHR_RESET_B1_CTL &&
		!(reg >= LPASS_CDC_DEBUG_DESER1_CTL && reg <= LPASS_CDC_DEBUG_B3_CTL_CFG) &&
		reg != LPASS_CDC_IIR1_COEF_B1_CTL && reg != LPASS_CDC_IIR1_COEF_B2_CTL &&
		reg != LPASS_CDC_IIR2_COEF_B1_CTL && reg != LPASS_CDC_IIR2_COEF_B2_CTL;
}

static void msm8916_wcd_digital_replay(struct msm8916_wcd_digital_priv *priv)
{
	unsigned int i, byte, reg, mask;

	mutex_lock(&priv->state_lock);
	/* Restore only coefficient bytes actually programmed by this driver. */
	for (i = 0; i < IIR_MAX; i++) {
		for_each_set_bit(byte, priv->iir_valid[i], 128) {
			writel(byte, priv->base + LPASS_CDC_IIR1_COEF_B1_CTL + 64 * i);
			writel(priv->iir_data[i][byte],
			       priv->base + LPASS_CDC_IIR1_COEF_B2_CTL + 64 * i);
		}
	}
	for_each_set_bit(i, priv->state_valid, ARRAY_SIZE(priv->state)) {
		reg = i * 4;
		mask = msm8916_wcd_digital_gate_mask(reg);
		writel(priv->state[i] & ~mask, priv->base + reg);
	}
	/* Only a surviving DAPM owner (system sleep) may restore running gates. */
	if (priv->dapm_pm_ref) {
		for_each_set_bit(i, priv->state_valid, ARRAY_SIZE(priv->state)) {
			reg = i * 4;
			if (msm8916_wcd_digital_gate_mask(reg))
				writel(priv->state[i], priv->base + reg);
		}
	}
	mutex_unlock(&priv->state_lock);
}

static int msm8916_wcd_digital_runtime_resume(struct device *dev)
{
	struct msm8916_wcd_digital_priv *priv = dev_get_drvdata(dev);
	int ret;

	/* Q6 set_rate only stores the rate; prepare sends it to the DSP. */
	if (priv->variant->sdm660) {
		ret = clk_set_rate(priv->mclk, 9600000);
		if (ret)
			return ret;
	}
	if (priv->ahbclk) {
		ret = clk_prepare_enable(priv->ahbclk);
		if (ret)
			return ret;
	}
	ret = clk_prepare_enable(priv->mclk);
	if (ret)
		goto disable_ahb;
	if (priv->pinctrl) {
		ret = pinctrl_select_state(priv->pinctrl, priv->pins_active);
		if (ret)
			goto disable_mclk;
	}
	msm8916_wcd_digital_replay(priv);
	return 0;
disable_mclk:
	clk_disable_unprepare(priv->mclk);
disable_ahb:
	if (priv->ahbclk)
		clk_disable_unprepare(priv->ahbclk);
	return ret;
}

static int msm8916_wcd_digital_runtime_suspend(struct device *dev)
{
	struct msm8916_wcd_digital_priv *priv = dev_get_drvdata(dev);
	int ret;

	/* LPI pinctrl is MMIO too: sleep must precede removal of the real clock. */
	if (priv->pinctrl) {
		ret = pinctrl_select_state(priv->pinctrl, priv->pins_sleep);
		if (ret)
			return ret;
	}
	clk_disable_unprepare(priv->mclk);
	if (priv->ahbclk)
		clk_disable_unprepare(priv->ahbclk);
	return 0;
}

static const struct dev_pm_ops msm8916_wcd_digital_pm_ops = {
	RUNTIME_PM_OPS(msm8916_wcd_digital_runtime_suspend,
		       msm8916_wcd_digital_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static void msm8916_wcd_digital_pm_cleanup(void *data)
{
	struct device *dev = data;

	/* Registered before regmap/component: their users and debugfs are gone. */
	pm_runtime_disable(dev);
	if (!IS_ENABLED(CONFIG_PM) || !pm_runtime_status_suspended(dev)) {
		if (msm8916_wcd_digital_runtime_suspend(dev)) {
			struct msm8916_wcd_digital_priv *priv = dev_get_drvdata(dev);

			dev_warn(dev, "Failed to select sleep pins during removal\n");
			clk_disable_unprepare(priv->mclk);
			if (priv->ahbclk)
				clk_disable_unprepare(priv->ahbclk);
		}
	}
	pm_runtime_set_suspended(dev);
	pm_runtime_dont_use_autosuspend(dev);
}

static int msm8916_wcd_digital_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	struct msm8916_wcd_digital_priv *priv = context;
	int ret;

	if (reg % 4 || reg > priv->variant->max_register || reg + sizeof(u32) > priv->size)
		return -EINVAL;
	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret < 0)
		return ret;
	*val = readl(priv->base + reg);
	pm_runtime_put_autosuspend(priv->dev);
	return 0;
}

static int msm8916_wcd_digital_reg_write(void *context, unsigned int reg, unsigned int val)
{
	struct msm8916_wcd_digital_priv *priv = context;
	int ret;

	if (reg % 4 || reg > priv->variant->max_register || reg + sizeof(u32) > priv->size)
		return -EINVAL;
	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret < 0)
		return ret;
	mutex_lock(&priv->state_lock);
	writel(val, priv->base + reg);
	if (reg == LPASS_CDC_IIR1_COEF_B1_CTL || reg == LPASS_CDC_IIR2_COEF_B1_CTL) {
		priv->iir_addr[(reg - LPASS_CDC_IIR1_COEF_B1_CTL) / 64] = val & 0x7f;
	} else if (reg == LPASS_CDC_IIR1_COEF_B2_CTL ||
		   reg == LPASS_CDC_IIR2_COEF_B2_CTL) {
		unsigned int i = (reg - LPASS_CDC_IIR1_COEF_B2_CTL) / 64;
		unsigned int addr = priv->iir_addr[i];

		priv->iir_data[i][addr] = val;
		set_bit(addr, priv->iir_valid[i]);
		priv->iir_addr[i] = (addr + 1) & 0x7f;
	} else if (msm8916_wcd_digital_replayable_reg(reg)) {
		priv->state[reg / 4] = val;
		set_bit(reg / 4, priv->state_valid);
	}
	mutex_unlock(&priv->state_lock);
	pm_runtime_put_autosuspend(priv->dev);
	return 0;
}

static bool msm8916_wcd_digital_accessible_reg(struct device *dev, unsigned int reg)
{
	struct msm8916_wcd_digital_priv *priv = dev_get_drvdata(dev);

	if (reg % 4 || reg > priv->variant->max_register)
		return false;
	if (reg <= LPASS_CDC_CLK_SD_CTL ||
	    (reg >= 0x40 && reg <= 0xa4) ||
	    (reg >= 0xe0 && reg <= 0xf0) ||
	    (reg >= 0x100 && reg <= 0x12c) ||
	    (reg >= 0x140 && reg <= 0x16c) ||
	    (reg >= 0x180 && reg <= 0x1a0) ||
	    (reg >= 0x1a8 && reg <= 0x1c8) ||
	    (reg >= 0x280 && reg <= 0x294) ||
	    (reg >= 0x2a0 && reg <= 0x2b4))
		return true;
	return priv->variant->sdm660 &&
		(reg == LPASS_CDC_CLK_DMIC_B2_CTL || reg == LPASS_CDC_CLK_TX2_I2S_CTL ||
		 reg == LPASS_CDC_CONN_TX_B2_CTL || reg == LPASS_CDC_CONN_TX_B3_CTL ||
		 (reg >= 0x1e0 && reg <= 0x1f4) ||
		 (reg >= 0x2c0 && reg <= 0x2d4) || (reg >= 0x2e0 && reg <= 0x2f4));
}

static bool msm8916_wcd_digital_precious_reg(struct device *dev, unsigned int reg)
{
	/* Debugfs must not change the indirect coefficient address/data ports. */
	return reg == LPASS_CDC_IIR1_COEF_B1_CTL || reg == LPASS_CDC_IIR1_COEF_B2_CTL ||
		reg == LPASS_CDC_IIR2_COEF_B1_CTL || reg == LPASS_CDC_IIR2_COEF_B2_CTL;
}

static const struct regmap_config msm8916_codec_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.reg_read = msm8916_wcd_digital_reg_read,
	.reg_write = msm8916_wcd_digital_reg_write,
	.readable_reg = msm8916_wcd_digital_accessible_reg,
	.writeable_reg = msm8916_wcd_digital_accessible_reg,
	.precious_reg = msm8916_wcd_digital_precious_reg,
	/* No fabricated zero defaults: RMW must read the live hardware. */
	.cache_type = REGCACHE_NONE,
	/* Busless regmap uses its default mutex, never a spinlock around Q6 PM. */
	.can_sleep = true,
};

static int msm8916_wcd_digital_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct msm8916_wcd_digital_priv *priv;
	struct regmap_config config; /* Per-variant max_register. */
	struct resource *res;
	int ret, i;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->variant = of_device_get_match_data(dev);
	priv->dev = dev;
	mutex_init(&priv->stream_lock);
	mutex_init(&priv->iir_lock);
	mutex_init(&priv->state_lock);
	dev_set_drvdata(dev, priv);
	for (i = 0; i < ARRAY_SIZE(priv->dec); i++) {
		priv->dec[i].priv = priv;
		priv->dec[i].index = i;
		INIT_DELAYED_WORK(&priv->dec[i].unmute_work, msm8916_wcd_unmute_work);
		INIT_DELAYED_WORK(&priv->dec[i].hpf_work, msm8916_wcd_hpf_work);
	}
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < priv->variant->max_register + sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "Codec register resource too small\n");
	priv->size = resource_size(res);
	priv->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);
	if (!priv->variant->sdm660) {
		priv->ahbclk = devm_clk_get(dev, "ahbix-clk");
		if (IS_ERR(priv->ahbclk))
			return dev_err_probe(dev, PTR_ERR(priv->ahbclk),
					     "Failed to get AHB clock\n");
	}
	priv->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(priv->mclk))
		return dev_err_probe(dev, PTR_ERR(priv->mclk), "Failed to get MCLK\n");
	if (priv->variant->sdm660) {
		ret = clk_set_rate(priv->mclk, 9600000);
		if (ret)
			return ret;
	}
	if (of_find_property(dev->of_node, "pinctrl-names", NULL)) {
		priv->pinctrl = devm_pinctrl_get(dev);
		if (IS_ERR(priv->pinctrl))
			return dev_err_probe(dev, PTR_ERR(priv->pinctrl),
					     "Failed to get pinctrl\n");
		/* Private names also avoid ASoC selecting sleep outside clocked PM. */
		priv->pins_active = pinctrl_lookup_state(priv->pinctrl, "cdc-active");
		if (IS_ERR(priv->pins_active))
			return PTR_ERR(priv->pins_active);
		priv->pins_sleep = pinctrl_lookup_state(priv->pinctrl, "cdc-sleep");
		if (IS_ERR(priv->pins_sleep))
			return PTR_ERR(priv->pins_sleep);
	}
	ret = pm_runtime_set_suspended(dev);
	if (ret)
		return ret;
	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	if (!IS_ENABLED(CONFIG_PM)) {
		ret = msm8916_wcd_digital_runtime_resume(dev);
		if (ret)
			return ret;
	}
	ret = devm_add_action_or_reset(dev, msm8916_wcd_digital_pm_cleanup, dev);
	if (ret)
		return ret;
	config = msm8916_codec_regmap_config;
	config.max_register = priv->variant->max_register;
	priv->regmap = devm_regmap_init(dev, NULL, priv, &config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);
	return devm_snd_soc_register_component(dev, &msm8916_wcd_digital,
		priv->variant->sdm660 ? sdm660_wcd_digital_dai : msm8916_wcd_digital_dai,
		priv->variant->sdm660 ? ARRAY_SIZE(sdm660_wcd_digital_dai) :
				       ARRAY_SIZE(msm8916_wcd_digital_dai));
}

static const struct msm8916_wcd_digital_variant msm8916_variant = {
	.max_register = LPASS_CDC_TX2_DMIC_CTL,
};

static const struct msm8916_wcd_digital_variant sdm660_variant = {
	.sdm660 = true,
	.max_register = LPASS_CDC_TX4_DMIC_CTL,
};

static const struct of_device_id msm8916_wcd_digital_match_table[] = {
	{ .compatible = "qcom,sdm660-wcd-digital-codec", .data = &sdm660_variant },
	{ .compatible = "qcom,msm8916-wcd-digital-codec", .data = &msm8916_variant },
	{ }
};
MODULE_DEVICE_TABLE(of, msm8916_wcd_digital_match_table);

static struct platform_driver msm8916_wcd_digital_driver = {
	.driver = {
		.name = "msm8916-wcd-digital-codec",
		.of_match_table = msm8916_wcd_digital_match_table,
		.pm = pm_ptr(&msm8916_wcd_digital_pm_ops),
	},
	.probe = msm8916_wcd_digital_probe,
};
module_platform_driver(msm8916_wcd_digital_driver);

MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org>");
MODULE_DESCRIPTION("MSM8916/SDM660 WCD Digital Codec driver");
MODULE_LICENSE("GPL v2");
