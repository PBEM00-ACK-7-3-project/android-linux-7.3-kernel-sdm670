/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_POWER_QCOM_SMBX_EXT_H__
#define __LINUX_POWER_QCOM_SMBX_EXT_H__

#include <linux/of.h>
#include <linux/types.h>

struct smb_chip;

/*
 * Charge-parameter voters on the PM660 SMB2 charger. Every caller casts
 * boolean/numeric votes; the driver applies min() for the current/voltage
 * parameters, AND for charging enable and OR for input suspend.
 */
enum qcom_smbx_voter {
	SMBX_VOTER_APSD,	/* detected charger type defaults */
	SMBX_VOTER_TCPM,	/* PD contract from the Type-C port manager */
	SMBX_VOTER_VOOC,	/* VOOC fast-charge session */
	SMBX_VOTER_USER,	/* userspace inhibit / input suspend */
	SMBX_VOTER_JEITA,	/* soft JEITA band */
	SMBX_VOTER_MAX,
};

/*
 * Resolve the charger driver instance behind the qcom,charger phandle of
 * @np (the node of the caller, e.g. the VOOC MCU or the Type-C port).
 */
struct smb_chip *qcom_smbx_get_chip(struct device_node *np);

/* Cast an input current limit vote in uA. */
int qcom_smbx_vote_icl(struct smb_chip *chip, unsigned int voter,
		       bool enabled, int ua);

/* Enter/leave a VOOC session: enter caps the input at 1.2A for the
 * handshake, hold stops the main charger once the MCU direct-charges the
 * battery, leave releases both votes. */
int qcom_smbx_vooc_enter(struct smb_chip *chip);
int qcom_smbx_vooc_hold(struct smb_chip *chip);
void qcom_smbx_vooc_leave(struct smb_chip *chip);

/* True while userspace forced the input into suspend. */
bool qcom_smbx_input_suspended(struct smb_chip *chip);

/* Provided by the SMB2 Type-C TCPM port: latch the port in sink-only for
 * the VOOC session, release back to DRP afterwards. */
int qcom_pmic_typec_vooc_sink_lock(bool sink_only);

#ifndef CONFIG_TYPEC_QCOM_PMIC
/* Fallback L1 role switch when no Type-C port manager is present. */
int qcom_smbx_set_role(struct smb_chip *chip, bool sink_only);
#endif

#endif /* __LINUX_POWER_QCOM_SMBX_EXT_H__ */
