/*
 * OPLUS_ARCH_EXTENDS
 * ak4376.c  --  audio driver for AK4376A and AK4377A
 *
 * Copyright (C) 2017 Asahi Kasei Microdevices Corporation
 *  Author                Date        Revision      DS ver.
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *  K.Tsubota           15/06/12	    1.0           00
 *  K.Tsubota           16/06/17	    1.1           00
 *  K.Tsubota           16/10/31	    1.2           01
 *  K.Tsubota           16/11/24	    1.3           01
 *  K.Tsubota           17/08/09	    1.4           01
 *  J.Wakasugi          18/05/30        2.0      AK4376A 00  // for AK4376A/AK4377A & 4.9.XX
 *                                               AK4377A 01
 * ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *  kernel version: 4.9
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <sound/initval.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/tlv.h>

#include <linux/regulator/consumer.h>

#include "ak4376.h"


#define AK4376_DRV_NAME "ak4376_codec"
// #define AK4376_DEBUG				//used at debug mode
// #define CONFIG_DEBUG_FS_CODEC		//used at debug mode

#define PLL_MCKI_MODE
// #define PLL_BICK_MODE

#ifdef AK4376_DEBUG
#define akdbgprt printk
#else
#define akdbgprt(format, arg...) \
    do {                         \
    } while (0)
#endif


/* AK4376 Codec Private Data */
struct ak4376_priv {
    struct mutex mutex;
    struct gpio_desc* priv_pdn_en; /* PDN GPIO descriptor; NULL = not controlled */
    int pdn1;                  // PDN control, 0:Off, 1:On, 2:No use(assume always On)
    int pdn2;                  // PDN control for kcontrol
    int fs1;
    int rclk;       // Master Clock
    int nBickFreq;  // 0:32fs, 1:48fs, 2:64fs
    unsigned int serial_mask;
    unsigned int serial_bits;
    int nPllMode;
    int nPllMCKI;  // 0:9.6MHz, 1:11.2896MHz, 2:12.288MHz, 3:19.2MHz
    int deviceID;  // 0x20:AK4376, 0x21:AK4376A, 0x22:AK4377A, 0x30:AK4377
    int lpmode;    // 0:High Performance, 1:Low power mode
    int xtalfreq;  // 0:12.288MHz, 1:11.2896MHz
    int nDACOn;
    struct i2c_client* i2c;
    struct regmap* regmap;
    struct regulator* ak4376_tvdd;
    struct regulator* ak4376_avdd;
};

static const struct reg_default ak4376a_patch[] = {
        {0x0B, 0x99}, /* 0x0B AK4376A_0B_LCH_OUTPUT_VOLUME */
        {0x26, 0x20}, /* 0x26  AK4376A_26_DAC32_DEBUG2		*/
        {0x2A, 0x07}, /* 0x2A  AK4376A_2A_LDO3_DEBUG1		*/
};

static const struct reg_default ak4377a_patch[] = {
        {0x0B, 0x99}, /* 0x0B  AK4377A_0B_LCH_OUTPUT_VOLUME */
        {0x25, 0x69}, /* 0x25  AK4377A_25_DAC32_DEBUG2		*/
        {0x26, 0x70}, /* 0x26  AK4377A_26_DAC32_DEBUG2		*/
        {0x2A, 0x07}, /* 0x2A  AK4377A_2A_LDO3_DEBUG1		*/
};

/* ak4376 register cache & default register settings */
static const struct reg_default ak4376_reg[] = {
        {0x0, 0x00},  /*	0x00	AK4376_00_POWER_MANAGEMENT1		*/
        {0x1, 0x00},  /*	0x01	AK4376_01_POWER_MANAGEMENT2		*/
        {0x2, 0x00},  /*	0x02	AK4376_02_POWER_MANAGEMENT3		*/
        {0x3, 0x00},  /*	0x03	AK4376_03_POWER_MANAGEMENT4		*/
        {0x4, 0x00},  /*	0x04	AK4376_04_OUTPUT_MODE_SETTING	*/
        {0x5, 0x00},  /*	0x05	AK4376_05_CLOCK_MODE_SELECT		*/
        {0x6, 0x00},  /*	0x06	AK4376_06_DIGITAL_FILTER_SELECT	*/
        {0x7, 0x00},  /*	0x07	AK4376_07_DAC_MONO_MIXING		*/
        {0x8, 0x00},  /*	0x08	AK4376_08_RESERVED				*/
        {0x9, 0x00},  /*	0x09	AK4376_09_RESERVED				*/
        {0xA, 0x00},  /*	0x0A	AK4376_0A_RESERVED				*/
        {0xB, 0x19},  /*	0x0B	AK4376_0B_LCH_OUTPUT_VOLUME		*/
        {0xC, 0x19},  /*	0x0C	AK4376_0C_RCH_OUTPUT_VOLUME		*/
        {0xD, 0x0B},  /*	0x0D	AK4376_0D_HP_VOLUME_CONTROL		*/
        {0xE, 0x00},  /*	0x0E	AK4376_0E_PLL_CLK_SOURCE_SELECT	*/
        {0xF, 0x00},  /*	0x0F	AK4376_0F_PLL_REF_CLK_DIVIDER1	*/
        {0x10, 0x00}, /*	0x10	AK4376_10_PLL_REF_CLK_DIVIDER2	*/
        {0x11, 0x00}, /*	0x11	AK4376_11_PLL_FB_CLK_DIVIDER1	*/
        {0x12, 0x00}, /*	0x12	AK4376_12_PLL_FB_CLK_DIVIDER2	*/
        {0x13, 0x00}, /*	0x13	AK4376_13_DAC_CLK_SOURCE		*/
        {0x14, 0x00}, /*	0x14	AK4376_14_DAC_CLK_DIVIDER		*/
        {0x15, 0x40}, /*	0x15	AK4376_15_AUDIO_IF_FORMAT		*/
        {0x16, 0x00}, /*	0x16	AK4376_16_DUMMY					*/
        {0x17, 0x00}, /*	0x17	AK4376_17_DUMMY					*/
        {0x18, 0x00}, /*	0x18	AK4376_18_DUMMY					*/
        {0x19, 0x00}, /*	0x19	AK4376_19_DUMMY					*/
        {0x1A, 0x00}, /*	0x1A	AK4376_1A_DUMMY					*/
        {0x1B, 0x00}, /*	0x1B	AK4376_1B_DUMMY					*/
        {0x1C, 0x00}, /*	0x1C	AK4376_1C_DUMMY					*/
        {0x1D, 0x00}, /*	0x1D	AK4376_1D_DUMMY					*/
        {0x1E, 0x00}, /*	0x1E	AK4376_1E_DUMMY					*/
        {0x1F, 0x00}, /*	0x1F	AK4376_1F_DUMMY					*/
        {0x20, 0x00}, /*	0x20	AK4376_20_DUMMY					*/
        {0x21, 0x00}, /*	0x21	AK4376_21_DUMMY					*/
        {0x22, 0x00}, /*	0x22	AK4376_22_DUMMY					*/
        {0x23, 0x00}, /*	0x23	AK4376_23_DUMMY					*/
        {0x24, 0x00}, /*	0x24	AK4376_24_MODE_CONTROL			*/
        {0x25, 0x6c}, /*	0x25                                      */
        {0x26, 0x20}, /*	0x26    AK4376_26_DAC_ADJUSTMENT_1        */
        {0x27, 0x00}, /*	0x27                                      */
        {0x28, 0x00}, /*	0x28                                      */
        {0x29, 0x00}, /*	0x29                                      */
        {0x2A, 0x07}, /*	0x2A    AK4376_2A_DAC_ADJUSTMENT_2        */
};

static int ak4376_reg_read(struct snd_soc_component* codec, unsigned int reg);
static int ak4376_serial_update(struct snd_soc_component* codec, unsigned int mask,
                                unsigned int value);
static bool ak4376_readable(struct device* dev, unsigned int reg);

static int ak4376_update_register(struct snd_soc_component* codec) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    const struct reg_default *patch;
    unsigned int count, i;
    int ret;

    if (ak4376->deviceID == -1) return 0;
    patch = ak4376->deviceID == 0x22 ? ak4377a_patch : ak4376a_patch;
    count = ak4376->deviceID == 0x22 ? ARRAY_SIZE(ak4377a_patch) : ARRAY_SIZE(ak4376a_patch);
    for (i = 0; i < count; i++) {
        ret = regmap_write(ak4376->regmap, patch[i].reg, patch[i].def);
        if (ret) return ret;
    }
    return 0;
}

/* GPIO control for PDN */
static int ak4376_pdn_control(struct snd_soc_component* codec, int pdn) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret = 0, err;

    lockdep_assert_held(&ak4376->mutex);

    if ((ak4376->pdn1 == 0) && (pdn == 1)) {
        if (ak4376->ak4376_tvdd) {
            ret = regulator_enable(ak4376->ak4376_tvdd);
            if (ret) {
                pr_err("%s: enable tvdd failed, ret=%d\n", __func__, ret);
                return ret;
            }
        }
        if (ak4376->ak4376_avdd) {
            ret = regulator_enable(ak4376->ak4376_avdd);
            if (ret) {
                pr_err("%s: enable avdd failed, ret=%d\n", __func__, ret);
                if (ak4376->ak4376_tvdd) regulator_disable(ak4376->ak4376_tvdd);
                return ret;
            }
        }
        if (ak4376->priv_pdn_en) {
            ret = gpiod_direction_output(ak4376->priv_pdn_en, 1);
            pr_info("%s: Turn on priv_pdn_en, ret=%d \n", __func__, ret);
            if (ret < 0)
                goto power_error;
        }
        ak4376->pdn1 = 1;
        ak4376->pdn2 = 1;
        udelay(800);

        regcache_cache_only(ak4376->regmap, false);
        ret = regcache_sync(ak4376->regmap);
        if (ret < 0)
            goto power_error;
        ret = ak4376_update_register(codec);
        if (ret < 0)
            goto power_error;
        /* The volatile serial format register is lost across PDN. */
        if (ak4376->serial_mask) {
            ret = regmap_update_bits(ak4376->regmap, AK4376_15_AUDIO_IF_FORMAT,
                                     ak4376->serial_mask, ak4376->serial_bits);
            if (ret < 0)
                goto power_error;
        }

    } else if ((ak4376->pdn1 == 1) && (pdn == 0)) {
        if (ak4376->priv_pdn_en) {
            ret = gpiod_direction_output(ak4376->priv_pdn_en, 0);
            if (ret < 0)
                return ret;
        }
        ak4376->pdn1 = 0;
        ak4376->pdn2 = 0;
        udelay(1);

        regcache_cache_only(ak4376->regmap, true);
        regcache_mark_dirty(ak4376->regmap);
        if (ak4376->ak4376_avdd) {
            err = regulator_disable(ak4376->ak4376_avdd);
            if (!ret) ret = err;
        }
        if (ak4376->ak4376_tvdd) {
            err = regulator_disable(ak4376->ak4376_tvdd);
            if (!ret) ret = err;
        }
    }

    return ret;

power_error:
    if (ak4376->priv_pdn_en)
        gpiod_direction_output(ak4376->priv_pdn_en, 0);
    ak4376->pdn1 = 0;
    ak4376->pdn2 = 0;
    regcache_cache_only(ak4376->regmap, true);
    regcache_mark_dirty(ak4376->regmap);
    if (ak4376->ak4376_avdd) regulator_disable(ak4376->ak4376_avdd);
    if (ak4376->ak4376_tvdd) regulator_disable(ak4376->ak4376_tvdd);
    return ret;
}

#ifdef CONFIG_DEBUG_FS_CODEC
static struct mutex io_lock;
static struct snd_soc_component* ak4376_codec;

static ssize_t reg_data_show(struct device* dev, struct device_attribute* attr, char* buf) {
    int ret, i, fpt;
#ifdef DAC_DEBUG
    int rx[30];
#else
    int rx[22];
#endif

    mutex_lock(&io_lock);
    for (i = 0; i < AK4376_16_DUMMY; i++) {
        ret = ak4376_reg_read(ak4376_codec, i);
        if (ret < 0) {
            pr_err("%s: read register error.\n", __func__);
            break;
        } else {
            rx[i] = ret;
        }
    }

    rx[22] = ak4376_reg_read(ak4376_codec, AK4376_24_MODE_CONTROL);
    mutex_unlock(&io_lock);

    if (i == 22) {
        ret = 0;
        fpt = 0;
        for (i = 0; i < AK4376_16_DUMMY; i++, fpt += 6) {
            ret += sprintf(buf + fpt, "%02x,%02x\n", i, rx[i]);
        }

        ret += sprintf(buf + i * 6, "24,%02x\n", rx[22]);

        return ret;
    } else {
        return sprintf(buf, "read error");
    }
}

static ssize_t reg_data_store(struct device* dev, struct device_attribute* attr, const char* buf,
                              size_t count) {
    char* ptr_data = (char*)buf;
    char* p;
    int i, ret, pt_count = 0;
    u16 val[20];
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(ak4376_codec);

    while ((p = strsep(&ptr_data, ","))) {
        if (!*p) break;

        if (pt_count >= 20) break;

        val[pt_count] = simple_strtoul(p, NULL, 16);

        pt_count++;
    }

    if (pt_count % 2)
        return -EINVAL;
    guard(mutex)(&io_lock);
    guard(mutex)(&ak4376->mutex);
    for (i = 0; i < pt_count; i += 2) {
        if (val[i] == AK4376_15_AUDIO_IF_FORMAT)
            ret = ak4376_serial_update(ak4376_codec, 0x1f, val[i + 1]);
        else
            ret = snd_soc_component_write(ak4376_codec, val[i], val[i + 1]);
        if (ret < 0)
            return ret;
        pr_debug("%s: write add=%d, val=%d.\n", __func__, val[i], val[i + 1]);
    }

    return count;
}

static DEVICE_ATTR(reg_data, 0666, reg_data_show, reg_data_store);

#endif

/* Output Digital volume control:
 * from -12.5 to 3 dB in 0.5 dB steps (mute instead of -12.5 dB) */
static DECLARE_TLV_DB_SCALE(ovl_tlv, -1250, 50, 0);
static DECLARE_TLV_DB_SCALE(ovr_tlv, -1250, 50, 0);

/* HP-Amp Analog volume control:
 * from -22 to 6 dB in 2 dB steps (mute instead of -42 dB) */
static DECLARE_TLV_DB_SCALE(hpg_tlv, -2200, 200, 0);

static const char* ak4376_ovolcn_select_texts[] = {"Dependent", "Independent"};
static const char* ak4376_mdacl_select_texts[] = {"x1", "x1/2"};
static const char* ak4376_mdacr_select_texts[] = {"x1", "x1/2"};
static const char* ak4376_invl_select_texts[] = {"Normal", "Inverting"};
static const char* ak4376_invr_select_texts[] = {"Normal", "Inverting"};
static const char* ak4376_cpmod_select_texts[] = {"Automatic Switching", "+-VDD Operation",
                                                  "+-1/2VDD Operation"};
static const char* ak4376_hphl_select_texts[] = {"9ohm", "Hi-Z"};
static const char* ak4376_hphr_select_texts[] = {"9ohm", "Hi-Z"};
static const char* ak4376_dacfil_select_texts[] = {"Sharp Roll-Off", "Slow Roll-Off",
                                                   "Short Delay Sharp Roll-Off",
                                                   "Short Delay Slow Roll-Off"};
static const char* ak4376_bcko_select_texts[] = {"64fs", "32fs"};
static const char* ak4376_dfthr_select_texts[] = {"Digital Filter", "Bypass"};
static const char* ak4376_ngate_select_texts[] = {"On", "Off"};
static const char* ak4376_ngatet_select_texts[] = {"Short", "Long"};

static const struct soc_enum ak4376_bcko_enum =
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ak4376_bcko_select_texts), ak4376_bcko_select_texts);

static const struct soc_enum ak4376_dac_enum[] = {
        SOC_ENUM_SINGLE(AK4376_0B_LCH_OUTPUT_VOLUME, 7, ARRAY_SIZE(ak4376_ovolcn_select_texts),
                        ak4376_ovolcn_select_texts),
        SOC_ENUM_SINGLE(AK4376_07_DAC_MONO_MIXING, 2, ARRAY_SIZE(ak4376_mdacl_select_texts),
                        ak4376_mdacl_select_texts),
        SOC_ENUM_SINGLE(AK4376_07_DAC_MONO_MIXING, 6, ARRAY_SIZE(ak4376_mdacr_select_texts),
                        ak4376_mdacr_select_texts),
        SOC_ENUM_SINGLE(AK4376_07_DAC_MONO_MIXING, 3, ARRAY_SIZE(ak4376_invl_select_texts),
                        ak4376_invl_select_texts),
        SOC_ENUM_SINGLE(AK4376_07_DAC_MONO_MIXING, 7, ARRAY_SIZE(ak4376_invr_select_texts),
                        ak4376_invr_select_texts),
        SOC_ENUM_SINGLE(AK4376_03_POWER_MANAGEMENT4, 2, ARRAY_SIZE(ak4376_cpmod_select_texts),
                        ak4376_cpmod_select_texts),
        SOC_ENUM_SINGLE(AK4376_04_OUTPUT_MODE_SETTING, 0, ARRAY_SIZE(ak4376_hphl_select_texts),
                        ak4376_hphl_select_texts),
        SOC_ENUM_SINGLE(AK4376_04_OUTPUT_MODE_SETTING, 1, ARRAY_SIZE(ak4376_hphr_select_texts),
                        ak4376_hphr_select_texts),
        SOC_ENUM_SINGLE(AK4376_06_DIGITAL_FILTER_SELECT, 6, ARRAY_SIZE(ak4376_dacfil_select_texts),
                        ak4376_dacfil_select_texts),
        SOC_ENUM_SINGLE(AK4376_15_AUDIO_IF_FORMAT, 3, ARRAY_SIZE(ak4376_bcko_select_texts),
                        ak4376_bcko_select_texts),
        SOC_ENUM_SINGLE(AK4376_06_DIGITAL_FILTER_SELECT, 3, ARRAY_SIZE(ak4376_dfthr_select_texts),
                        ak4376_dfthr_select_texts),
        SOC_ENUM_SINGLE(AK4376_06_DIGITAL_FILTER_SELECT, 0, ARRAY_SIZE(ak4376_ngate_select_texts),
                        ak4376_ngate_select_texts),
        SOC_ENUM_SINGLE(AK4376_06_DIGITAL_FILTER_SELECT, 1, ARRAY_SIZE(ak4376_ngatet_select_texts),
                        ak4376_ngatet_select_texts),
};

static const char* bickfreq_on_select[] = {"32fs", "48fs", "64fs"};
static const char* pllmcki_on_select[] = {"9.6MHz", "11.2896MHz", "12.288MHz", "19.2MHz"};
static const char* lpmode_on_select[] = {"High Performance", "Low Power"};
static const char* xtalfreq_on_select[] = {"12.288MHz", "11.2896MHz"};
static const char* pdn_on_select[] = {"Off", "On"};
static const char* pllmode_on_select[] = {"PLL_OFF", "PLL_BICK_MODE", "PLL_MCKI_MODE", "XTAL_MODE"};

static const struct soc_enum ak4376_bitset_enum[] = {
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(bickfreq_on_select), bickfreq_on_select),
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(pllmcki_on_select), pllmcki_on_select),
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(lpmode_on_select), lpmode_on_select),
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(xtalfreq_on_select), xtalfreq_on_select),
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(pdn_on_select), pdn_on_select),
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(pllmode_on_select), pllmode_on_select),
};

static int get_bcko(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int value;

    guard(mutex)(&ak4376->mutex);
    if (ak4376->serial_mask & 0x08) {
        value = ak4376->serial_bits;
    } else if (ak4376->pdn1) {
        value = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
        if (value < 0)
            return value;
    } else {
        value = 0; /* BCKO reset default, before the first configuration. */
    }
    ucontrol->value.enumerated.item[0] = !!(value & 0x08);
    return 0;
}

static int set_bcko(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    unsigned int item = ucontrol->value.enumerated.item[0];
    int old, ret;

    if (item >= ARRAY_SIZE(ak4376_bcko_select_texts))
        return -EINVAL;
    guard(mutex)(&ak4376->mutex);
    old = ak4376->serial_bits;
    if (!(ak4376->serial_mask & 0x08) && ak4376->pdn1) {
        old = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
        if (old < 0)
            return old;
    }
    ret = ak4376_serial_update(codec, 0x08, item << 3);
    return ret < 0 ? ret : !!((old ^ (item << 3)) & 0x08);
}

static int get_bickfs(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    ucontrol->value.enumerated.item[0] = ak4376->nBickFreq;

    return 0;
}

static int ak4376_set_bickfs(struct snd_soc_component* codec) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    unsigned int width = ak4376->nBickFreq == 0 ? 1 : ak4376->nBickFreq == 1 ? 0 : 2;

    return ak4376_serial_update(codec, 0x03, width);
}

static int set_bickfs(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    unsigned int old = ak4376->nBickFreq;
    int ret;

    if (ucontrol->value.enumerated.item[0] >= ARRAY_SIZE(bickfreq_on_select))
        return -EINVAL;
    ak4376->nBickFreq = ucontrol->value.enumerated.item[0];
    ret = ak4376_set_bickfs(codec);
    if (ret < 0)
        ak4376->nBickFreq = old;

    return ret;
}

static int get_pllmcki(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    ucontrol->value.enumerated.item[0] = ak4376->nPllMCKI;

    return 0;
}

static int set_pllmcki(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (ucontrol->value.enumerated.item[0] >= ARRAY_SIZE(pllmcki_on_select))
        return -EINVAL;
    ak4376->nPllMCKI = ucontrol->value.enumerated.item[0];

    return 0;
}

static int get_lpmode(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    ucontrol->value.enumerated.item[0] = ak4376->lpmode;

    return 0;
}

static int ak4376_set_lpmode(struct snd_soc_component* codec) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    if (ak4376->lpmode == 0) {  // High Performance Mode
        ret = snd_soc_component_update_bits(codec, AK4376_02_POWER_MANAGEMENT3, 0x10,
                            0x00);
        if (ret < 0) return ret;  // LPMODE=0(High Performance Mode)
        if (ak4376->fs1 <= 12000) {
            ret = snd_soc_component_update_bits(codec, AK4376_24_MODE_CONTROL, 0x40, 0x40);
            if (ret < 0) return ret;  // DSMLP=1
        } else {
            ret = snd_soc_component_update_bits(codec, AK4376_24_MODE_CONTROL, 0x40, 0x00);
            if (ret < 0) return ret;  // DSMLP=0
        }
    } else {  // Low Power Mode
        ret = snd_soc_component_update_bits(codec, AK4376_02_POWER_MANAGEMENT3, 0x10,
                            0x10);
        if (ret < 0) return ret;                                       // LPMODE=1(Low Power Mode)
        ret = snd_soc_component_update_bits(codec, AK4376_24_MODE_CONTROL, 0x40, 0x40);
        if (ret < 0) return ret;  // DSMLP=1
    }

    return 0;
}

static int set_lpmode(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    unsigned int old = ak4376->lpmode;
    int ret;

    if (ucontrol->value.enumerated.item[0] >= ARRAY_SIZE(lpmode_on_select))
        return -EINVAL;
    ak4376->lpmode = ucontrol->value.enumerated.item[0];
    ret = ak4376_set_lpmode(codec);
    if (ret < 0)
        ak4376->lpmode = old;

    return ret;
}

static int get_xtalfreq(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    ucontrol->value.enumerated.item[0] = ak4376->xtalfreq;

    return 0;
}

static int set_xtalfreq(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (ucontrol->value.enumerated.item[0] >= ARRAY_SIZE(xtalfreq_on_select))
        return -EINVAL;
    ak4376->xtalfreq = ucontrol->value.enumerated.item[0];

    return 0;
}

static int get_pdn(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    pr_info("%s ak4376->pdn2=%d\n", __func__, ak4376->pdn2);

    ucontrol->value.enumerated.item[0] = ak4376->pdn2;

    return 0;
}

static int set_pdn(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    int pdn = ucontrol->value.enumerated.item[0];
    int ret;

    if (pdn > 1)
        return -EINVAL;
    ret = ak4376_pdn_control(codec, pdn);
    if (!ret)
        ak4376->pdn2 = pdn;

    return ret;
}

static char const* ftm_hp_rev_text[] = {"NG", "OK"};
static const struct soc_enum ftm_hp_rev_enum = SOC_ENUM_SINGLE_EXT(2, ftm_hp_rev_text);
static int ftm_hp_rev_get(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int retries = 50, devID, chipID, ret = 0, off_ret;
    bool powered_here = false;
    unsigned int deviceID;

    guard(mutex)(&ak4376->mutex);
    if (ak4376->pdn1 == 0) {
        ret = ak4376_pdn_control(codec, 1);
        if (ret < 0)
            return ret;
        powered_here = true;
        mdelay(10);
    }

    do {
        devID = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
        if (devID < 0) {
            ret = devID;
            goto out;
        }
        devID = (devID & 0xE0) >> 1;
        if (devID & 0x30)
            break;
        if (retries-- == 0) {
            ret = -EIO;
            goto out;
        }
        msleep(5);
    } while (1);

    chipID = 0;
    if (devID == 0x20) {
        chipID = ak4376_reg_read(codec, AK4376_21_CHIPID);
        if (chipID < 0) {
            ret = chipID;
            goto out;
        }
        chipID &= 0x07;
    }
    deviceID = devID + chipID;
    ucontrol->value.integer.value[0] =
        deviceID == 0x10 || deviceID == 0x20 || deviceID == 0x21 ||
        deviceID == 0x22 || deviceID == 0x30;
out:
    if (powered_here) {
        off_ret = ak4376_pdn_control(codec, 0);
        if (!ret)
            ret = off_ret;
    }
    return ret;
}

static int ftm_hp_rev_put(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    return 0;
}

static int get_pllmode(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    ucontrol->value.enumerated.item[0] = ak4376->nPllMode;

    return 0;
}

static int set_pllmode(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (ucontrol->value.enumerated.item[0] >= ARRAY_SIZE(pllmode_on_select))
        return -EINVAL;
    ak4376->nPllMode = ucontrol->value.enumerated.item[0];

    akdbgprt("\t[AK4376] %s(%d) nPllMode=%d\n", __FUNCTION__, __LINE__, ak4376->nPllMode);

    return 0;
}

#ifdef AK4376_DEBUG
static const char* test_reg_select[] = {
        "read AK4376 Reg 00:24",
};

static const struct soc_enum ak4376_enum[] = {
        SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(test_reg_select), test_reg_select),
};

static int nTestRegNo = 0;

static int get_test_reg(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    /* Get the current output routing */
    ucontrol->value.enumerated.item[0] = nTestRegNo;

    return 0;
}

static int set_test_reg(struct snd_kcontrol* kcontrol, struct snd_ctl_elem_value* ucontrol) {
    struct snd_soc_component* codec = snd_kcontrol_chip(kcontrol);
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    u32 currMode = ucontrol->value.enumerated.item[0];
    int i, value;
    int regs, rege;

    nTestRegNo = currMode;

    regs = 0x00;
    rege = 0x24;

    for (i = regs; i <= rege; i++) {
        if (ak4376_readable(NULL, i)) {
            value = snd_soc_component_read(codec, i);
            printk("***AK4376 Addr,Reg=(%x, %x)\n", i, value);
        }
    }

    if (ak4376->deviceID == 0x22) {
        i = 0x25;
        value = ak4376_reg_read(codec, i);
        printk("***AK4376 Addr,Reg=(%x, %x)\n", i, value);
    }
    i = 0x26;
    value = ak4376_reg_read(codec, i);
    printk("***AK4376 Addr,Reg=(%x, %x)\n", i, value);
    i = 0x2A;
    value = ak4376_reg_read(codec, i);
    printk("***AK4376 Addr,Reg=(%x, %x)\n", i, value);

    return 0;
}
#endif

static const struct snd_kcontrol_new ak4376_snd_controls[] = {
        SOC_SINGLE_TLV("AK4376 Digital Output VolumeL", AK4376_0B_LCH_OUTPUT_VOLUME, 0, 0x1F, 0,
                       ovl_tlv),
        SOC_SINGLE_TLV("AK4376 Digital Output VolumeR", AK4376_0C_RCH_OUTPUT_VOLUME, 0, 0x1F, 0,
                       ovr_tlv),
        SOC_SINGLE_TLV("AK4376 HP-Amp Analog Volume", AK4376_0D_HP_VOLUME_CONTROL, 0, 0x0F, 0,
                       hpg_tlv),

        SOC_ENUM("AK4376 Digital Volume Control", ak4376_dac_enum[0]),
        SOC_ENUM("AK4376 DACL Signal Level", ak4376_dac_enum[1]),
        SOC_ENUM("AK4376 DACR Signal Level", ak4376_dac_enum[2]),
        SOC_ENUM("AK4376 DACL Signal Invert", ak4376_dac_enum[3]),
        SOC_ENUM("AK4376 DACR Signal Invert", ak4376_dac_enum[4]),
        SOC_ENUM("AK4376 Charge Pump Mode", ak4376_dac_enum[5]),
        SOC_ENUM("AK4376 HPL Power-down Resistor", ak4376_dac_enum[6]),
        SOC_ENUM("AK4376 HPR Power-down Resistor", ak4376_dac_enum[7]),
        SOC_ENUM("AK4376 DAC Digital Filter Mode", ak4376_dac_enum[8]),
        SOC_ENUM_EXT("AK4376 BICK Output Frequency", ak4376_bcko_enum, get_bcko, set_bcko),
        SOC_ENUM("AK4376 Digital Filter Mode", ak4376_dac_enum[10]),
        SOC_ENUM("AK4376 Noise Gate", ak4376_dac_enum[11]),
        SOC_ENUM("AK4376 Noise Gate Time", ak4376_dac_enum[12]),

        SOC_ENUM_EXT("AK4376 BICK Frequency Select", ak4376_bitset_enum[0], get_bickfs, set_bickfs),
        SOC_ENUM_EXT("AK4376 PLL MCKI Frequency", ak4376_bitset_enum[1], get_pllmcki, set_pllmcki),
        SOC_ENUM_EXT("AK4376 Low Power Mode", ak4376_bitset_enum[2], get_lpmode, set_lpmode),
        SOC_ENUM_EXT("AK4376 Xtal Frequency", ak4376_bitset_enum[3], get_xtalfreq, set_xtalfreq),
        SOC_ENUM_EXT("AK4376 PDN Control", ak4376_bitset_enum[4], get_pdn, set_pdn),
        SOC_ENUM_EXT("AK4376 PLL Mode", ak4376_bitset_enum[5], get_pllmode, set_pllmode),

#ifdef AK4376_DEBUG
        SOC_ENUM_EXT("Reg Read", ak4376_enum[0], get_test_reg, set_test_reg),
#endif

        SOC_ENUM_EXT("HP_Pa Revision", ftm_hp_rev_enum, ftm_hp_rev_get, ftm_hp_rev_put),
};

/* DAC control */
static int ak4376_dac_event2(struct snd_soc_component* codec, int event) {
    int MSmode;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    MSmode = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
    if (MSmode < 0) return MSmode;
    pr_info("%s event = %d, MSmode = 0x%x, nPllMode=%d \n", __func__, event, MSmode,
            ak4376->nPllMode);

    switch (event) {
        case SND_SOC_DAPM_PRE_PMU: /* before widget power up */
            ak4376->nDACOn = 1;
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x01, 0x01);
            if (ret < 0) return ret;  // PMCP1=1
            mdelay(6);                                                            // wait 6ms
            udelay(500);                                                          // wait 0.5ms
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x30, 0x30);
            if (ret < 0) return ret;  // PMLDO1P/N=1
            mdelay(1);                                                            // wait 1ms
            break;
        case SND_SOC_DAPM_POST_PMU: /* after widget power up */
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x02, 0x02);
            if (ret < 0) return ret;  // PMCP2=1
            mdelay(4);                                                            // wait 4ms
            udelay(500);                                                          // wait 0.5ms
            break;
        case SND_SOC_DAPM_PRE_PMD: /* before widget power down */
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x02, 0x00);
            if (ret < 0) return ret;  // PMCP2=0
            break;
        case SND_SOC_DAPM_POST_PMD: /* after widget power down */
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x30, 0x00);
            if (ret < 0) return ret;  // PMLDO1P/N=0
            ret = snd_soc_component_update_bits(codec, AK4376_01_POWER_MANAGEMENT2, 0x01, 0x00);
            if (ret < 0) return ret;  // PMCP1=0

            if (ak4376->nPllMode == 0) {
                if (MSmode & 0x10) {  // Master mode
                    ret = ak4376_serial_update(codec, 0x10, 0x00);
                    if (ret < 0) return ret;  // MS bit =
                                                                                        // 0
                }
            }

            ak4376->nDACOn = 0;

            break;
    }

    return 0;
}

static int ak4376_dac_event(struct snd_soc_dapm_widget* w, struct snd_kcontrol* kcontrol,
                            int event)  // CONFIG_LINF
{
    struct snd_soc_component* codec = snd_soc_dapm_to_component(w->dapm);

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (!ak4376->pdn1) return -EHOSTDOWN;
    return ak4376_dac_event2(codec, event);
}

/* PLL control */
static int ak4376_pll_event2(struct snd_soc_component* codec, int event) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;
    pr_info("ak4376_pll_event2 event = %d\n", event);

    switch (event) {
        case SND_SOC_DAPM_PRE_PMU:                                     /* before widget power up */
        case SND_SOC_DAPM_POST_PMU:                                    /* after widget power up */
            if ((ak4376->nPllMode == 1) || (ak4376->nPllMode == 2)) {  // 3.18
                ret = snd_soc_component_update_bits(codec, AK4376_00_POWER_MANAGEMENT1, 0x01, 0x01);
                if (ret < 0) return ret;  // PMPLL=1
            } else if (ak4376->nPllMode == 3) {                                       // 3.18
                ret = snd_soc_component_update_bits(codec, AK4376_00_POWER_MANAGEMENT1, 0x10, 0x10);
                if (ret < 0) return ret;  // PMOSC=1
            }
            break;
        case SND_SOC_DAPM_PRE_PMD:  /* before widget power down */
        case SND_SOC_DAPM_POST_PMD: /* after widget power down */
            if ((ak4376->nPllMode == 1) || (ak4376->nPllMode == 2)) {                 // 3.18
                ret = snd_soc_component_update_bits(codec, AK4376_00_POWER_MANAGEMENT1, 0x01, 0x00);
                if (ret < 0) return ret;  // PMPLL=0
            } else if (ak4376->nPllMode == 3) {
                ret = snd_soc_component_update_bits(codec, AK4376_00_POWER_MANAGEMENT1, 0x10, 0x00);
                if (ret < 0) return ret;  // PMOSC=0
            }
            break;
    }

    return 0;
}

static int ak4376_pll_event(struct snd_soc_dapm_widget* w, struct snd_kcontrol* kcontrol,
                            int event)  // CONFIG_LINF
{
    struct snd_soc_component* codec = snd_soc_dapm_to_component(w->dapm);

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (!ak4376->pdn1) return -EHOSTDOWN;
    return ak4376_pll_event2(codec, event);
}

/* HPL Mixer */
static const struct snd_kcontrol_new ak4376_hpl_mixer_controls[] = {
        SOC_DAPM_SINGLE("LDACL", AK4376_07_DAC_MONO_MIXING, 0, 1, 0),
        SOC_DAPM_SINGLE("RDACL", AK4376_07_DAC_MONO_MIXING, 1, 1, 0),
};

/* HPR Mixer */
static const struct snd_kcontrol_new ak4376_hpr_mixer_controls[] = {
        SOC_DAPM_SINGLE("LDACR", AK4376_07_DAC_MONO_MIXING, 4, 1, 0),
        SOC_DAPM_SINGLE("RDACR", AK4376_07_DAC_MONO_MIXING, 5, 1, 0),
};

/* ak4376 dapm widgets */
static const struct snd_soc_dapm_widget ak4376_dapm_widgets[] = {
        // DAC
        SND_SOC_DAPM_DAC_E("AK4376 DAC", "NULL", AK4376_02_POWER_MANAGEMENT3, 0, 0,
                           ak4376_dac_event,
                           (SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_PRE_PMU |
                            SND_SOC_DAPM_POST_PMD)),

        // PLL, OSC
        SND_SOC_DAPM_SUPPLY_S("AK4376 PLL", 0, SND_SOC_NOPM, 0, 0, ak4376_pll_event,
                              (SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD | SND_SOC_DAPM_PRE_PMU |
                               SND_SOC_DAPM_POST_PMD)),

        SND_SOC_DAPM_AIF_IN("AK4376 SDTI", "Playback", 0, SND_SOC_NOPM, 0, 0),

        // Analog Output
        SND_SOC_DAPM_OUTPUT("AK4376 HPL"),
        SND_SOC_DAPM_OUTPUT("AK4376 HPR"),

        SND_SOC_DAPM_MIXER("AK4376 HPR Mixer", AK4376_03_POWER_MANAGEMENT4, 1, 0,
                           &ak4376_hpr_mixer_controls[0], ARRAY_SIZE(ak4376_hpr_mixer_controls)),

        SND_SOC_DAPM_MIXER("AK4376 HPL Mixer", AK4376_03_POWER_MANAGEMENT4, 0, 0,
                           &ak4376_hpl_mixer_controls[0], ARRAY_SIZE(ak4376_hpl_mixer_controls)),

};

static const struct snd_soc_dapm_route ak4376_intercon[] = {
        {"AK4376 DAC", NULL, "AK4376 PLL"},          {"AK4376 DAC", NULL, "AK4376 SDTI"},

        {"AK4376 HPL Mixer", "LDACL", "AK4376 DAC"}, {"AK4376 HPL Mixer", "RDACL", "AK4376 DAC"},
        {"AK4376 HPR Mixer", "LDACR", "AK4376 DAC"}, {"AK4376 HPR Mixer", "RDACR", "AK4376 DAC"},

        {"AK4376 HPL", NULL, "AK4376 HPL Mixer"},    {"AK4376 HPR", NULL, "AK4376 HPR Mixer"},
};

static int ak4376_set_mcki(struct snd_soc_component* codec, int fs, int rclk) {
    int mode;
    int mode2;
    int mcki_rate;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    akdbgprt("\t[AK4376] %s fs=%d rclk=%d\n", __FUNCTION__, fs, rclk);

    if ((fs != 0) && (rclk != 0)) {
        if (rclk > 28800000) return -EINVAL;

        if (ak4376->nPllMode == 0) {  // PLL_OFF
            mcki_rate = rclk / fs;
        } else {                          // XTAL_MODE
            if (ak4376->xtalfreq == 0) {  // 12.288MHz
                mcki_rate = 12288000 / fs;
            } else {  // 11.2896MHz
                mcki_rate = 11289600 / fs;
            }
        }

        mode = ak4376_reg_read(codec, AK4376_05_CLOCK_MODE_SELECT);
        if (mode < 0) return mode;
        mode &= ~AK4376_CM;

        if (ak4376->lpmode == 0) {  // High Performance Mode
            switch (mcki_rate) {
                case 32:
                    mode |= AK4376_CM_0;
                    break;
                case 64:
                    mode |= AK4376_CM_1;
                    break;
                case 128:
                    mode |= AK4376_CM_3;
                    break;
                case 256:
                    mode |= AK4376_CM_0;
                    mode2 = ak4376_reg_read(codec, AK4376_24_MODE_CONTROL);
                    if (mode2 < 0) return mode2;
                    if (fs <= 12000) {
                        mode2 |= 0x40;  // DSMLP=1
                        ret = snd_soc_component_write(codec, AK4376_24_MODE_CONTROL, mode2);
                        if (ret < 0) return ret;
                    } else {
                        mode2 &= ~0x40;  // DSMLP=0
                        ret = snd_soc_component_write(codec, AK4376_24_MODE_CONTROL, mode2);
                        if (ret < 0) return ret;
                    }
                    break;
                case 512:
                    mode |= AK4376_CM_1;
                    break;
                case 1024:
                    mode |= AK4376_CM_2;
                    break;
                default:
                    return -EINVAL;
            }
        } else {  // Low Power Mode (LPMODE == DSMLP == 1)
            switch (mcki_rate) {
                case 32:
                    mode |= AK4376_CM_0;
                    break;
                case 64:
                    mode |= AK4376_CM_1;
                    break;
                case 128:
                    mode |= AK4376_CM_3;
                    break;
                case 256:
                    mode |= AK4376_CM_0;
                    break;
                case 512:
                    mode |= AK4376_CM_1;
                    break;
                case 1024:
                    mode |= AK4376_CM_2;
                    break;
                default:
                    return -EINVAL;
            }
        }

        ret = snd_soc_component_write(codec, AK4376_05_CLOCK_MODE_SELECT, mode);

        if (ret < 0) return ret;
    }

    return 0;
}

static int ak4376_set_pllblock(struct snd_soc_component* codec, int fs) {
    int mode;
    int nMClk, nPLLClk, nRefClk;
    int PLDbit, PLMbit, MDIVbit;
    int PLLMCKI;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    mode = ak4376_reg_read(codec, AK4376_05_CLOCK_MODE_SELECT);
    if (mode < 0) return mode;
    mode &= ~AK4376_CM;

    if (fs <= 24000) {
        mode |= AK4376_CM_1;
        nMClk = 512 * fs;
    } else if (fs <= 96000) {
        mode |= AK4376_CM_0;
        nMClk = 256 * fs;
    } else if (fs <= 192000) {
        mode |= AK4376_CM_3;
        nMClk = 128 * fs;
    } else {  // fs > 192kHz
        mode |= AK4376_CM_1;
        nMClk = 64 * fs;
    }

    ret = snd_soc_component_write(codec, AK4376_05_CLOCK_MODE_SELECT, mode);

    if (ret < 0) return ret;

    if ((fs % 8000) == 0) {
        nPLLClk = 122880000;
    } else if ((fs == 11025) && (ak4376->nBickFreq == 1) && (ak4376->nPllMode == 1)) {  // 3.18
        nPLLClk = 101606400;
    } else {
        nPLLClk = 112896000;
    }

    if (ak4376->nPllMode == 1) {       // BICK_PLL (Slave)
        if (ak4376->nBickFreq == 0) {  // 32fs
            if (fs <= 96000)
                PLDbit = 1;
            else if (fs <= 192000)
                PLDbit = 2;
            else
                PLDbit = 4;
            nRefClk = 32 * fs / PLDbit;
        } else if (ak4376->nBickFreq == 1) {  // 48fs
            if (fs <= 16000)
                PLDbit = 1;
            else if (fs <= 192000)
                PLDbit = 3;
            else
                PLDbit = 6;
            nRefClk = 48 * fs / PLDbit;
        } else {  // 64fs
            if (fs <= 48000)
                PLDbit = 1;
            else if (fs <= 96000)
                PLDbit = 2;
            else if (fs <= 192000)
                PLDbit = 4;
            else
                PLDbit = 8;
            nRefClk = 64 * fs / PLDbit;
        }
    } else {                          // MCKI_PLL (Master)
        if (ak4376->nPllMCKI == 0) {  // 9.6MHz
            PLLMCKI = 9600000;
            if ((fs % 4000) == 0)
                nRefClk = 1920000;
            else
                nRefClk = 384000;
        } else if (ak4376->nPllMCKI == 1) {  // 11.2896MHz
            PLLMCKI = 11289600;
            if ((fs % 4000) == 0)
                return -EINVAL;
            else
                nRefClk = 2822400;
        } else if (ak4376->nPllMCKI == 2) {  // 12.288MHz
            PLLMCKI = 12288000;
            if ((fs % 4000) == 0)
                nRefClk = 3072000;
            else
                nRefClk = 768000;
        } else {  // 19.2MHz
            PLLMCKI = 19200000;
            if ((fs % 4000) == 0)
                nRefClk = 1920000;
            else
                nRefClk = 384000;
        }
        PLDbit = PLLMCKI / nRefClk;
    }

    PLMbit = nPLLClk / nRefClk;
    MDIVbit = nPLLClk / nMClk;

    PLDbit--;
    PLMbit--;
    MDIVbit--;

    // PLD15-0
    ret = snd_soc_component_write(codec, AK4376_0F_PLL_REF_CLK_DIVIDER1, ((PLDbit & 0xFF00) >> 8));
    if (ret < 0) return ret;
    ret = snd_soc_component_write(codec, AK4376_10_PLL_REF_CLK_DIVIDER2, ((PLDbit & 0x00FF) >> 0));
    if (ret < 0) return ret;
    // PLM15-0
    ret = snd_soc_component_write(codec, AK4376_11_PLL_FB_CLK_DIVIDER1, ((PLMbit & 0xFF00) >> 8));
    if (ret < 0) return ret;
    ret = snd_soc_component_write(codec, AK4376_12_PLL_FB_CLK_DIVIDER2, ((PLMbit & 0x00FF) >> 0));
    if (ret < 0) return ret;

    // if (ak4376_data->pdata->nPllMode == 1 ) { //BICK_PLL (Slave)
    if (ak4376->nPllMode == 1) {  // BICK_PLL (Slave)
        ret = snd_soc_component_update_bits(codec, AK4376_0E_PLL_CLK_SOURCE_SELECT, 0x03, 0x01);
        if (ret < 0) return ret;  // PLS=1(BICK)
    } else {  // MCKI PLL (Slave/Master)
        ret = snd_soc_component_update_bits(codec, AK4376_0E_PLL_CLK_SOURCE_SELECT, 0x03, 0x00);
        if (ret < 0) return ret;  // PLS=0(MCKI)
    }

    // MDIV7-0
    ret = snd_soc_component_write(codec, AK4376_14_DAC_CLK_DIVIDER, MDIVbit);
    if (ret < 0) return ret;

    return 0;
}

static int ak4376_set_timer(struct snd_soc_component* codec) {
    int ret, curdata;
    int count, tm, nfs;
    int lvdtm, vddtm, hptm;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    lvdtm = 0;
    vddtm = 0;
    hptm = 0;

    nfs = ak4376->fs1;

    // LVDTM2-0 bits set
    ret = ak4376_reg_read(codec, AK4376_03_POWER_MANAGEMENT4);
    if (ret < 0) return ret;
    curdata = (ret & 0x70) >> 4;  // Current data Save
    ret &= ~0x70;
    do {
        count = 1000 * (64 << lvdtm);
        tm = count / nfs;
        if (tm > LVDTM_HOLD_TIME) break;
        lvdtm++;
    } while (lvdtm < 7);  // LVDTM2-0 = 0~7

    if (curdata != lvdtm) {
        ret = snd_soc_component_write(codec, AK4376_03_POWER_MANAGEMENT4, (ret | (lvdtm << 4)));
        if (ret < 0) return ret;
    }

    // VDDTM3-0 bits set
    ret = ak4376_reg_read(codec, AK4376_04_OUTPUT_MODE_SETTING);
    if (ret < 0) return ret;
    curdata = (ret & 0x3C) >> 2;  // Current data Save
    ret &= ~0x3C;
    do {
        count = 1000 * (1024 << vddtm);
        tm = count / nfs;
        if (tm > VDDTM_HOLD_TIME) break;
        vddtm++;
    } while (vddtm < 8);  // VDDTM3-0 = 0~8

    if (curdata != vddtm) {
        ret = snd_soc_component_write(codec, AK4376_04_OUTPUT_MODE_SETTING, (ret | (vddtm << 2)));
        if (ret < 0) return ret;
    }

    return 0;
}

static int ak4376_hw_params_set(struct snd_soc_component* codec, int nfs1) {
    int fs;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    fs = ak4376_reg_read(codec, AK4376_05_CLOCK_MODE_SELECT);
    if (fs < 0) return fs;
    fs &= ~AK4376_FS;

    switch (nfs1) {
        case 8000:
            fs |= AK4376_FS_8KHZ;
            break;
        case 11025:
            fs |= AK4376_FS_11_025KHZ;
            break;
        case 16000:
            fs |= AK4376_FS_16KHZ;
            break;
        case 22050:
            fs |= AK4376_FS_22_05KHZ;
            break;
        case 32000:
            fs |= AK4376_FS_32KHZ;
            break;
        case 44100:
            fs |= AK4376_FS_44_1KHZ;
            break;
        case 48000:
            fs |= AK4376_FS_48KHZ;
            break;
        case 88200:
            fs |= AK4376_FS_88_2KHZ;
            break;
        case 96000:
            fs |= AK4376_FS_96KHZ;
            break;
        case 176400:
            fs |= AK4376_FS_176_4KHZ;
            break;
        case 192000:
            fs |= AK4376_FS_192KHZ;
            break;
        case 352800:
            fs |= AK4376_FS_352_8KHZ;
            break;
        case 384000:
            fs |= AK4376_FS_384KHZ;
            break;
        default:
            return -EINVAL;
    }
    ret = snd_soc_component_write(codec, AK4376_05_CLOCK_MODE_SELECT, fs);
    if (ret < 0) return ret;

    if (ak4376->nPllMode == 0) {                                           // PLL Off
        ret = snd_soc_component_update_bits(codec, AK4376_13_DAC_CLK_SOURCE, 0x03, 0x00);
        if (ret < 0) return ret;  // DACCKS=0
        ret = ak4376_set_mcki(codec, nfs1, ak4376->rclk);
        if (ret < 0) return ret;
    } else if (ak4376->nPllMode == 3) {                                    // XTAL MODE
        ret = snd_soc_component_update_bits(codec, AK4376_13_DAC_CLK_SOURCE, 0x03, 0x02);
        if (ret < 0) return ret;  // DACCKS=2
        ret = ak4376_set_mcki(codec, nfs1, ak4376->rclk);
        if (ret < 0) return ret;
    } else {                                                               // PLL mode
        ret = snd_soc_component_update_bits(codec, AK4376_13_DAC_CLK_SOURCE, 0x03, 0x01);
        if (ret < 0) return ret;  // DACCKS=1
        ret = ak4376_set_pllblock(codec, nfs1);
        if (ret < 0) return ret;
    }

    ret = ak4376_set_timer(codec);

    if (ret < 0) return ret;

    return 0;
}

static int ak4376_serial_update(struct snd_soc_component* codec, unsigned int mask,
                                unsigned int value) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    lockdep_assert_held(&ak4376->mutex);
    if (ak4376->pdn1) {
        ret = regmap_update_bits(ak4376->regmap, AK4376_15_AUDIO_IF_FORMAT, mask, value);
        if (ret < 0) return ret;
    }
    ak4376->serial_bits = (ak4376->serial_bits & ~mask) | (value & mask);
    ak4376->serial_mask |= mask;
    return 0;
}

static int ak4376_set_bclk_ratio(struct snd_soc_dai* dai, unsigned int ratio) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(dai->component);
    int ret;

    if (ratio != 32 && ratio != 48 && ratio != 64) return -EINVAL;
    guard(mutex)(&ak4376->mutex);
    ret = ak4376_serial_update(dai->component, 0x08, ratio == 32 ? 0x08 : 0);
    if (!ret)
        ak4376->nBickFreq = ratio == 32 ? 0 : ratio == 48 ? 1 : 2;
    return ret;
}

static int ak4376_hw_params(struct snd_pcm_substream* substream, struct snd_pcm_hw_params* params,
                            struct snd_soc_dai* dai) {
    struct snd_soc_component* codec = dai->component;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    unsigned int width;
    int ret;

    guard(mutex)(&ak4376->mutex);
    switch (params_width(params)) {
        case 16:
            width = 0x01;
            break;
        case 24:
            width = 0x00;
            break;
        case 32:
            width = 0x02;
            break;
        default:
            return -EINVAL;
    }
    if (dai->bclk_ratio && dai->bclk_ratio < 2 * params_width(params))
        return -EINVAL;
    ret = ak4376_pdn_control(codec, 1);
    if (ret < 0) return ret;
    ret = ak4376_serial_update(codec, 0x03, width);
    if (ret < 0)
        return ret;
    ak4376->fs1 = params_rate(params);
    return ak4376_hw_params_set(codec, ak4376->fs1);
}

static int ak4376_set_dai_sysclk(struct snd_soc_dai* dai, int clk_id, unsigned int freq, int dir) {
    struct snd_soc_component* codec = dai->component;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret;

    guard(mutex)(&ak4376->mutex);
    akdbgprt("\t[AK4376] %s freq=%dHz(%d)\n", __FUNCTION__, freq, __LINE__);

    ret = ak4376_pdn_control(codec, 1);
    if (ret < 0) return ret;
    ak4376->rclk = freq;

    if ((ak4376->nPllMode == 0) || (ak4376->nPllMode == 3)) {  // Not PLL mode
        return ak4376_set_mcki(codec, ak4376->fs1, freq);
    }

    return 0;
}

static int ak4376_set_dai_fmt(struct snd_soc_dai* dai, unsigned int fmt) {
    struct snd_soc_component* codec = dai->component;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    unsigned int format = 0;

    if ((fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF) return -EINVAL;
    guard(mutex)(&ak4376->mutex);

    switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
        case SND_SOC_DAIFMT_BC_FC:
            format |= AK4376_SLAVE_MODE;
            break;
        case SND_SOC_DAIFMT_BP_FP:
            format |= AK4376_MASTER_MODE;
            break;
        default:
            dev_err(codec->dev, "Clock mode unsupported");
            return -EINVAL;
    }

    switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
        case SND_SOC_DAIFMT_I2S:
            format |= AK4376_DIF_I2S_MODE;
            break;
        case SND_SOC_DAIFMT_LEFT_J:
            format |= AK4376_DIF_MSB_MODE;
            break;
        default:
            return -EINVAL;
    }

    if ((format & AK4376_MASTER_MODE) && ak4376->nBickFreq == 1)
        return -EINVAL;
    return ak4376_serial_update(codec, AK4376_DIF, format);
}

static bool ak4376_readable(struct device* dev, unsigned int reg) {
    int ret = false;

    if (reg <= AK4376_2A_DAC_ADJUSTMENT_2) {
        ret = true;
    } else {
        ret = false;
    }

    return ret;
}

static bool ak4376_volatile(struct device* dev, unsigned int reg) {
    int ret = false;

    switch (reg) {
        case AK4376_15_AUDIO_IF_FORMAT:
        case AK4376_21_CHIPID:
            ret = true;
            break;
        default:
#ifdef AK4376_DEBUG
            ret = true;
#else
            ret = false;
#endif
            break;
    }

    return ret;
}

static bool ak4376_writeable(struct device* dev, unsigned int reg) {
    bool ret = false;

    if (reg <= AK4376_2A_DAC_ADJUSTMENT_2) {
        ret = true;
    } else {
        ret = false;
    }

    return ret;
}

static int ak4376_reg_read(struct snd_soc_component* codec, unsigned int reg) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    unsigned int value;
    int ret = regmap_read(ak4376->regmap, reg, &value);

    return ret ? ret : value;
}

// * for AK4376
static int ak4376_trigger(struct snd_pcm_substream* substream, int cmd,
                          struct snd_soc_dai* codec_dai) {
    int ret = 0;

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    return ret;
}

static int ak4376_set_bias_level(struct snd_soc_component* codec, enum snd_soc_bias_level level) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    if (level == SND_SOC_BIAS_OFF) return ak4376_pdn_control(codec, 0);
    return 0;
}

static int ak4376_set_dai_mute(struct snd_soc_dai* dai, int mute, int stream) {
    int MSmode, ret;
    struct snd_soc_component* codec = dai->component;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    guard(mutex)(&ak4376->mutex);
    pr_info("%s enter, mute=%d \n", __func__, mute);
    akdbgprt("\t[AK4376] %s(%d) snd_soc_dapm_get_bias_level(snd_soc_component_to_dapm(codec))=%d\n", __FUNCTION__, __LINE__,
             snd_soc_dapm_get_bias_level(snd_soc_component_to_dapm(codec)));

    if (ak4376->nPllMode == 0) {
        if (ak4376->nDACOn == 0) {
            MSmode = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
            if (MSmode < 0)
                return MSmode;
            if (MSmode & 0x10) {                                                    // Master mode
                ret = ak4376_serial_update(codec, 0x10, 0x00);
                if (ret < 0)
                    return ret;  // MS bit = 0
            }
        }
    }

    if (snd_soc_dapm_get_bias_level(snd_soc_component_to_dapm(codec)) <= SND_SOC_BIAS_STANDBY) {
        akdbgprt("\t[AK4376] %s(%d) codec->dapm.bias_level <= SND_SOC_BIAS_STANDBY\n", __FUNCTION__,
                 __LINE__);
        return ak4376_pdn_control(codec, 0);
    }

    return 0;
}

#define AK4376_RATES                                                                             \
    (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_11025 | SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_22050 |  \
     SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_88200 | \
     SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_176400 | SNDRV_PCM_RATE_192000)

#define AK4376_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)

static const struct snd_soc_dai_ops ak4376_dai_ops = {
        .hw_params = ak4376_hw_params,
        .set_sysclk = ak4376_set_dai_sysclk,
        .set_fmt = ak4376_set_dai_fmt,
        .set_bclk_ratio = ak4376_set_bclk_ratio,
        .trigger = ak4376_trigger,
        .mute_stream = ak4376_set_dai_mute,
};

static struct snd_soc_dai_driver ak4376_dai[] = {
        {
                .name = "ak4376-AIF1",
                .playback =
                        {
                                .stream_name = "Playback",
                                .channels_min = 1,
                                .channels_max = 2,
                                .rates = AK4376_RATES,
                                .formats = AK4376_FORMATS,
                        },
                .ops = &ak4376_dai_ops,
        },
};

static int ak4376_init_reg(struct snd_soc_component* codec) {
    int devID, chipID, ret;
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    ak4376->deviceID = -1;
    ret = ak4376_pdn_control(codec, 1);
    if (ret < 0) return ret;

    devID = ak4376_reg_read(codec, AK4376_15_AUDIO_IF_FORMAT);
    if (devID < 0) return devID;
    devID &= 0xE0;
    devID >>= 1;

    if (devID == 0x20) {
        chipID = ak4376_reg_read(codec, AK4376_21_CHIPID);
        if (chipID < 0) return chipID;
        chipID &= 0x07;
    } else {
        chipID = 0;
    }

    ak4376->deviceID = devID + chipID;

    pr_info("%s Device/ChipID=0x%X\n", __func__, ak4376->deviceID);

    switch (ak4376->deviceID) {
        case 0:
            printk("AK4375 is connecting.\n");
            break;
        case 0x10:
            printk("AK4375A is connecting.\n");
            break;
        case 0x20:
            printk("AK4376 is connecting.\n");
            break;
        case 0x21:
            printk("AK4376A is connecting.\n");
            break;
        case 0x22:
            printk("AK4377A is connecting.\n");
            break;
        case 0x30:
            printk("AK4377 is connecting.\n");
            break;
        case 0x70:
            printk("AK4331 is connecting.\n");
            break;
        default:
            printk("This device is not AK437X\n");
            break;
    }

    return ak4376_update_register(codec);
}

static int ak4376_probe(struct snd_soc_component* codec) {
    struct ak4376_priv* ak4376 = snd_soc_component_get_drvdata(codec);
    int ret = 0;

    /* optional TVDD/AVDD rails (ak4376,tvdd-supply / ak4376,avdd-supply) */
    ak4376->ak4376_tvdd = devm_regulator_get_optional(codec->dev, "tvdd");
    if (IS_ERR(ak4376->ak4376_tvdd)) {
        if (PTR_ERR(ak4376->ak4376_tvdd) != -ENODEV) return PTR_ERR(ak4376->ak4376_tvdd);
        ak4376->ak4376_tvdd = NULL;
        dev_dbg(codec->dev, "no tvdd regulator\n");
    }
    ak4376->ak4376_avdd = devm_regulator_get_optional(codec->dev, "avdd");
    if (IS_ERR(ak4376->ak4376_avdd)) {
        if (PTR_ERR(ak4376->ak4376_avdd) != -ENODEV) return PTR_ERR(ak4376->ak4376_avdd);
        ak4376->ak4376_avdd = NULL;
        dev_dbg(codec->dev, "no avdd regulator\n");
    }

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

#ifdef CONFIG_DEBUG_FS_CODEC
    mutex_init(&io_lock);
    ak4376_codec = codec;
#endif

    guard(mutex)(&ak4376->mutex);
    ret = ak4376_init_reg(codec);
    if (ret < 0) {
        ak4376_pdn_control(codec, 0);
        return ret;
    }

    akdbgprt("\t[AK4376 Effect] %s(%d)\n", __FUNCTION__, __LINE__);

    ak4376->fs1 = 48000;
    ak4376->rclk = 0;
    ak4376->nBickFreq = 1;  // 0:32fs, 1:48fs, 2:64fs
    ak4376->nPllMCKI = 0;   // 0:9.6MHz, 1:11.2896MHz, 2:12.288MHz, 3:19.2MHz
    ak4376->lpmode = 0;     // 0:High Performance mode, 1:Low Power Mode
    ak4376->xtalfreq = 0;   // 0:12.288MHz, 1:11.2896MHz
    ak4376->nDACOn = 0;

#ifdef PLL_BICK_MODE  // at ak4376_pdata.h
    ak4376->nPllMode = 1;
#else
#ifdef PLL_MCKI_MODE
    ak4376->nPllMode = 2;
#else
#ifdef XTAL_MODE
    ak4376->nPllMode = 3;
#endif
    ak4376->nPllMode = 0;
#endif
#endif
    pr_info("%s nPllMode=%d \n", __func__, ak4376->nPllMode);

    return ret;
}

static void ak4376_remove(struct snd_soc_component* codec) {
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    ak4376_set_bias_level(codec, SND_SOC_BIAS_OFF);
}

static int ak4376_suspend(struct snd_soc_component* codec) {
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    return ak4376_set_bias_level(codec, SND_SOC_BIAS_OFF);
}

static int ak4376_resume(struct snd_soc_component* codec) {
    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    // ak4376_init_reg(codec);

    return 0;
}

static const struct snd_soc_component_driver soc_codec_dev_ak4376 = {
        .probe = ak4376_probe,
        .remove = ak4376_remove,
        .suspend = ak4376_suspend,
        .resume = ak4376_resume,

        .idle_bias_on = false,
        .set_bias_level = ak4376_set_bias_level,

        .controls = ak4376_snd_controls,
        .num_controls = ARRAY_SIZE(ak4376_snd_controls),
        .dapm_widgets = ak4376_dapm_widgets,
        .num_dapm_widgets = ARRAY_SIZE(ak4376_dapm_widgets),
        .dapm_routes = ak4376_intercon,
        .num_dapm_routes = ARRAY_SIZE(ak4376_intercon),
};

static const struct regmap_config ak4376_regmap = {
        .reg_bits = 8,
        .val_bits = 8,

        .max_register = (AK4376_MAX_REGISTERS - 1),
        .readable_reg = ak4376_readable,
        .volatile_reg = ak4376_volatile,
        .writeable_reg = ak4376_writeable,

        .reg_defaults = ak4376_reg,
        .num_reg_defaults = ARRAY_SIZE(ak4376_reg),
        .cache_type = REGCACHE_RBTREE,

};

static const struct of_device_id ak4376_i2c_dt_ids[] = {{.compatible = "akm,ak4376"}, {}};
MODULE_DEVICE_TABLE(of, ak4376_i2c_dt_ids);

static int ak4376_i2c_probe(struct i2c_client* i2c) {
    struct ak4376_priv* ak4376;
    int ret = 0, ret2 = 0;

    akdbgprt("\t[AK4376] %s(%d)\n", __FUNCTION__, __LINE__);

    ak4376 = devm_kzalloc(&i2c->dev, sizeof(struct ak4376_priv), GFP_KERNEL);
    if (ak4376 == NULL) return -ENOMEM;

    ak4376->regmap = devm_regmap_init_i2c(i2c, &ak4376_regmap);
    if (IS_ERR(ak4376->regmap)) {
        akdbgprt("[*****AK4376*****] %s regmap error\n", __FUNCTION__);
        return PTR_ERR(ak4376->regmap);
    }

#ifdef CONFIG_DEBUG_FS_CODEC
    ret = device_create_file(&i2c->dev, &dev_attr_reg_data);
    if (ret) {
        pr_err("%s: Error to create reg_data\n", __FUNCTION__);
    }
#endif

    i2c_set_clientdata(i2c, ak4376);

    mutex_init(&ak4376->mutex);
    ak4376->i2c = i2c;
    ak4376->pdn1 = 0;
    ak4376->pdn2 = 0;
    ak4376->priv_pdn_en = NULL;

    ret2 = of_get_named_gpio(i2c->dev.of_node, "ak4376,reset-gpio", 0);
    if (ret2 >= 0) {
        ret = devm_gpio_request_one(&i2c->dev, ret2, GPIOF_OUT_INIT_LOW, "ak4376-pdn");
        if (ret) return dev_err_probe(&i2c->dev, ret, "Cannot request PDN GPIO\n");
        ak4376->priv_pdn_en = gpio_to_desc(ret2);
    } else if (ret2 != -ENOENT && ret2 != -ENODATA) {
        return dev_err_probe(&i2c->dev, ret2, "Cannot get PDN GPIO\n");
    }
    regcache_cache_only(ak4376->regmap, true);

    ret = devm_snd_soc_register_component(&i2c->dev, &soc_codec_dev_ak4376, ak4376_dai,
                                          ARRAY_SIZE(ak4376_dai));
    if (ret < 0) {
        pr_err("\t[AK4376 Error!] %s(%d)\n", __FUNCTION__, __LINE__);
        return ret;
    }

    pr_info("%s: pdn1=%d\n, ret=%d", __func__, ak4376->pdn1, ret);

    return ret;
}

static const struct i2c_device_id ak4376_i2c_id[] = {{"ak4376", 0}, {}};

MODULE_DEVICE_TABLE(i2c, ak4376_i2c_id);

static struct i2c_driver ak4376_i2c_driver = {
        .driver =
                {
                        .name = "ak4376",
                        .of_match_table = of_match_ptr(ak4376_i2c_dt_ids),
                },
        .probe = ak4376_i2c_probe,
        .id_table = ak4376_i2c_id,
};

module_i2c_driver(ak4376_i2c_driver);

MODULE_DESCRIPTION("ASoC ak4376 codec driver");
MODULE_LICENSE("GPL v2");
