// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2019 The Linux Foundation. All rights reserved.
 * Copyright (c) 2023, Linaro Ltd.
 * Author: Casey Connolly <casey.connolly@linaro.org>
 *
 * This driver is for the switch-mode battery charger and boost
 * hardware found in pmi8998 and related PMICs.
 *
 * PBEM00 (PM660) hardening: the battery temperature lives on an external
 * BQ27411 gauge, so the hardware JEITA/termination cannot see the cell.
 * Termination and recharge are moved to software (8-band JEITA over the
 * gauge readings, soft full at Vsw with <=180mA tail, auto recharge at
 * Vfloat-100mV), the input is 5V-only, OTG boost gets the soft-start
 * workaround ladder, and a battery-side aggregation extension plus the
 * userspace control knobs are published on the "battery" supply.
 */

#include <linux/bits.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/power/bq27xxx_battery.h>
#include <linux/power/qcom_smbx_ext.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* clang-format off */
#define BATTERY_CHARGER_STATUS_1			0x06
#define BVR_INITIAL_RAMP_BIT				BIT(7)
#define CC_SOFT_TERMINATE_BIT				BIT(6)
#define STEP_CHARGING_STATUS_SHIFT			3
#define STEP_CHARGING_STATUS_MASK			GENMASK(5, 3)
#define BATTERY_CHARGER_STATUS_MASK			GENMASK(2, 0)

#define BATTERY_CHARGER_STATUS_2			0x07
#define INPUT_CURRENT_LIMITED_BIT			BIT(7)
#define CHARGER_ERROR_STATUS_SFT_EXPIRE_BIT		BIT(6)
#define CHARGER_ERROR_STATUS_BAT_OV_BIT			BIT(5)
#define CHARGER_ERROR_STATUS_BAT_TERM_MISSING_BIT	BIT(4)
#define BAT_TEMP_STATUS_MASK				GENMASK(3, 0)
#define BAT_TEMP_STATUS_SOFT_LIMIT_MASK			GENMASK(3, 2)
#define BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT		BIT(3)
#define BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT		BIT(2)
#define BAT_TEMP_STATUS_TOO_HOT_BIT			BIT(1)
#define BAT_TEMP_STATUS_TOO_COLD_BIT			BIT(0)

#define BATTERY_CHARGER_STATUS_4			0x0A
#define CHARGE_CURRENT_POST_JEITA_MASK			GENMASK(7, 0)

#define BATTERY_CHARGER_STATUS_7			0x0D
#define ENABLE_TRICKLE_BIT				BIT(7)
#define ENABLE_PRE_CHARGING_BIT				BIT(6)
#define ENABLE_FAST_CHARGING_BIT			BIT(5)
#define ENABLE_FULLON_MODE_BIT				BIT(4)
#define TOO_COLD_ADC_BIT				BIT(3)
#define TOO_HOT_ADC_BIT					BIT(2)
#define HOT_SL_ADC_BIT					BIT(1)
#define COLD_SL_ADC_BIT					BIT(0)

#define BATTERY_CHARGER_STATUS_8			0x0E
#define PRE_TERM_BIT					BIT(2)

#define CHARGING_ENABLE_CMD				0x42
#define CHARGING_ENABLE_CMD_BIT				BIT(0)

#define CHARGER_ENABLE_CFG				0x52
#define CHG_ENB_TIMEOUT_SETTING_BIT			BIT(1)

#define CFG_REG						0x53
#define CFG_REG_CUSTOM_MASK				BIT(6)

#define CHGR_CFG2					0x51
#define CHG_EN_SRC_BIT					BIT(7)
#define CHG_EN_POLARITY_BIT				BIT(6)
#define PRETOFAST_TRANSITION_CFG_BIT			BIT(5)
#define BAT_OV_ECC_BIT					BIT(4)
#define I_TERM_BIT					BIT(3)
#define AUTO_RECHG_BIT					BIT(2)
#define EN_ANALOG_DROP_IN_VBATT_BIT			BIT(1)
#define CHARGER_INHIBIT_BIT				BIT(0)

#define PRE_CHARGE_CURRENT_CFG				0x60
#define PRE_CHARGE_CURRENT_SETTING_MASK			GENMASK(5, 0)

#define FAST_CHARGE_CURRENT_CFG				0x61
#define FAST_CHARGE_CURRENT_SETTING_MASK		GENMASK(7, 0)

#define TCCC_CHARGE_CURRENT_TERMINATION_CFG		0x63
#define TCCC_CHARGE_CURRENT_TERMINATION_SETTING_MASK	GENMASK(3, 0)

#define FLOAT_VOLTAGE_CFG				0x70
#define FLOAT_VOLTAGE_SETTING_MASK			GENMASK(7, 0)

#define FG_UPDATE_CFG_2_SEL				0x7D
#define SOC_LT_OTG_THRESH_SEL_BIT			BIT(3)
#define SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(2)
#define VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT		BIT(1)
#define IBT_LT_CHG_TERM_THRESH_SEL_BIT			BIT(0)

#define JEITA_EN_CFG					0x90
#define JEITA_EN_HARDLIMIT_BIT				BIT(4)
#define JEITA_EN_HOT_SL_FCV_BIT				BIT(3)
#define JEITA_EN_COLD_SL_FCV_BIT			BIT(2)
#define JEITA_EN_HOT_SL_CCC_BIT				BIT(1)
#define JEITA_EN_COLD_SL_CCC_BIT			BIT(0)

#define INT_RT_STS					0x310
#define TYPE_C_CHANGE_RT_STS_BIT			BIT(7)
#define USBIN_ICL_CHANGE_RT_STS_BIT			BIT(6)
#define USBIN_SOURCE_CHANGE_RT_STS_BIT			BIT(5)
#define USBIN_PLUGIN_RT_STS_BIT				BIT(4)
#define USBIN_OV_RT_STS_BIT				BIT(3)
#define USBIN_UV_RT_STS_BIT				BIT(2)
#define USBIN_LT_3P6V_RT_STS_BIT			BIT(1)
#define USBIN_COLLAPSE_RT_STS_BIT			BIT(0)

#define OTG_STATUS					0x109
#define BOOST_SOFTSTART_DONE_BIT			BIT(3)
#define OTG_STATE_MASK					GENMASK(2, 0)
#define OTG_STATE_ENABLED				0x2

#define OTG_CMD						0x140
#define OTG_EN_BIT					BIT(0)

#define OTG_CFG						0x153
#define OTG_RESERVED_MASK				GENMASK(7, 6)
#define DIS_OTG_ON_TLIM_BIT				BIT(5)
#define QUICKSTART_OTG_FASTROLESWAP_BIT			BIT(4)
#define INCREASE_DFP_TIME_BIT				BIT(3)
#define ENABLE_OTG_IN_DEBUG_MODE_BIT			BIT(2)
#define OTG_EN_SRC_CFG_BIT				BIT(1)
#define CONCURRENT_MODE_CFG_BIT				BIT(0)

#define OTG_CURRENT_LIMIT_CFG				0x152
#define OTG_CURRENT_LIMIT_MASK				GENMASK(2, 0)
#define OTG_CURRENT_LIMIT_STEP_UA			250000

#define OTG_ENG_OTG_CFG					0x1C0
#define ENG_BUCKBOOST_HALT1_8_MODE_BIT			BIT(0)

#define APSD_STATUS					0x307
#define APSD_STATUS_7_BIT				BIT(7)
#define HVDCP_CHECK_TIMEOUT_BIT				BIT(6)
#define SLOW_PLUGIN_TIMEOUT_BIT				BIT(5)
#define ENUMERATION_DONE_BIT				BIT(4)
#define VADP_CHANGE_DONE_AFTER_AUTH_BIT			BIT(3)
#define QC_AUTH_DONE_STATUS_BIT				BIT(2)
#define QC_CHARGER_BIT					BIT(1)
#define APSD_DTC_STATUS_DONE_BIT			BIT(0)

#define APSD_RESULT_STATUS				0x308
#define ICL_OVERRIDE_LATCH_BIT				BIT(7)
#define APSD_RESULT_STATUS_MASK				GENMASK(6, 0)
#define QC_3P0_BIT					BIT(6)
#define QC_2P0_BIT					BIT(5)
#define FLOAT_CHARGER_BIT				BIT(4)
#define DCP_CHARGER_BIT					BIT(3)
#define CDP_CHARGER_BIT					BIT(2)
#define OCP_CHARGER_BIT					BIT(1)
#define SDP_CHARGER_BIT					BIT(0)

#define USBIN_CMD_IL					0x340
#define USBIN_SUSPEND_BIT				BIT(0)

#define CMD_HVDCP_2					0x343
#define RESTART_AICL_BIT				BIT(7)

#define TYPE_C_STATUS_1					0x30B
#define UFP_TYPEC_MASK					GENMASK(7, 5)
#define UFP_TYPEC_RDSTD_BIT				BIT(7)
#define UFP_TYPEC_RD1P5_BIT				BIT(6)
#define UFP_TYPEC_RD3P0_BIT				BIT(5)
#define UFP_TYPEC_FMB_255K_BIT				BIT(4)
#define UFP_TYPEC_FMB_301K_BIT				BIT(3)
#define UFP_TYPEC_FMB_523K_BIT				BIT(2)
#define UFP_TYPEC_FMB_619K_BIT				BIT(1)
#define UFP_TYPEC_OPEN_OPEN_BIT				BIT(0)

#define TYPE_C_STATUS_2					0x30C
#define DFP_RA_OPEN_BIT					BIT(7)
#define TIMER_STAGE_BIT					BIT(6)
#define EXIT_UFP_MODE_BIT				BIT(5)
#define EXIT_DFP_MODE_BIT				BIT(4)
#define DFP_TYPEC_MASK					GENMASK(3, 0)
#define DFP_RD_OPEN_BIT					BIT(3)
#define DFP_RD_RA_VCONN_BIT				BIT(2)
#define DFP_RD_RD_BIT					BIT(1)
#define DFP_RA_RA_BIT					BIT(0)

#define TYPE_C_STATUS_3					0x30D
#define ENABLE_BANDGAP_BIT				BIT(7)
#define U_USB_GND_NOVBUS_BIT				BIT(6)
#define U_USB_FLOAT_NOVBUS_BIT				BIT(5)
#define U_USB_GND_BIT					BIT(4)
#define U_USB_FMB1_BIT					BIT(3)
#define U_USB_FLOAT1_BIT				BIT(2)
#define U_USB_FMB2_BIT					BIT(1)
#define U_USB_FLOAT2_BIT				BIT(0)

#define TYPE_C_STATUS_4					0x30E
#define UFP_DFP_MODE_STATUS_BIT				BIT(7)
#define TYPEC_VBUS_STATUS_BIT				BIT(6)
#define TYPEC_VBUS_ERROR_STATUS_BIT			BIT(5)
#define TYPEC_DEBOUNCE_DONE_STATUS_BIT			BIT(4)
#define TYPEC_UFP_AUDIO_ADAPT_STATUS_BIT		BIT(3)
#define TYPEC_VCONN_OVERCURR_STATUS_BIT			BIT(2)
#define CC_ORIENTATION_BIT				BIT(1)
#define CC_ATTACHED_BIT					BIT(0)

#define TYPE_C_STATUS_5					0x30F
#define TRY_SOURCE_FAILED_BIT				BIT(6)
#define TRY_SINK_FAILED_BIT				BIT(5)
#define TIMER_STAGE_2_BIT				BIT(4)
#define TYPEC_LEGACY_CABLE_STATUS_BIT			BIT(3)
#define TYPEC_NONCOMP_LEGACY_CABLE_STATUS_BIT		BIT(2)
#define TYPEC_TRYSOURCE_DETECT_STATUS_BIT		BIT(1)
#define TYPEC_TRYSINK_DETECT_STATUS_BIT			BIT(0)

#define CMD_APSD					0x341
#define ICL_OVERRIDE_BIT				BIT(1)
#define APSD_RERUN_BIT					BIT(0)

#define TYPE_C_CFG					0x358
#define APSD_START_ON_CC_BIT				BIT(7)
#define WAIT_FOR_APSD_BIT				BIT(6)
#define FACTORY_MODE_DETECTION_EN_BIT			BIT(5)
#define FACTORY_MODE_ICL_3A_4A_BIT			BIT(4)
#define FACTORY_MODE_DIS_CHGING_CFG_BIT			BIT(3)
#define SUSPEND_NON_COMPLIANT_CFG_BIT			BIT(2)
#define VCONN_OC_CFG_BIT				BIT(1)
#define TYPE_C_OR_U_USB_BIT				BIT(0)

#define TYPE_C_CFG_2					0x359
#define TYPE_C_DFP_CURRSRC_MODE_BIT			BIT(7)
#define DFP_CC_1P4V_OR_1P6V_BIT				BIT(6)
#define VCONN_SOFTSTART_CFG_MASK			GENMASK(5, 4)
#define EN_TRY_SOURCE_MODE_BIT				BIT(3)
#define USB_FACTORY_MODE_ENABLE_BIT			BIT(2)
#define TYPE_C_UFP_MODE_BIT				BIT(1)
#define EN_80UA_180UA_CUR_SOURCE_BIT			BIT(0)

#define TYPE_C_CFG_3					0x35A
#define TVBUS_DEBOUNCE_BIT				BIT(7)
#define TYPEC_LEGACY_CABLE_INT_EN_BIT			BIT(6)
#define TYPEC_NONCOMPLIANT_LEGACY_CABLE_INT_EN_B	BIT(5)
#define TYPEC_TRYSOURCE_DETECT_INT_EN_BIT		BIT(4)
#define TYPEC_TRYSINK_DETECT_INT_EN_BIT			BIT(3)
#define EN_TRYSINK_MODE_BIT				BIT(2)
#define EN_LEGACY_CABLE_DETECTION_BIT			BIT(1)
#define ALLOW_PD_DRING_UFP_TCCDB_BIT			BIT(0)

#define USBIN_ADAPTER_ALLOW_CFG				0x360
#define USBIN_ADAPTER_ALLOW_MASK			GENMASK(3, 0)

#define USBIN_OPTIONS_1_CFG				0x362
#define CABLE_R_SEL_BIT					BIT(7)
#define HVDCP_AUTH_ALG_EN_CFG_BIT			BIT(6)
#define HVDCP_AUTONOMOUS_MODE_EN_CFG_BIT		BIT(5)
#define INPUT_PRIORITY_BIT				BIT(4)
#define AUTO_SRC_DETECT_BIT				BIT(3)
#define HVDCP_EN_BIT					BIT(2)
#define VADP_INCREMENT_VOLTAGE_LIMIT_BIT		BIT(1)
#define VADP_TAPER_TIMER_EN_BIT				BIT(0)

#define USBIN_OPTIONS_2_CFG				0x363
#define WIPWR_RST_EUD_CFG_BIT				BIT(7)
#define SWITCHER_START_CFG_BIT				BIT(6)
#define DCD_TIMEOUT_SEL_BIT				BIT(5)
#define OCD_CURRENT_SEL_BIT				BIT(4)
#define SLOW_PLUGIN_TIMER_EN_CFG_BIT			BIT(3)
#define FLOAT_OPTIONS_MASK				GENMASK(2, 0)
#define FLOAT_DIS_CHGING_CFG_BIT			BIT(2)
#define SUSPEND_FLOAT_CFG_BIT				BIT(1)
#define FORCE_FLOAT_SDP_CFG_BIT				BIT(0)

#define TAPER_TIMER_SEL_CFG				0x364
#define TYPEC_SPARE_CFG_BIT				BIT(7)
#define TYPEC_DRP_DFP_TIME_CFG_BIT			BIT(5)
#define TAPER_TIMER_SEL_MASK				GENMASK(1, 0)

#define USBIN_LOAD_CFG					0x365
#define USBIN_OV_CH_LOAD_OPTION_BIT			BIT(7)
#define ICL_OVERRIDE_AFTER_APSD_BIT			BIT(4)

#define USBIN_ICL_OPTIONS				0x366
#define CFG_USB3P0_SEL_BIT				BIT(2)
#define USB51_MODE_BIT					BIT(1)
#define USBIN_MODE_CHG_BIT				BIT(0)

#define TYPE_C_INTRPT_ENB_SOFTWARE_CTRL			0x368
#define EXIT_SNK_BASED_ON_CC_BIT			BIT(7)
#define VCONN_EN_ORIENTATION_BIT			BIT(6)
#define TYPEC_VCONN_OVERCURR_INT_EN_BIT			BIT(5)
#define VCONN_EN_SRC_BIT				BIT(4)
#define VCONN_EN_VALUE_BIT				BIT(3)
#define TYPEC_POWER_ROLE_CMD_MASK			GENMASK(2, 0)
#define UFP_EN_CMD_BIT					BIT(2)
#define DFP_EN_CMD_BIT					BIT(1)
#define TYPEC_DISABLE_CMD_BIT				BIT(0)

#define USBIN_CURRENT_LIMIT_CFG				0x370
#define USBIN_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define USBIN_AICL_OPTIONS_CFG				0x380
#define SUSPEND_ON_COLLAPSE_USBIN_BIT			BIT(7)
#define USBIN_AICL_HDC_EN_BIT				BIT(6)
#define USBIN_AICL_START_AT_MAX_BIT			BIT(5)
#define USBIN_AICL_RERUN_EN_BIT				BIT(4)
#define USBIN_AICL_ADC_EN_BIT				BIT(3)
#define USBIN_AICL_EN_BIT				BIT(2)
#define USBIN_HV_COLLAPSE_RESPONSE_BIT			BIT(1)
#define USBIN_LV_COLLAPSE_RESPONSE_BIT			BIT(0)

#define USBIN_5V_AICL_THRESHOLD_CFG			0x381
#define USBIN_5V_AICL_THRESHOLD_CFG_MASK		GENMASK(2, 0)

#define USBIN_CONT_AICL_THRESHOLD_CFG			0x384
#define USBIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define DC_ENG_SSUPPLY_CFG2				0x4C1
#define ENG_SSUPPLY_IVREF_OTG_SS_MASK			GENMASK(2, 0)
#define OTG_SS_SLOW					0x3

#define DCIN_AICL_REF_SEL_CFG				0x481
#define DCIN_CONT_AICL_THRESHOLD_CFG_MASK		GENMASK(5, 0)

#define WI_PWR_OPTIONS					0x495
#define CHG_OK_BIT					BIT(7)
#define WIPWR_UVLO_IRQ_OPT_BIT				BIT(6)
#define BUCK_HOLDOFF_ENABLE_BIT				BIT(5)
#define CHG_OK_HW_SW_SELECT_BIT				BIT(4)
#define WIPWR_RST_ENABLE_BIT				BIT(3)
#define DCIN_WIPWR_IRQ_SELECT_BIT			BIT(2)
#define AICL_SWITCH_ENABLE_BIT				BIT(1)
#define ZIN_ICL_ENABLE_BIT				BIT(0)

#define ICL_STATUS					0x607
#define INPUT_CURRENT_LIMIT_MASK			GENMASK(7, 0)

#define POWER_PATH_STATUS				0x60B
#define P_PATH_INPUT_SS_DONE_BIT			BIT(7)
#define P_PATH_USBIN_SUSPEND_STS_BIT			BIT(6)
#define P_PATH_DCIN_SUSPEND_STS_BIT			BIT(5)
#define P_PATH_USE_USBIN_BIT				BIT(4)
#define P_PATH_USE_DCIN_BIT				BIT(3)
#define P_PATH_POWER_PATH_MASK				GENMASK(2, 1)
#define P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT		BIT(0)

#define BARK_BITE_WDOG_PET				0x643
#define BARK_BITE_WDOG_PET_BIT				BIT(0)

#define WD_CFG						0x651
#define WATCHDOG_TRIGGER_AFP_EN_BIT			BIT(7)
#define BARK_WDOG_INT_EN_BIT				BIT(6)
#define BITE_WDOG_INT_EN_BIT				BIT(5)
#define SFT_AFTER_WDOG_IRQ_MASK				GENMASK(4, 3)
#define WDOG_IRQ_SFT_BIT				BIT(2)
#define WDOG_TIMER_EN_ON_PLUGIN_BIT			BIT(1)
#define WDOG_TIMER_EN_BIT				BIT(0)

#define SNARL_BARK_BITE_WD_CFG				0x653
#define BITE_WDOG_DISABLE_CHARGING_CFG_BIT		BIT(7)
#define SNARL_WDOG_TIMEOUT_MASK				GENMASK(6, 4)
#define BARK_WDOG_TIMEOUT_MASK				GENMASK(3, 2)
#define BITE_WDOG_TIMEOUT_MASK				GENMASK(1, 0)

#define AICL_RERUN_TIME_CFG				0x661
#define AICL_RERUN_TIME_MASK				GENMASK(1, 0)

#define THERMREG_SRC_CFG				0x670
#define THERMREG_SRC_CFG_MASK				GENMASK(2, 0)

#define STAT_CFG					0x690
#define STAT_SW_OVERRIDE_VALUE_BIT			BIT(7)
#define STAT_SW_OVERRIDE_CFG_BIT			BIT(6)
#define STAT_PARALLEL_OFF_DG_CFG_MASK			GENMASK(5, 4)
#define STAT_POLARITY_CFG_BIT				BIT(3)
#define STAT_PARALLEL_CFG_BIT				BIT(2)
#define STAT_FUNCTION_CFG_BIT				BIT(1)
#define STAT_IRQ_PULSING_EN_BIT				BIT(0)

#define SDP_CURRENT_UA					500000
#define CDP_CURRENT_UA					1500000
#define DCP_CURRENT_UA					1500000
#define CURRENT_MAX_UA					DCP_CURRENT_UA

/* pmi8998 registers represent current in increments of 1/40th of an amp */
#define CURRENT_SCALE_FACTOR				25000

/* 5V-only board: the VBUS rail feeds PM660 USBIN and the VOOC front end
 * in parallel, no voltage above 5V may ever be requested. */
#define PM660_HV_THRESHOLD_UV				5800000

/* OTG boost soft-start workaround ladder */
#define OTG_WA_LEVELS_MAX				4
#define OTG_WA_RETRY_MAX				15
#define OTG_WA_MIN_DELAY_US				2000
#define OTG_WA_MAX_DELAY_US				9000

/* ship mode: 5 pulses of the ship pin, 3ms per phase */
#define SHIP_MODE_PULSE_COUNT				5
#define SHIP_MODE_PULSE_MS				3

/* soft full: 5 consecutive 5s samples inside the window, <=180mA tail */
#define SW_FULL_SAMPLE_COUNT				5
#define SW_TERM_CURRENT_UA				180000
#define SW_RECHARGE_COUNT				3
#define JEITA_POLL_MS					5000
/* clang-format on */

enum charger_status {
	TRICKLE_CHARGE = 0,
	PRE_CHARGE,
	FAST_CHARGE,
	FULLON_CHARGE,
	TAPER_CHARGE,
	TERMINATE_CHARGE,
	INHIBIT_CHARGE,
	DISABLE_CHARGE,
};

struct smb_init_register {
	u16 addr;
	u8 mask;
	u8 val;
};

/*
 * Soft JEITA over the external gauge: temp in 0.1degC, fv/fcc applied
 * through the JEITA vote, zones 0/7 hard-disable charging. The cool band
 * raises the current back to the design value while the cell is still
 * below 4.18V and tapers above it.
 */
struct smb_jeita_zone {
	int temp_min;		/* inclusive, 0.1degC */
	int temp_max;		/* exclusive, 0.1degC */
	int fv_mv;
	int fcc_ua;
	int fcc_ua_below_4v18;
	int vsw_mv;		/* soft full threshold, 0 = charging forbidden */
	const char *name;
};

static const struct smb_jeita_zone smb_jeita_zones[] = {
	{ .temp_min = INT_MIN,  .temp_max = -200, .fv_mv = 0,    .fcc_ua = 0,
	  .fcc_ua_below_4v18 = 0,       .vsw_mv = 0,    .name = "cold" },
	{ .temp_min = -200,     .temp_max = 0,    .fv_mv = 3980, .fcc_ua = 330000,
	  .fcc_ua_below_4v18 = 330000,  .vsw_mv = 3930, .name = "cold_charge" },
	{ .temp_min = 0,        .temp_max = 500,  .fv_mv = 4385, .fcc_ua = 510000,
	  .fcc_ua_below_4v18 = 510000,  .vsw_mv = 4320, .name = "little_cold" },
	{ .temp_min = 500,      .temp_max = 1200, .fv_mv = 4385, .fcc_ua = 1620000,
	  .fcc_ua_below_4v18 = 2200000, .vsw_mv = 4320, .name = "cool" },
	{ .temp_min = 1200,     .temp_max = 1600, .fv_mv = 4385, .fcc_ua = 2200000,
	  .fcc_ua_below_4v18 = 2200000, .vsw_mv = 4320, .name = "little_cool" },
	{ .temp_min = 1600,     .temp_max = 4800, .fv_mv = 4385, .fcc_ua = 2200000,
	  .fcc_ua_below_4v18 = 2200000, .vsw_mv = 4320, .name = "normal" },
	{ .temp_min = 4800,     .temp_max = 5300, .fv_mv = 4130, .fcc_ua = 850000,
	  .fcc_ua_below_4v18 = 850000,  .vsw_mv = 4080, .name = "warm" },
	{ .temp_min = 5300,     .temp_max = INT_MAX, .fv_mv = 0,  .fcc_ua = 0,
	  .fcc_ua_below_4v18 = 0,       .vsw_mv = 0,    .name = "overheat" },
};

/**
 * struct smb_chip - smb chip structure
 * @dev:		Device reference for power_supply
 * @name:		The platform device name
 * @base:		Base address for smb registers
 * @regmap:		Register map
 * @batt_info:		Battery data from DT
 * @status_change_work: Worker to handle plug/unplug events
 * @cable_irq:		USB plugin IRQ
 * @wakeup_enabled:	If the cable IRQ will cause a wakeup
 * @usb_in_i_chan:	USB_IN current measurement channel
 * @usb_in_v_chan:	USB_IN voltage measurement channel
 * @chg_psy:		Charger power supply instance
 */
struct smb_chip {
	struct device *dev;
	const char *name;
	unsigned int base;
	struct regmap *regmap;
	struct power_supply_battery_info *batt_info;

	struct delayed_work status_change_work;
	int cable_irq;
	bool wakeup_enabled;

	struct iio_channel *usb_in_i_chan;
	struct iio_channel *usb_in_v_chan;
	struct iio_channel *chg_temp_chan;

	struct power_supply *chg_psy;

	/* ---- board configuration ---- */
	bool is_pm660;
	bool typec_port_linked;		/* DT qcom,typec-port present */
	struct gpio_desc *ship_gpio;
	struct gpio_desc *shortc_gpio;
	bool ship_mode_requested;
	bool shortc_fault;

	/* ---- multi-voter charge parameter aggregation ---- */
	struct mutex vote_lock;		/* votes + register application */
	bool icl_voted[SMBX_VOTER_MAX];
	int icl_ua[SMBX_VOTER_MAX];
	bool fcc_voted[SMBX_VOTER_MAX];
	int fcc_ua[SMBX_VOTER_MAX];
	bool fv_voted[SMBX_VOTER_MAX];
	int fv_uv[SMBX_VOTER_MAX];
	bool chg_disable_voted[SMBX_VOTER_MAX];
	bool suspend_voted[SMBX_VOTER_MAX];
	bool input_suspend;
	bool charging_enabled;

	/* ---- soft JEITA / soft full ---- */
	struct delayed_work jeita_work;
	int jeita_zone;
	bool sw_full;
	int sw_full_count;
	int recharge_count;
	int bat_ov_count;
	int preterm_count;
	bool last_status_full;
	struct power_supply *batt_psy;
	struct bq27xxx_device_info *bq_di;

	/* ---- userspace battery extension ---- */
	struct delayed_work ext_retry_work;
	bool ext_registered;

	/* ---- short circuit protection ---- */
	struct delayed_work shortc_work;

	/* ---- OTG boost (smb2-vbus) / VCONN (smb2-vconn) ---- */
	struct regulator_dev *vbus_rdev;
	struct regulator_dev *vconn_rdev;
	struct mutex otg_lock;
	bool otg_enabled;
};

static enum power_supply_property smb_properties[] = {
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

/* ---- register helpers ---- */

static int smb_read(struct smb_chip *chip, unsigned int addr, unsigned int *val)
{
	return regmap_read(chip->regmap, chip->base + addr, val);
}

static int smb_write(struct smb_chip *chip, unsigned int addr, unsigned int val)
{
	return regmap_write(chip->regmap, chip->base + addr, val);
}

static int smb_update_bits(struct smb_chip *chip, unsigned int addr,
			   unsigned int mask, unsigned int val)
{
	return regmap_update_bits(chip->regmap, chip->base + addr, mask, val);
}

/* ---- multi-voter aggregation ---- */

static int smb_apply_icl(struct smb_chip *chip, int ua)
{
	unsigned int val_raw;

	if (ua > 4800000)
		ua = 4800000;
	if (ua < 0)
		ua = 0;
	val_raw = ua / CURRENT_SCALE_FACTOR;

	return smb_write(chip, USBIN_CURRENT_LIMIT_CFG, val_raw);
}

static int smb_apply_fcc(struct smb_chip *chip, int ua)
{
	unsigned int val_raw;

	if (ua < 0)
		ua = 0;
	if (ua > 4500000)
		ua = 4500000;
	val_raw = ua / CURRENT_SCALE_FACTOR;

	return smb_update_bits(chip, FAST_CHARGE_CURRENT_CFG,
			       FAST_CHARGE_CURRENT_SETTING_MASK, val_raw);
}

/* Vendor grid: 3487500uV + 7500uV*n, integer division matches the vendor
 * setter (4385mV lands on the 4380mV grid point, no +1 overshoot). */
static int smb_apply_fv(struct smb_chip *chip, int uv)
{
	int val_raw;

	if (uv < 3487500)
		uv = 3487500;
	if (uv > 4920000)
		uv = 4920000;
	val_raw = (uv - 3487500) / 7500;

	return smb_update_bits(chip, FLOAT_VOLTAGE_CFG,
			       FLOAT_VOLTAGE_SETTING_MASK, val_raw);
}

static bool smb_charge_allowed(struct smb_chip *chip)
{
	bool chg_en = true;
	int i;

	for (i = 0; i < SMBX_VOTER_MAX; i++)
		if (chip->chg_disable_voted[i])
			chg_en = false;

	return chg_en && !chip->sw_full && !chip->shortc_fault;
}

static int smb_apply_votes(struct smb_chip *chip)
{
	bool suspend = chip->input_suspend;
	int icl = INT_MAX, fcc = INT_MAX, fv = INT_MAX;
	int i, rc;

	for (i = 0; i < SMBX_VOTER_MAX; i++) {
		if (chip->icl_voted[i])
			icl = min(icl, chip->icl_ua[i]);
		if (chip->fcc_voted[i])
			fcc = min(fcc, chip->fcc_ua[i]);
		if (chip->fv_voted[i])
			fv = min(fv, chip->fv_uv[i]);
		if (chip->suspend_voted[i])
			suspend = true;
	}

	if (icl != INT_MAX) {
		rc = smb_apply_icl(chip, icl);
		if (rc < 0)
			return rc;
	}
	if (fcc != INT_MAX) {
		rc = smb_apply_fcc(chip, fcc);
		if (rc < 0)
			return rc;
	}
	if (fv != INT_MAX) {
		rc = smb_apply_fv(chip, fv);
		if (rc < 0)
			return rc;
	}

	rc = smb_update_bits(chip, CHARGING_ENABLE_CMD, CHARGING_ENABLE_CMD_BIT,
			     smb_charge_allowed(chip) ?
			     CHARGING_ENABLE_CMD_BIT : 0);
	if (rc < 0)
		return rc;

	return smb_update_bits(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT,
			       suspend ? USBIN_SUSPEND_BIT : 0);
}

static int smb_vote_icl(struct smb_chip *chip, unsigned int voter,
			bool enabled, int ua)
{
	guard(mutex)(&chip->vote_lock);
	chip->icl_voted[voter] = enabled;
	if (enabled)
		chip->icl_ua[voter] = ua;
	return smb_apply_votes(chip);
}

static int smb_vote_chg_disable(struct smb_chip *chip, unsigned int voter,
				bool disable)
{
	guard(mutex)(&chip->vote_lock);
	chip->chg_disable_voted[voter] = disable;
	return smb_apply_votes(chip);
}

static int smb_vote_suspend(struct smb_chip *chip, unsigned int voter,
			    bool suspend)
{
	guard(mutex)(&chip->vote_lock);
	chip->suspend_voted[voter] = suspend;
	return smb_apply_votes(chip);
}

/* JEITA owns FCC/FV as paired votes */
static int smb_vote_jeita(struct smb_chip *chip, bool enabled, int fcc_ua,
			  int fv_uv)
{
	guard(mutex)(&chip->vote_lock);
	chip->fcc_voted[SMBX_VOTER_JEITA] = enabled;
	chip->fv_voted[SMBX_VOTER_JEITA] = enabled;
	if (enabled) {
		chip->fcc_ua[SMBX_VOTER_JEITA] = fcc_ua;
		chip->fv_uv[SMBX_VOTER_JEITA] = fv_uv;
	}
	return smb_apply_votes(chip);
}

/* ---- property reads ---- */

static int smb_get_prop_usb_online(struct smb_chip *chip, int *val)
{
	unsigned int stat;
	int rc;

	rc = smb_read(chip, POWER_PATH_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read power path status: %d\n", rc);
		return rc;
	}

	*val = (stat & P_PATH_USE_USBIN_BIT) &&
	       (stat & P_PATH_VALID_INPUT_POWER_SOURCE_STS_BIT);
	return 0;
}

/*
 * Qualcomm "automatic power source detection" aka APSD
 * tells us what type of charger we're connected to.
 */
static int smb_apsd_get_charger_type(struct smb_chip *chip, int *val)
{
	unsigned int apsd_stat, stat;
	int usb_online = 0;
	int rc;

	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		*val = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		return rc;
	}

	rc = smb_read(chip, APSD_STATUS, &apsd_stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd status, rc = %d", rc);
		return rc;
	}
	if (!(apsd_stat & APSD_DTC_STATUS_DONE_BIT)) {
		dev_dbg(chip->dev, "Apsd not ready");
		return -EAGAIN;
	}

	rc = smb_read(chip, APSD_RESULT_STATUS, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read apsd result, rc = %d", rc);
		return rc;
	}

	stat &= APSD_RESULT_STATUS_MASK;

	if (stat & CDP_CHARGER_BIT)
		*val = POWER_SUPPLY_USB_TYPE_CDP;
	else if (stat & (DCP_CHARGER_BIT | OCP_CHARGER_BIT | FLOAT_CHARGER_BIT))
		*val = POWER_SUPPLY_USB_TYPE_DCP;
	else /* SDP_CHARGER_BIT (or others) */
		*val = POWER_SUPPLY_USB_TYPE_SDP;

	return 0;
}

static int smb_get_prop_status(struct smb_chip *chip, int *val)
{
	unsigned char stat[2];
	int usb_online = 0;
	int rc;

	rc = smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		*val = POWER_SUPPLY_STATUS_DISCHARGING;
		return rc;
	}

	rc = regmap_bulk_read(chip->regmap,
			      chip->base + BATTERY_CHARGER_STATUS_1, &stat, 2);
	if (rc < 0) {
		dev_err(chip->dev, "Failed to read charging status ret=%d\n",
			rc);
		return rc;
	}

	if (stat[1] & CHARGER_ERROR_STATUS_BAT_OV_BIT) {
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	}

	stat[0] = stat[0] & BATTERY_CHARGER_STATUS_MASK;

	switch (stat[0]) {
	case TRICKLE_CHARGE:
	case PRE_CHARGE:
	case FAST_CHARGE:
	case FULLON_CHARGE:
	case TAPER_CHARGE:
		*val = POWER_SUPPLY_STATUS_CHARGING;
		return rc;
	case DISABLE_CHARGE:
		*val = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return rc;
	case TERMINATE_CHARGE:
	case INHIBIT_CHARGE:
		*val = POWER_SUPPLY_STATUS_FULL;
		return rc;
	default:
		*val = POWER_SUPPLY_STATUS_UNKNOWN;
		return rc;
	}
}

static inline int smb_get_current_limit(struct smb_chip *chip,
					unsigned int *val)
{
	int rc = smb_read(chip, ICL_STATUS, val);

	if (rc >= 0)
		*val *= CURRENT_SCALE_FACTOR;
	return rc;
}

static void smb_status_change_work(struct work_struct *work);

static void smb_status_change_work(struct work_struct *work)
{
	unsigned int charger_type, current_ua;
	int usb_online = 0;
	int count, rc;
	struct smb_chip *chip;

	chip = container_of(work, struct smb_chip, status_change_work.work);

	smb_get_prop_usb_online(chip, &usb_online);
	if (!usb_online) {
		/* unplug: drop the APSD vote, stop the JEITA monitor */
		smb_vote_icl(chip, SMBX_VOTER_APSD, false, 0);
		cancel_delayed_work_sync(&chip->jeita_work);
		power_supply_changed(chip->chg_psy);
		return;
	}

	for (count = 0; count < 3; count++) {
		dev_dbg(chip->dev, "get charger type retry %d\n", count);
		rc = smb_apsd_get_charger_type(chip, &charger_type);
		if (rc != -EAGAIN)
			break;
		msleep(100);
	}

	if (rc < 0 && rc != -EAGAIN) {
		dev_err(chip->dev, "get charger type failed: %d\n", rc);
		return;
	}

	if (rc < 0) {
		smb_update_bits(chip, CMD_APSD, APSD_RERUN_BIT, APSD_RERUN_BIT);
		schedule_delayed_work(&chip->status_change_work,
				      msecs_to_jiffies(1000));
		dev_dbg(chip->dev, "get charger type failed, rerun apsd\n");
		return;
	}

	switch (charger_type) {
	case POWER_SUPPLY_USB_TYPE_CDP:
		current_ua = CDP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_DCP:
		/* Full-wall DCP: honour the battery design current. */
		current_ua = chip->is_pm660 ? 2000000 : DCP_CURRENT_UA;
		break;
	case POWER_SUPPLY_USB_TYPE_SDP:
	default:
		current_ua = SDP_CURRENT_UA;
		break;
	}

	smb_vote_icl(chip, SMBX_VOTER_APSD, true, current_ua);
	/* JEITA monitor runs while a charger stays attached. */
	schedule_delayed_work(&chip->jeita_work, 0);
	power_supply_changed(chip->chg_psy);
}

static int smb_get_iio_chan(struct smb_chip *chip, struct iio_channel *chan,
			    int *val)
{
	int rc;
	union power_supply_propval status;

	rc = power_supply_get_property(chip->chg_psy, POWER_SUPPLY_PROP_STATUS,
				       &status);
	if (rc < 0 || status.intval != POWER_SUPPLY_STATUS_CHARGING) {
		*val = 0;
		return 0;
	}

	if (IS_ERR(chan)) {
		dev_err(chip->dev, "Failed to chan, err = %li", PTR_ERR(chan));
		return PTR_ERR(chan);
	}

	return iio_read_channel_processed(chan, val);
}

static int smb_get_prop_health(struct smb_chip *chip, int *val)
{
	int rc;
	unsigned int stat;

	rc = smb_read(chip, BATTERY_CHARGER_STATUS_2, &stat);
	if (rc < 0) {
		dev_err(chip->dev, "Couldn't read charger status rc=%d\n", rc);
		return rc;
	}

	/* Bitwise priority: concurrent flags must not fall through to GOOD. */
	if (stat & CHARGER_ERROR_STATUS_BAT_OV_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (stat & BAT_TEMP_STATUS_TOO_HOT_BIT)
		*val = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (stat & BAT_TEMP_STATUS_TOO_COLD_BIT)
		*val = POWER_SUPPLY_HEALTH_COLD;
	else if (stat & BAT_TEMP_STATUS_HOT_SOFT_LIMIT_BIT)
		*val = POWER_SUPPLY_HEALTH_WARM;
	else if (stat & BAT_TEMP_STATUS_COLD_SOFT_LIMIT_BIT)
		*val = POWER_SUPPLY_HEALTH_COOL;
	else if (chip->shortc_fault)
		*val = POWER_SUPPLY_HEALTH_DEAD;
	else if (chip->jeita_zone == 7)
		*val = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (chip->jeita_zone == 1)
		*val = POWER_SUPPLY_HEALTH_COLD;
	else
		*val = POWER_SUPPLY_HEALTH_GOOD;

	return 0;
}

static int smb_get_property(struct power_supply *psy,
			    enum power_supply_property psp,
			    union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Qualcomm";
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = chip->name;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_get_current_limit(chip, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_i_chan,
					&val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return smb_get_iio_chan(chip, chip->usb_in_v_chan,
					&val->intval);
	case POWER_SUPPLY_PROP_ONLINE:
		return smb_get_prop_usb_online(chip, &val->intval);
	case POWER_SUPPLY_PROP_STATUS:
		return smb_get_prop_status(chip, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		return smb_get_prop_health(chip, &val->intval);
	case POWER_SUPPLY_PROP_USB_TYPE:
		return smb_apsd_get_charger_type(chip, &val->intval);
	default:
		dev_err(chip->dev, "invalid property: %d\n", psp);
		return -EINVAL;
	}
}

static int smb_set_property(struct power_supply *psy,
			    enum power_supply_property psp,
			    const union power_supply_propval *val)
{
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		/* charging requested, anything else suspends the input */
		return smb_vote_suspend(chip, SMBX_VOTER_USER,
					val->intval != POWER_SUPPLY_STATUS_CHARGING);
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return smb_vote_icl(chip, SMBX_VOTER_APSD, val->intval > 0,
				    val->intval);
	default:
		dev_err(chip->dev, "No setter for property: %d\n", psp);
		return -EINVAL;
	}
}

static int smb_property_is_writable(struct power_supply *psy,
				    enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		return 1;
	default:
		return 0;
	}
}

static irqreturn_t smb_handle_batt_overvoltage(int irq, void *data)
{
	struct smb_chip *chip = data;
	unsigned int status;

	smb_read(chip, BATTERY_CHARGER_STATUS_2, &status);

	if (status & CHARGER_ERROR_STATUS_BAT_OV_BIT) {
		/* The hardware stops charging automatically */
		dev_err(chip->dev, "battery overvoltage detected\n");
		power_supply_changed(chip->chg_psy);
	}

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usbin_overvoltage(int irq, void *data)
{
	struct smb_chip *chip = data;
	unsigned int status;

	smb_read(chip, INT_RT_STS, &status);

	if (status & USBIN_OV_RT_STS_BIT) {
		/* The PMIC suspends USBIN on its own; surface the event. */
		dev_err(chip->dev, "usbin overvoltage detected\n");
		power_supply_changed(chip->chg_psy);
	}

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_otg_overcurrent(int irq, void *data)
{
	struct smb_chip *chip = data;

	dev_err(chip->dev, "OTG overcurrent, disabling boost\n");

	guard(mutex)(&chip->otg_lock);
	if (chip->otg_enabled) {
		smb_write(chip, OTG_CMD, 0);
		chip->otg_enabled = false;
	}
	power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_plugin(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	schedule_delayed_work(&chip->status_change_work,
			      msecs_to_jiffies(1500));

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_usb_icl_change(int irq, void *data)
{
	struct smb_chip *chip = data;

	power_supply_changed(chip->chg_psy);

	return IRQ_HANDLED;
}

static irqreturn_t smb_handle_wdog_bark(int irq, void *data)
{
	struct smb_chip *chip = data;
	int rc;

	power_supply_changed(chip->chg_psy);

	rc = smb_write(chip, BARK_BITE_WDOG_PET, BARK_BITE_WDOG_PET_BIT);
	if (rc < 0)
		dev_err(chip->dev, "Couldn't pet the dog rc=%d\n", rc);

	return IRQ_HANDLED;
}

static const struct power_supply_desc smb_psy_desc = {
	.name = "pmi8998_charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN),
	.properties = smb_properties,
	.num_properties = ARRAY_SIZE(smb_properties),
	.get_property = smb_get_property,
	.set_property = smb_set_property,
	.property_is_writeable = smb_property_is_writable,
};

/* Init sequence derived from vendor downstream driver */
static const struct smb_init_register smb_init_seq[] = {
	{ .addr = AICL_RERUN_TIME_CFG, .mask = AICL_RERUN_TIME_MASK, .val = 0 },
	/*
	 * Disable Type-C factory mode and stay in Attached.SRC state when VCONN
	 * over-current happens
	 */
	{ .addr = TYPE_C_CFG,
	  .mask = FACTORY_MODE_DETECTION_EN_BIT | VCONN_OC_CFG_BIT,
	  .val = 0 },
	/* Configure VBUS for software control */
	{ .addr = OTG_CFG, .mask = OTG_EN_SRC_CFG_BIT, .val = 0 },
	/*
	 * Use VBAT to determine the recharge threshold when battery is full
	 * rather than the state of charge.
	 */
	{ .addr = FG_UPDATE_CFG_2_SEL,
	  .mask = SOC_LT_CHG_RECHARGE_THRESH_SEL_BIT |
		  VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT,
	  .val = VBT_LT_CHG_RECHARGE_THRESH_SEL_BIT },
	/* Enable charging */
	{ .addr = USBIN_OPTIONS_1_CFG, .mask = HVDCP_EN_BIT, .val = 0 },
	{ .addr = CHARGING_ENABLE_CMD,
	  .mask = CHARGING_ENABLE_CMD_BIT,
	  .val = CHARGING_ENABLE_CMD_BIT },
	/*
	 * Match downstream defaults
	 * CHG_EN_SRC_BIT - charger enable is controlled by software
	 * CHG_EN_POLARITY_BIT - polarity of charge enable pin when in HW control
	 *                       pulled low on OnePlus 6 and SHIFT6mq
	 * PRETOFAST_TRANSITION_CFG_BIT -
	 * BAT_OV_ECC_BIT -
	 * I_TERM_BIT - Current termination ?? 0 = enabled
	 * AUTO_RECHG_BIT - Enable automatic recharge when battery is full
	 *                  0 = enabled
	 * EN_ANALOG_DROP_IN_VBATT_BIT
	 * CHARGER_INHIBIT_BIT - Inhibit charging based on battery voltage
	 *                       instead of ??
	 */
	{ .addr = CHGR_CFG2,
	  .mask = CHG_EN_SRC_BIT | CHG_EN_POLARITY_BIT |
		  PRETOFAST_TRANSITION_CFG_BIT | BAT_OV_ECC_BIT | I_TERM_BIT |
		  AUTO_RECHG_BIT | EN_ANALOG_DROP_IN_VBATT_BIT |
		  CHARGER_INHIBIT_BIT,
	  .val = CHARGER_INHIBIT_BIT },
	/* STAT pin software override, match downstream. Parallel charging? */
	{ .addr = STAT_CFG,
	  .mask = STAT_SW_OVERRIDE_CFG_BIT,
	  .val = STAT_SW_OVERRIDE_CFG_BIT },
	/* Set the default SDP charger type to a 500ma USB 2.0 port */
	{ .addr = USBIN_ICL_OPTIONS,
	  .mask = USB51_MODE_BIT | USBIN_MODE_CHG_BIT,
	  .val = USB51_MODE_BIT },
	/* Disable watchdog */
	{ .addr = SNARL_BARK_BITE_WD_CFG, .mask = 0xff, .val = 0 },
	{ .addr = WD_CFG,
	  .mask = WATCHDOG_TRIGGER_AFP_EN_BIT | WDOG_TIMER_EN_ON_PLUGIN_BIT |
		  BARK_WDOG_INT_EN_BIT,
	  .val = 0 },
	/* These bits aren't documented anywhere */
	{ .addr = USBIN_5V_AICL_THRESHOLD_CFG,
	  .mask = USBIN_5V_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	{ .addr = USBIN_CONT_AICL_THRESHOLD_CFG,
	  .mask = USBIN_CONT_AICL_THRESHOLD_CFG_MASK,
	  .val = 0x3 },
	/*
	 * Enable Automatic Input Current Limit, this will slowly ramp up the current
	 * When connected to a wall charger, and automatically stop when it detects
	 * the charger current limit (voltage drop?) or it reaches the programmed limit.
	 */
	{ .addr = USBIN_AICL_OPTIONS_CFG,
	  .mask = USBIN_AICL_START_AT_MAX_BIT | USBIN_AICL_ADC_EN_BIT |
		  USBIN_AICL_EN_BIT | SUSPEND_ON_COLLAPSE_USBIN_BIT |
		  USBIN_HV_COLLAPSE_RESPONSE_BIT |
		  USBIN_LV_COLLAPSE_RESPONSE_BIT,
	  .val = USBIN_HV_COLLAPSE_RESPONSE_BIT |
		 USBIN_LV_COLLAPSE_RESPONSE_BIT | USBIN_AICL_EN_BIT },
	/*
	 * Set pre charge current to default, the OnePlus 6 bootloader
	 * sets this very conservatively.
	 */
	{ .addr = PRE_CHARGE_CURRENT_CFG,
	  .mask = PRE_CHARGE_CURRENT_SETTING_MASK,
	  .val = 500000 / CURRENT_SCALE_FACTOR },
	/*
	 * This overrides all of the current limit options exposed to userspace
	 * and prevents the device from pulling more than ~1A. This is done
	 * to minimise potential fire hazard risks.
	 */
	{ .addr = FAST_CHARGE_CURRENT_CFG,
	  .mask = FAST_CHARGE_CURRENT_SETTING_MASK,
	  .val = 1000000 / CURRENT_SCALE_FACTOR },
};

/*
 * PM660 external-gauge board cluster: move termination and recharge fully to
 * software and apply the remaining vendor tweaks, mirroring the vendor
 * post-init sequence.
 */
static const struct smb_init_register smb_pm660_ext_seq[] = {
	/* VBUS adapter allowance: 5V only */
	{ .addr = USBIN_ADAPTER_ALLOW_CFG,
	  .mask = USBIN_ADAPTER_ALLOW_MASK, .val = 0x0 },
	/* charge termination moved to software (external gauge decides) */
	{ .addr = FG_UPDATE_CFG_2_SEL,
	  .mask = IBT_LT_CHG_TERM_THRESH_SEL_BIT, .val = 1 },
	{ .addr = CHGR_CFG2, .mask = I_TERM_BIT, .val = 1 },
	/* simulated termination fallback 150..180mA */
	{ .addr = TCCC_CHARGE_CURRENT_TERMINATION_CFG,
	  .mask = TCCC_CHARGE_CURRENT_TERMINATION_SETTING_MASK, .val = 3 },
	{ .addr = CHARGER_ENABLE_CFG, .mask = CHG_ENB_TIMEOUT_SETTING_BIT,
	  .val = 0 },
	{ .addr = CFG_REG, .mask = CFG_REG_CUSTOM_MASK, .val = 0 },
	/* battery UVLO threshold to the highest bin */
	{ .addr = 0x151, .mask = GENMASK(1, 0), .val = 0x3 },
	/* AICL collapse response on both legs */
	{ .addr = USBIN_AICL_OPTIONS_CFG, .mask = GENMASK(1, 0),
	  .val = GENMASK(1, 0) },
	/* shorter DCD timeout */
	{ .addr = USBIN_OPTIONS_2_CFG, .mask = DCD_TIMEOUT_SEL_BIT, .val = 0 },
	/* thermal regulation source: none (the external gauge drives JEITA) */
	{ .addr = THERMREG_SRC_CFG, .mask = THERMREG_SRC_CFG_MASK, .val = 0 },
	{ .addr = USBIN_LOAD_CFG, .mask = GENMASK(1, 0), .val = GENMASK(1, 0) },
};

static int smb_init_hw(struct smb_chip *chip)
{
	int rc, i;

	for (i = 0; i < ARRAY_SIZE(smb_init_seq); i++) {
		dev_dbg(chip->dev, "%d: Writing 0x%02x to 0x%02x\n", i,
			smb_init_seq[i].val, smb_init_seq[i].addr);
		rc = regmap_update_bits(chip->regmap,
					chip->base + smb_init_seq[i].addr,
					smb_init_seq[i].mask,
					smb_init_seq[i].val);
		if (rc < 0)
			return dev_err_probe(chip->dev, rc,
					     "%s: init command %d failed\n",
					     __func__, i);
	}

	/*
	 * The Type-C power role belongs to the dedicated port driver; only
	 * keep the upstream UFP default when no port is bound.
	 */
	if (!chip->typec_port_linked) {
		rc = regmap_update_bits(chip->regmap,
					chip->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
					TYPEC_POWER_ROLE_CMD_MASK |
					VCONN_EN_SRC_BIT | VCONN_EN_VALUE_BIT,
					VCONN_EN_SRC_BIT);
		if (rc < 0)
			return rc;
	}

	if (chip->is_pm660) {
		for (i = 0; i < ARRAY_SIZE(smb_pm660_ext_seq); i++) {
			rc = regmap_update_bits(chip->regmap,
						chip->base + smb_pm660_ext_seq[i].addr,
						smb_pm660_ext_seq[i].mask,
						smb_pm660_ext_seq[i].val);
			if (rc < 0)
				return dev_err_probe(chip->dev, rc,
						     "%s: ext init %d failed\n",
						     __func__, i);
		}
	}

	return 0;
}

static int smb_init_irq(struct smb_chip *chip, int *irq, const char *name,
			irqreturn_t (*handler)(int irq, void *data),
			unsigned long flags)
{
	int irqnum;
	int rc;

	irqnum = platform_get_irq_byname(to_platform_device(chip->dev), name);
	if (irqnum < 0)
		return irqnum;

	rc = devm_request_threaded_irq(chip->dev, irqnum, NULL, handler,
				       flags | IRQF_ONESHOT, name, chip);
	if (rc < 0)
		return rc;

	if (irq)
		*irq = irqnum;

	return 0;
}

/* ---- soft JEITA / soft full worker ---- */

static int smb_batt_read(struct smb_chip *chip, int psp, int *out)
{
	union power_supply_propval val = { 0, };
	int rc;

	if (!chip->batt_psy)
		return -ENODEV;

	rc = power_supply_get_property(chip->batt_psy, psp, &val);
	if (rc < 0)
		return rc;

	*out = val.intval;
	return 0;
}

static int smb_jeita_pick_zone(int temp)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(smb_jeita_zones); i++) {
		if (temp >= smb_jeita_zones[i].temp_min &&
		    temp < smb_jeita_zones[i].temp_max)
			return i;
	}
	return 5;
}

/* Mirror aggregate state into the gauge STATUS derivation. */
static void smb_push_status_hint(struct smb_chip *chip)
{
	int hint = -1;

	if (!chip->bq_di)
		return;

	if (chip->sw_full)
		hint = POWER_SUPPLY_STATUS_FULL;
	else if (chip->chg_disable_voted[SMBX_VOTER_USER] ||
		 chip->input_suspend || chip->shortc_fault)
		hint = POWER_SUPPLY_STATUS_NOT_CHARGING;

	bq27xxx_battery_set_status_hint(chip->bq_di, hint);
}

static void smb_jeita_work(struct work_struct *work)
{
	struct smb_chip *chip = container_of(work, struct smb_chip,
					     jeita_work.work);
	const struct smb_jeita_zone *zone;
	bool was_full = chip->sw_full;
	unsigned int status;
	int online = 0;
	int vbat_uv = 0, ibat_ua = 0, temp = 0, usbin_uv = 0;
	int new_zone, fcc_ua, rc;

	rc = smb_get_prop_usb_online(chip, &online);
	if (rc < 0 || !online)
		return;	/* unplugged: worker stops until the next plugin */

	/* VBUS overvoltage software guard (5V-only board) */
	if (!IS_ERR(chip->usb_in_v_chan) &&
	    iio_read_channel_processed(chip->usb_in_v_chan, &usbin_uv) >= 0 &&
	    usbin_uv > PM660_HV_THRESHOLD_UV) {
		dev_crit(chip->dev, "VBUS %duV above the 5V-only hard limit, suspending input\n",
			 usbin_uv);
		smb_vote_suspend(chip, SMBX_VOTER_JEITA, true);
		power_supply_changed(chip->chg_psy);
		return;
	}
	smb_vote_suspend(chip, SMBX_VOTER_JEITA, false);

	if (smb_batt_read(chip, POWER_SUPPLY_PROP_TEMP, &temp) < 0 ||
	    smb_batt_read(chip, POWER_SUPPLY_PROP_VOLTAGE_NOW, &vbat_uv) < 0 ||
	    smb_batt_read(chip, POWER_SUPPLY_PROP_CURRENT_NOW, &ibat_ua) < 0)
		goto rerun;

	/* hardware PRE_TERM latch self-heal, vendor monitor style */
	rc = smb_read(chip, BATTERY_CHARGER_STATUS_8, &status);
	if (rc >= 0 && (status & PRE_TERM_BIT)) {
		if (++chip->preterm_count >= 3) {
			chip->preterm_count = 0;
			dev_err(chip->dev, "PRE_TERM latch, pulsing USBIN suspend\n");
			smb_update_bits(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT,
					USBIN_SUSPEND_BIT);
			msleep(50);
			smb_update_bits(chip, USBIN_CMD_IL, USBIN_SUSPEND_BIT, 0);
			msleep(10);
			smb_update_bits(chip, CMD_HVDCP_2, RESTART_AICL_BIT,
					RESTART_AICL_BIT);
		}
	} else {
		chip->preterm_count = 0;
	}

	new_zone = smb_jeita_pick_zone(temp);
	if (new_zone != chip->jeita_zone) {
		dev_info(chip->dev, "JEITA zone %s -> %s (t=%d.%dC)\n",
			 smb_jeita_zones[chip->jeita_zone].name,
			 smb_jeita_zones[new_zone].name,
			 temp / 10, abs(temp % 10));
		chip->jeita_zone = new_zone;
		chip->sw_full = false;
		chip->sw_full_count = 0;
		chip->recharge_count = 0;
		chip->bat_ov_count = 0;
	}

	zone = &smb_jeita_zones[chip->jeita_zone];
	if (zone->vsw_mv == 0) {
		/* forbidden band: no charge, no soft-full bookkeeping */
		smb_vote_jeita(chip, false, 0, 0);
		smb_vote_chg_disable(chip, SMBX_VOTER_JEITA, true);
		goto rerun;
	}

	fcc_ua = zone->fcc_ua;
	if (chip->jeita_zone == 3 && vbat_uv < 4180000)
		fcc_ua = zone->fcc_ua_below_4v18;

	smb_vote_jeita(chip, true, fcc_ua, zone->fv_mv * 1000);
	if (chip->chg_disable_voted[SMBX_VOTER_JEITA] && !chip->sw_full)
		smb_vote_chg_disable(chip, SMBX_VOTER_JEITA, false);

	/* soft full: Vbat above Vsw and the tail current inside the window */
	if (!chip->sw_full) {
		if (vbat_uv >= zone->vsw_mv * 1000 &&
		    ibat_ua >= 0 && ibat_ua <= SW_TERM_CURRENT_UA) {
			if (++chip->sw_full_count >= SW_FULL_SAMPLE_COUNT) {
				chip->sw_full = true;
				dev_info(chip->dev,
					 "soft full at %duV/%duA, stopping charge\n",
					 vbat_uv, ibat_ua);
			}
		} else {
			chip->sw_full_count = 0;
		}
	} else if (vbat_uv < (zone->fv_mv - 100) * 1000) {
		if (++chip->recharge_count >= SW_RECHARGE_COUNT) {
			chip->recharge_count = 0;
			chip->sw_full = false;
			dev_info(chip->dev, "recharge at %duV\n", vbat_uv);
		}
	} else {
		chip->recharge_count = 0;
	}

	/* battery overvoltage backstop: Vfloat+10mV for 3 samples */
	if (vbat_uv > (zone->fv_mv + 10) * 1000) {
		if (++chip->bat_ov_count >= 3) {
			chip->bat_ov_count = 0;
			dev_crit(chip->dev, "battery %duV above float+10mV, forcing charge off\n",
				 vbat_uv);
			smb_vote_chg_disable(chip, SMBX_VOTER_JEITA, true);
		}
	} else {
		chip->bat_ov_count = 0;
	}

	if (chip->sw_full != was_full) {
		smb_push_status_hint(chip);
		power_supply_changed(chip->chg_psy);
	}

rerun:
	schedule_delayed_work(&chip->jeita_work, msecs_to_jiffies(JEITA_POLL_MS));
}

/* ---- smb2-vbus (OTG 5V) regulator with soft-start workaround ---- */

static const unsigned int otg_wa_levels_ua[OTG_WA_LEVELS_MAX] = {
	500000, 750000, 1000000, 1500000
};

static int smb_vbus_enable(struct regulator_dev *rdev)
{
	struct smb_chip *chip = rdev_get_drvdata(rdev);
	unsigned int stat;
	int i, retry, delay, rc;

	guard(mutex)(&chip->otg_lock);
	if (chip->otg_enabled)
		return 0;

	/* halt 1-in-8 mode: keeps the boost from browning out the input */
	rc = smb_update_bits(chip, OTG_ENG_OTG_CFG,
			     ENG_BUCKBOOST_HALT1_8_MODE_BIT,
			     ENG_BUCKBOOST_HALT1_8_MODE_BIT);
	if (rc < 0)
		return rc;

	/*
	 * Vendor soft-start workaround: ramp the boost through increasing
	 * current limits and poll for soft-start completion at each rung.
	 */
	for (i = 0; i < OTG_WA_LEVELS_MAX; i++) {
		rc = smb_update_bits(chip, OTG_CURRENT_LIMIT_CFG,
				     OTG_CURRENT_LIMIT_MASK,
				     otg_wa_levels_ua[i] / OTG_CURRENT_LIMIT_STEP_UA);
		if (rc < 0)
			return rc;

		rc = smb_write(chip, OTG_CMD, OTG_EN_BIT);
		if (rc < 0)
			return rc;

		delay = OTG_WA_MIN_DELAY_US;
		for (retry = 0; retry < OTG_WA_RETRY_MAX; retry++) {
			usleep_range(delay, delay + 100);
			rc = smb_read(chip, OTG_STATUS, &stat);
			if (rc < 0)
				goto err_disable;

			if ((stat & OTG_STATE_MASK) == OTG_STATE_ENABLED)
				break;
			if (retry > 5)
				delay = OTG_WA_MAX_DELAY_US;
		}

		if (retry < OTG_WA_RETRY_MAX) {
			chip->otg_enabled = true;
			return 0;
		}

		smb_write(chip, OTG_CMD, 0);
	}

	return -EINVAL;

err_disable:
	smb_write(chip, OTG_CMD, 0);
	return rc;
}

static int smb_vbus_disable(struct regulator_dev *rdev)
{
	struct smb_chip *chip = rdev_get_drvdata(rdev);

	guard(mutex)(&chip->otg_lock);
	if (!chip->otg_enabled)
		return 0;

	/* park the current limit at the minimum rung before cutting the cmd */
	smb_update_bits(chip, OTG_CURRENT_LIMIT_CFG, OTG_CURRENT_LIMIT_MASK,
			1);
	smb_write(chip, OTG_CMD, 0);
	chip->otg_enabled = false;

	return 0;
}

static int smb_vbus_is_enabled(struct regulator_dev *rdev)
{
	struct smb_chip *chip = rdev_get_drvdata(rdev);

	return chip->otg_enabled;
}

static const struct regulator_ops smb_vbus_ops = {
	.enable = smb_vbus_enable,
	.disable = smb_vbus_disable,
	.is_enabled = smb_vbus_is_enabled,
};

static int smb_vconn_enable(struct regulator_dev *rdev)
{
	struct smb_chip *chip = rdev_get_drvdata(rdev);

	return smb_update_bits(chip, TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
			       VCONN_EN_SRC_BIT | VCONN_EN_VALUE_BIT,
			       VCONN_EN_SRC_BIT | VCONN_EN_VALUE_BIT);
}

static int smb_vconn_disable(struct regulator_dev *rdev)
{
	struct smb_chip *chip = rdev_get_drvdata(rdev);

	return smb_update_bits(chip, TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
			       VCONN_EN_VALUE_BIT, 0);
}

static const struct regulator_ops smb_vconn_ops = {
	.enable = smb_vconn_enable,
	.disable = smb_vconn_disable,
};

/* The core keeps the descriptor pointer, so these must outlive probe.
 * VBUS boost for the host role is controlled by TCPM. */
static const struct regulator_desc smb_vbus_desc = {
	.name = "smb2-vbus",
	.of_match = of_match_ptr("smb2-vbus"),
	.supply_name = "usb-otg-in",
	.ops = &smb_vbus_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
};

static const struct regulator_desc smb_vconn_desc = {
	.name = "smb2-vconn",
	.of_match = of_match_ptr("smb2-vconn"),
	.ops = &smb_vconn_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
};

static int smb_register_regulators(struct smb_chip *chip)
{
	struct regulator_config config = { };

	config.dev = chip->dev;
	config.driver_data = chip;

	chip->vbus_rdev = devm_regulator_register(chip->dev, &smb_vbus_desc, &config);
	if (IS_ERR(chip->vbus_rdev))
		return dev_err_probe(chip->dev, PTR_ERR(chip->vbus_rdev),
				     "failed to register smb2-vbus\n");

	chip->vconn_rdev = devm_regulator_register(chip->dev, &smb_vconn_desc, &config);
	if (IS_ERR(chip->vconn_rdev))
		return dev_err_probe(chip->dev, PTR_ERR(chip->vconn_rdev),
				     "failed to register smb2-vconn\n");

	return 0;
}

/* ---- battery-side userspace contract ---- */

static int smb_batt_ext_get_property(struct power_supply *psy,
				     const struct power_supply_ext *ext,
				     void *data,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct smb_chip *chip = data;
	const struct smb_jeita_zone *zone;
	int online;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		if (chip->chg_disable_voted[SMBX_VOTER_VOOC])
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		else if (chip->icl_voted[SMBX_VOTER_TCPM] &&
			 chip->icl_ua[SMBX_VOTER_TCPM] >= 3000000)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		else if (smb_get_prop_usb_online(chip, &online) >= 0 && online)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_STANDARD;
		else
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		if (chip->suspend_voted[SMBX_VOTER_USER])
			val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE;
		else if (chip->chg_disable_voted[SMBX_VOTER_USER])
			val->intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		zone = &smb_jeita_zones[chip->jeita_zone];
		if (zone->fv_mv == 0)
			return -ENODATA;
		val->intval = zone->fv_mv * 1000;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		zone = &smb_jeita_zones[chip->jeita_zone];
		if (zone->fcc_ua == 0)
			return -ENODATA;
		val->intval = zone->fcc_ua;
		return 0;
	default:
		return -EINVAL;
	}
}

static int smb_batt_ext_set_property(struct power_supply *psy,
				     const struct power_supply_ext *ext,
				     void *data,
				     enum power_supply_property psp,
				     const union power_supply_propval *val)
{
	struct smb_chip *chip = data;
	int rc;

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		switch (val->intval) {
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO:
			chip->charging_enabled = true;
			chip->input_suspend = false;
			rc = smb_vote_suspend(chip, SMBX_VOTER_USER, false);
			if (rc < 0)
				return rc;
			rc = smb_vote_chg_disable(chip, SMBX_VOTER_USER, false);
			smb_push_status_hint(chip);
			return rc;
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
			chip->charging_enabled = false;
			rc = smb_vote_chg_disable(chip, SMBX_VOTER_USER, true);
			if (rc < 0)
				return rc;
			smb_push_status_hint(chip);
			power_supply_changed(psy);
			return 0;
		case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
			chip->input_suspend = true;
			rc = smb_vote_suspend(chip, SMBX_VOTER_USER, true);
			if (rc < 0)
				return rc;
			smb_push_status_hint(chip);
			power_supply_changed(psy);
			return 0;
		default:
			return -EINVAL;
		}
	default:
		return -EINVAL;
	}
}

static int smb_batt_ext_property_is_writeable(struct power_supply *psy,
					      const struct power_supply_ext *ext,
					      void *data,
					      enum power_supply_property psp)
{
	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		return 1;
	default:
		return 0;
	}
}

static const enum power_supply_property smb_batt_ext_props[] = {
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
};

static const struct power_supply_ext smb_batt_ext = {
	.name = "smbx-ext",
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE),
	.charge_types = BIT(POWER_SUPPLY_CHARGE_TYPE_STANDARD) |
			BIT(POWER_SUPPLY_CHARGE_TYPE_FAST),
	.properties = smb_batt_ext_props,
	.num_properties = ARRAY_SIZE(smb_batt_ext_props),
	.get_property = smb_batt_ext_get_property,
	.set_property = smb_batt_ext_set_property,
	.property_is_writeable = smb_batt_ext_property_is_writeable,
};

/* ---- battery sysfs control knobs ---- */

static ssize_t charging_enabled_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%d\n",
			  !chip->chg_disable_voted[SMBX_VOTER_USER] &&
			  !chip->input_suspend);
}

static ssize_t charging_enabled_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);
	bool enable;
	int rc;

	rc = kstrtobool(buf, &enable);
	if (rc < 0)
		return rc;

	if (enable) {
		rc = smb_vote_suspend(chip, SMBX_VOTER_USER, false);
		if (rc < 0)
			return rc;
		rc = smb_vote_chg_disable(chip, SMBX_VOTER_USER, false);
	} else {
		rc = smb_vote_chg_disable(chip, SMBX_VOTER_USER, true);
	}
	if (rc < 0)
		return rc;
	smb_push_status_hint(chip);
	power_supply_changed(psy);

	return count;
}

static ssize_t input_suspend_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%d\n", chip->input_suspend);
}

static ssize_t input_suspend_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);
	bool suspend;
	int rc;

	rc = kstrtobool(buf, &suspend);
	if (rc < 0)
		return rc;

	chip->input_suspend = suspend;
	rc = smb_vote_suspend(chip, SMBX_VOTER_USER, suspend);
	if (rc < 0)
		return rc;
	smb_push_status_hint(chip);
	power_supply_changed(psy);

	return count;
}

static ssize_t ship_mode_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%d\n", chip->ship_mode_requested);
}

static ssize_t ship_mode_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);
	unsigned int val;
	int i, rc;

	rc = kstrtouint(buf, 0, &val);
	if (rc < 0)
		return rc;
	if (val != 1)
		return -EINVAL;
	if (!chip->ship_gpio)
		return -ENODEV;

	chip->ship_mode_requested = true;
	for (i = 0; i < SHIP_MODE_PULSE_COUNT; i++) {
		gpiod_set_value_cansleep(chip->ship_gpio, 1);
		msleep(SHIP_MODE_PULSE_MS);
		gpiod_set_value_cansleep(chip->ship_gpio, 0);
		msleep(SHIP_MODE_PULSE_MS);
	}

	return count;
}

static ssize_t shortc_status_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_to_psy(dev);
	struct smb_chip *chip = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%d\n", chip->shortc_fault);
}

static struct device_attribute smb_batt_attrs[] = {
	__ATTR(charging_enabled, 0644, charging_enabled_show, charging_enabled_store),
	__ATTR(input_suspend, 0644, input_suspend_show, input_suspend_store),
	__ATTR(ship_mode, 0644, ship_mode_show, ship_mode_store),
	__ATTR(shortc_status, 0444, shortc_status_show, NULL),
};

static int smb_try_register_battery_ext(struct smb_chip *chip)
{
	struct power_supply *batt;
	int rc, i;

	if (chip->ext_registered)
		return 0;

	batt = power_supply_get_by_name("battery");
	if (!batt)
		return -EPROBE_DEFER;

	rc = power_supply_register_extension(batt, &smb_batt_ext,
					     chip->dev, chip);
	if (rc == -EEXIST) {
		/* someone else owns these properties: stay out of the way */
		return 0;
	}
	if (rc < 0)
		return rc;

	for (i = 0; i < ARRAY_SIZE(smb_batt_attrs); i++) {
		rc = device_create_file(&batt->dev, &smb_batt_attrs[i]);
		if (rc)
			return rc;
	}

	/* Soft-full and inhibit surface through the gauge status as well. */
	chip->batt_psy = batt;
	chip->bq_di = power_supply_get_drvdata(batt);
	chip->ext_registered = true;
	smb_push_status_hint(chip);
	dev_info(chip->dev, "battery extension registered\n");
	return 0;
}

static void smb_ext_retry_work(struct work_struct *work)
{
	struct smb_chip *chip = container_of(work, struct smb_chip,
					     ext_retry_work.work);
	int rc;

	rc = smb_try_register_battery_ext(chip);
	if (rc == -EPROBE_DEFER)
		schedule_delayed_work(&chip->ext_retry_work,
				      msecs_to_jiffies(500));
}

/* ---- short circuit protection (GPIO43, active low) ---- */

static void smb_shortc_work(struct work_struct *work)
{
	struct smb_chip *chip = container_of(work, struct smb_chip,
					     shortc_work.work);
	int level, i, low = 0;

	for (i = 0; i < 3; i++) {
		level = gpiod_get_value_cansleep(chip->shortc_gpio);
		if (level == 0)
			low++;
		msleep(10);
	}

	if (low == 3 && !chip->shortc_fault) {
		chip->shortc_fault = true;
		dev_crit(chip->dev, "short circuit asserted on shortc pin\n");
		guard(mutex)(&chip->vote_lock);
		smb_apply_votes(chip);
	} else if (low == 0 && chip->shortc_fault) {
		chip->shortc_fault = false;
		dev_info(chip->dev, "short circuit cleared\n");
		guard(mutex)(&chip->vote_lock);
		smb_apply_votes(chip);
	}

	power_supply_changed(chip->chg_psy);
}

static irqreturn_t smb_shortc_irq(int irq, void *data)
{
	struct smb_chip *chip = data;

	schedule_delayed_work(&chip->shortc_work, 0);
	return IRQ_HANDLED;
}

/* ---- exported cross-driver interface ---- */

struct smb_chip *qcom_smbx_get_chip(struct device_node *np)
{
	struct platform_device *pdev;
	struct device_node *dev_np;

	if (!np)
		return NULL;

	dev_np = of_parse_phandle(np, "qcom,charger", 0);
	if (!dev_np)
		return NULL;

	pdev = of_find_device_by_node(dev_np);
	of_node_put(dev_np);
	if (!pdev)
		return NULL;

	return platform_get_drvdata(pdev);
}
EXPORT_SYMBOL_GPL(qcom_smbx_get_chip);

int qcom_smbx_vote_icl(struct smb_chip *chip, unsigned int voter,
		       bool enabled, int ua)
{
	if (!chip || voter >= SMBX_VOTER_MAX)
		return -EINVAL;

	return smb_vote_icl(chip, voter, enabled, ua);
}
EXPORT_SYMBOL_GPL(qcom_smbx_vote_icl);

int qcom_smbx_vooc_enter(struct smb_chip *chip)
{
	if (!chip)
		return -EINVAL;

	/* FAST_PRESENT: cap the PMIC input for the handshake, the main
	 * charger keeps running until the MCU takes over the bus. */
	return smb_vote_icl(chip, SMBX_VOTER_VOOC, true, 1200000);
}
EXPORT_SYMBOL_GPL(qcom_smbx_vooc_enter);

int qcom_smbx_vooc_hold(struct smb_chip *chip)
{
	if (!chip)
		return -EINVAL;

	/* ALLOW_READING: the MCU direct-charges the battery now */
	return smb_vote_chg_disable(chip, SMBX_VOTER_VOOC, true);
}
EXPORT_SYMBOL_GPL(qcom_smbx_vooc_hold);

void qcom_smbx_vooc_leave(struct smb_chip *chip)
{
	if (!chip)
		return;

	smb_vote_chg_disable(chip, SMBX_VOTER_VOOC, false);
	smb_vote_icl(chip, SMBX_VOTER_VOOC, false, 0);
}
EXPORT_SYMBOL_GPL(qcom_smbx_vooc_leave);

bool qcom_smbx_input_suspended(struct smb_chip *chip)
{
	if (!chip)
		return false;

	return chip->input_suspend;
}
EXPORT_SYMBOL_GPL(qcom_smbx_input_suspended);

#if IS_ENABLED(CONFIG_TYPEC_QCOM_PMIC)
#else
/*
 * Fallback L1: without the Type-C port manager this driver keeps the Type-C
 * role ownership and exposes a minimal sink/source switch so the VOOC
 * session can still force sink-only and OTG still works.
 */
int qcom_smbx_set_role(struct smb_chip *chip, bool sink_only)
{
	unsigned int desired = sink_only ? UFP_EN_CMD_BIT : 0;
	unsigned int stat;
	int rc;

	if (!chip || chip->typec_port_linked)
		return -EINVAL;

	rc = smb_read(chip, TYPE_C_INTRPT_ENB_SOFTWARE_CTRL, &stat);
	if (rc < 0)
		return rc;
	if ((stat & TYPEC_POWER_ROLE_CMD_MASK) == desired)
		return 0;

	rc = smb_update_bits(chip, TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
			     TYPEC_POWER_ROLE_CMD_MASK, desired);
	if (rc < 0)
		return rc;

	return smb_read(chip, TYPE_C_INTRPT_ENB_SOFTWARE_CTRL, &stat);
}
EXPORT_SYMBOL_GPL(qcom_smbx_set_role);
#endif

/* ---- shutdown ---- */

static void smb_shutdown(struct platform_device *pdev)
{
	struct smb_chip *chip = platform_get_drvdata(pdev);

	if (!chip)
		return;

	/* always leave the OTG boost off at power off */
	guard(mutex)(&chip->otg_lock);
	if (chip->otg_enabled) {
		smb_write(chip, OTG_CMD, 0);
		chip->otg_enabled = false;
	}
}

static int smb_probe(struct platform_device *pdev)
{
	struct power_supply_config supply_config = {};
	struct power_supply_desc *desc;
	struct smb_chip *chip;
	const char *psy_name;
	int rc, irq;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->name = pdev->name;
	chip->jeita_zone = 5;
	chip->charging_enabled = true;
	mutex_init(&chip->vote_lock);
	mutex_init(&chip->otg_lock);

	chip->is_pm660 = of_device_is_compatible(pdev->dev.of_node,
						 "qcom,pm660-charger");

	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(chip->dev, -ENODEV,
				     "failed to locate the regmap\n");

	rc = device_property_read_u32(chip->dev, "reg", &chip->base);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc,
				     "Couldn't read base address\n");

	chip->usb_in_v_chan = devm_iio_channel_get(chip->dev, "usbin_v");
	if (IS_ERR(chip->usb_in_v_chan))
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_v_chan),
				     "Couldn't get usbin_v IIO channel\n");

	chip->usb_in_i_chan = devm_iio_channel_get(chip->dev, "usbin_i");
	if (IS_ERR(chip->usb_in_i_chan)) {
		return dev_err_probe(chip->dev, PTR_ERR(chip->usb_in_i_chan),
				     "Couldn't get usbin_i IIO channel\n");
	}

	/* charger die temperature is optional (rradc); -ENODEV = absent */
	chip->chg_temp_chan = devm_iio_channel_get(chip->dev, "chg_temp");
	if (PTR_ERR(chip->chg_temp_chan) == -ENODEV)
		chip->chg_temp_chan = NULL;

	chip->typec_port_linked =
		of_property_present(pdev->dev.of_node, "qcom,typec-port");

	chip->ship_gpio = devm_gpiod_get_optional(chip->dev, "ship", GPIOD_OUT_LOW);
	if (IS_ERR(chip->ship_gpio))
		return dev_err_probe(chip->dev, PTR_ERR(chip->ship_gpio),
				     "Couldn't get ship gpio\n");

	chip->shortc_gpio = devm_gpiod_get_optional(chip->dev, "shortc", GPIOD_IN);
	if (IS_ERR(chip->shortc_gpio))
		return dev_err_probe(chip->dev, PTR_ERR(chip->shortc_gpio),
				     "Couldn't get shortc gpio\n");

	rc = smb_init_hw(chip);
	if (rc < 0)
		return rc;

	supply_config.drv_data = chip;
	supply_config.fwnode = dev_fwnode(&pdev->dev);

	desc = devm_kzalloc(chip->dev, sizeof(smb_psy_desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	memcpy(desc, &smb_psy_desc, sizeof(smb_psy_desc));
	psy_name = device_get_match_data(chip->dev);
	desc->name =
		devm_kasprintf(chip->dev, GFP_KERNEL, "%s-charger",
			       psy_name ? psy_name : "pmi8998");
	if (!desc->name)
		return -ENOMEM;

	chip->chg_psy =
		devm_power_supply_register(chip->dev, desc, &supply_config);
	if (IS_ERR(chip->chg_psy))
		return dev_err_probe(chip->dev, PTR_ERR(chip->chg_psy),
				     "failed to register power supply\n");

	rc = power_supply_get_battery_info(chip->chg_psy, &chip->batt_info);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to get battery info\n");

	/*
	 * Fire-hazard override lifted: the design fast-charge current comes
	 * from the monitored battery instead of the 1A hardcode.
	 */
	if (chip->batt_info->constant_charge_current_max_ua > 0 &&
	    chip->batt_info->constant_charge_current_max_ua != -EINVAL) {
		rc = smb_apply_fcc(chip,
				   chip->batt_info->constant_charge_current_max_ua);
		if (rc < 0)
			return dev_err_probe(chip->dev, rc,
					     "Couldn't set fast charge current\n");
	}

	/* Float voltage: vendor grid, floor rounding, no +1 overshoot. */
	if (chip->batt_info->voltage_max_design_uv > 0 &&
	    chip->batt_info->voltage_max_design_uv != -EINVAL)
		rc = smb_apply_fv(chip, chip->batt_info->voltage_max_design_uv);
	else
		rc = smb_apply_fv(chip, 4385000);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set vbat max\n");

	rc = devm_delayed_work_autocancel(chip->dev, &chip->status_change_work,
					  smb_status_change_work);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to init status change work\n");

	rc = devm_delayed_work_autocancel(chip->dev, &chip->jeita_work,
					  smb_jeita_work);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to init jeita work\n");

	rc = devm_delayed_work_autocancel(chip->dev, &chip->ext_retry_work,
					  smb_ext_retry_work);
	if (rc)
		return dev_err_probe(chip->dev, rc,
				     "Failed to init ext retry work\n");

	INIT_DELAYED_WORK(&chip->shortc_work, smb_shortc_work);

	rc = smb_register_regulators(chip);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &irq, "bat-ov", smb_handle_batt_overvoltage, 0);
	if (rc < 0)
		return rc;

	/* shared with the Type-C port driver when it is bound to this PMIC */
	rc = smb_init_irq(chip, &chip->cable_irq, "usb-plugin",
			  smb_handle_usb_plugin,
			  chip->typec_port_linked ? IRQF_SHARED : 0);
	if (rc < 0)
		return rc;

	rc = smb_init_irq(chip, &irq, "usbin-icl-change",
			  smb_handle_usb_icl_change, 0);
	if (rc < 0)
		return rc;
	rc = smb_init_irq(chip, &irq, "wdog-bark", smb_handle_wdog_bark, 0);
	if (rc < 0)
		return rc;
	rc = smb_init_irq(chip, &irq, "usbin-ov",
			  smb_handle_usbin_overvoltage, 0);
	if (rc < 0)
		return rc;
	rc = smb_init_irq(chip, &irq, "otg-overcurrent",
			  smb_handle_otg_overcurrent, 0);
	if (rc < 0)
		return rc;

	if (chip->shortc_gpio) {
		irq = gpiod_to_irq(chip->shortc_gpio);
		if (irq >= 0) {
			rc = devm_request_threaded_irq(chip->dev, irq, NULL,
						       smb_shortc_irq,
						       IRQF_ONESHOT |
						       IRQF_TRIGGER_FALLING,
						       "shortc", chip);
			if (rc < 0)
				return rc;
		}
	}

	devm_device_init_wakeup(chip->dev);

	rc = devm_pm_set_wake_irq(chip->dev, chip->cable_irq);
	if (rc < 0)
		return dev_err_probe(chip->dev, rc, "Couldn't set wake irq\n");

	platform_set_drvdata(pdev, chip);

	/* Initialise charger state */
	schedule_delayed_work(&chip->status_change_work, 0);
	schedule_delayed_work(&chip->ext_retry_work, 0);

	return 0;
}

static const struct of_device_id smb_match_id_table[] = {
	{ .compatible = "qcom,pmi8998-charger", .data = "pmi8998" },
	{ .compatible = "qcom,pm660-charger", .data = "pm660" },
	{ /* sentinal */ }
};
MODULE_DEVICE_TABLE(of, smb_match_id_table);

static struct platform_driver qcom_spmi_smb = {
	.probe = smb_probe,
	.shutdown = smb_shutdown,
	.driver = {
		.name = "qcom-smbx-charger",
		.of_match_table = smb_match_id_table,
		},
};

module_platform_driver(qcom_spmi_smb);

MODULE_AUTHOR("Casey Connolly <casey.connolly@linaro.org>");
MODULE_DESCRIPTION("Qualcomm SMB2 Charger Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
