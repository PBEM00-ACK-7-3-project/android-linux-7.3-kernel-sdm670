// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023, Linaro Ltd. All rights reserved.
 *
 * PM660 SMB2 Type-C port controller for the Qualcomm PMIC TCPM glue.
 *
 * The SMB2 Type-C register family lives in the charger (USBIN) peripheral
 * and differs from the SMB5 layout this driver family was written for:
 * role command, VCONN and the sink-exit policy all sit in
 * TYPE_C_INTRPT_ENB_SOFTWARE_CTRL, and the CC status splits over
 * TYPE_C_STATUS_1/2/4, so this port variant is implemented separately.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/string_choices.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#include <linux/power/qcom_smbx_ext.h>

#include "qcom_pmic_typec.h"
#include "qcom_pmic_typec_port.h"

/* clang-format off */
/* All offsets below are relative to the USBIN peripheral base (0x1300). */
#define TYPE_C_STATUS_1				0x0B
#define UFP_TYPEC_MASK				GENMASK(7, 5)
#define UFP_TYPEC_RDSTD_BIT			BIT(7)
#define UFP_TYPEC_RD1P5_BIT			BIT(6)
#define UFP_TYPEC_RD3P0_BIT			BIT(5)

#define TYPE_C_STATUS_2				0x0C
#define DFP_TYPEC_MASK				GENMASK(3, 0)
#define DFP_RD_OPEN_BIT				BIT(3)
#define DFP_RD_RA_VCONN_BIT			BIT(2)
#define DFP_RD_RD_BIT				BIT(1)
#define DFP_RA_RA_BIT				BIT(0)

#define TYPE_C_STATUS_4				0x0E
#define UFP_DFP_MODE_STATUS_BIT			BIT(7)
#define TYPEC_VBUS_STATUS_BIT			BIT(6)
#define CC_ORIENTATION_BIT			BIT(1)
#define CC_ATTACHED_BIT				BIT(0)

#define TYPE_C_CFG				0x58
#define FACTORY_MODE_DETECTION_EN_BIT		BIT(5)
#define VCONN_OC_CFG_BIT			BIT(1)

#define TYPE_C_CFG_3				0x5A
#define TYPEC_LEGACY_CABLE_INT_EN_BIT		BIT(6)
#define TYPEC_NONCOMPLIANT_LEGACY_CABLE_INT_EN	BIT(5)
#define TYPEC_TRYSOURCE_DETECT_INT_EN_BIT	BIT(4)
#define TYPEC_TRYSINK_DETECT_INT_EN_BIT		BIT(3)
#define EN_TRYSINK_MODE_BIT			BIT(2)

#define TYPE_C_INTRPT_ENB_SOFTWARE_CTRL		0x68
#define EXIT_SNK_BASED_ON_CC_BIT		BIT(7)
#define VCONN_EN_ORIENTATION_BIT		BIT(6)
#define VCONN_EN_SRC_BIT			BIT(4)
#define VCONN_EN_VALUE_BIT			BIT(3)
#define TYPEC_POWER_ROLE_CMD_MASK		GENMASK(2, 0)
#define UFP_EN_CMD_BIT				BIT(2)
#define DFP_EN_CMD_BIT				BIT(1)
#define TYPEC_DISABLE_CMD_BIT			BIT(0)
/* clang-format on */

/* Interrupt numbers */
#define PMIC_TYPEC_SMB2_CC_STATE_IRQ		0x0
#define PMIC_TYPEC_SMB2_VBUS_IRQ		0x1

struct pmic_typec_port_smb2_irq_data {
	int				virq;
	int				irq;
	struct pmic_typec_port_smb2	*port;
};

struct pmic_typec_port_smb2 {
	struct device			*dev;
	struct tcpm_port		*tcpm_port;
	struct regmap			*regmap;
	u32				base;
	unsigned int			nr_irqs;
	struct pmic_typec_port_smb2_irq_data *irq_data;

	struct regulator		*vdd_vbus;
	bool				vbus_enabled;
	struct mutex			vbus_lock;	/* VBUS state serialization */

	struct smb_chip			*chip;		/* PD contract ICL vote */

	struct mutex			role_lock;	/* role command sequencing */
	spinlock_t			lock;	/* Register atomicity */
};

/* VOOC hands the Type-C port over to sink-only while the MCU owns D+/D-. */
static struct pmic_typec_port_smb2 *vooc_sink_lock_port;

int qcom_pmic_typec_vooc_sink_lock(bool sink_only)
{
	struct pmic_typec_port_smb2 *port = vooc_sink_lock_port;
	unsigned int desired, stat;
	int rc;

	if (!port)
		return -ENODEV;

	desired = sink_only ? UFP_EN_CMD_BIT : 0;

	/* process context only: the caller holds a mutex across the latch */
	guard(mutex)(&port->role_lock);

	rc = regmap_read(port->regmap,
			 port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL, &stat);
	if (rc < 0)
		return rc;
	if ((stat & TYPEC_POWER_ROLE_CMD_MASK) == desired)
		return 0;

	rc = regmap_update_bits(port->regmap,
				port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
				TYPEC_POWER_ROLE_CMD_MASK, desired);
	if (rc < 0)
		return rc;

	/* verify the latch, the vendor driver does the same */
	rc = regmap_read(port->regmap,
			 port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL, &stat);
	if (rc < 0)
		return rc;
	if ((stat & TYPEC_POWER_ROLE_CMD_MASK) != desired)
		return -EIO;

	dev_info(port->dev, "Type-C role %s for the VOOC session\n",
		 sink_only ? "sink-only" : "DRP");
	return 0;
}
EXPORT_SYMBOL_GPL(qcom_pmic_typec_vooc_sink_lock);

static int smb2_port_read_status4(struct pmic_typec_port_smb2 *port,
				  unsigned int *stat)
{
	return regmap_read(port->regmap, port->base + TYPE_C_STATUS_4, stat);
}

static irqreturn_t pmic_typec_port_smb2_isr(int irq, void *dev_id)
{
	struct pmic_typec_port_smb2_irq_data *irq_data = dev_id;
	struct pmic_typec_port_smb2 *port = irq_data->port;
	unsigned int stat;
	bool vbus_change = false;
	bool cc_change = false;
	int ret;

	guard(spinlock_irqsave)(&port->lock);

	/* The shared VBUS IRQ can arrive before TCPM is registered.
	 * Role detection starts when TCPM restarts the port state machine. */
	if (!port->tcpm_port)
		return IRQ_HANDLED;

	ret = smb2_port_read_status4(port, &stat);
	if (ret)
		return IRQ_HANDLED;

	switch (irq_data->virq) {
	case PMIC_TYPEC_SMB2_VBUS_IRQ:
		vbus_change = true;
		break;
	case PMIC_TYPEC_SMB2_CC_STATE_IRQ:
		cc_change = true;
		break;
	}

	if (vbus_change)
		tcpm_vbus_change(port->tcpm_port);
	if (cc_change)
		tcpm_cc_change(port->tcpm_port);

	return IRQ_HANDLED;
}

static int smb2_port_get_vbus(struct tcpc_dev *tcpc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	unsigned int stat;
	int ret;

	mutex_lock(&port->vbus_lock);
	ret = port->vbus_enabled;
	mutex_unlock(&port->vbus_lock);
	if (ret)
		return ret;

	ret = smb2_port_read_status4(port, &stat);
	if (ret < 0)
		return 0;

	return !!(stat & TYPEC_VBUS_STATUS_BIT);
}

static int smb2_port_get_cc(struct tcpc_dev *tcpc,
			    enum typec_cc_status *cc1,
			    enum typec_cc_status *cc2)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	struct device *dev = port->dev;
	unsigned int stat, val;
	bool attached;
	int ret = 0;

	ret = smb2_port_read_status4(port, &stat);
	if (ret)
		goto done;

	attached = !!(stat & CC_ATTACHED_BIT);

	*cc1 = TYPEC_CC_OPEN;
	*cc2 = TYPEC_CC_OPEN;

	if (!attached)
		goto done;

	if (stat & UFP_DFP_MODE_STATUS_BIT) {
		/* source: classify the partner Rd pull-down */
		ret = regmap_read(port->regmap, port->base + TYPE_C_STATUS_2,
				  &val);
		if (ret)
			goto done;
		switch (val & DFP_TYPEC_MASK) {
		case DFP_RD_RA_VCONN_BIT:
			*cc1 = TYPEC_CC_RA;
			*cc2 = TYPEC_CC_RA;
			val = TYPEC_CC_RD;
			break;
		case DFP_RD_OPEN_BIT:
		case DFP_RD_RD_BIT:
		case DFP_RA_RA_BIT:
			val = TYPEC_CC_RD;
			break;
		default:
			dev_warn(dev, "unexpected src status %.2x\n", val);
			val = TYPEC_CC_RD;
			break;
		}
	} else {
		/* sink: classify the partner Rp pull-up */
		ret = regmap_read(port->regmap, port->base + TYPE_C_STATUS_1,
				  &val);
		if (ret)
			goto done;
		switch (val & UFP_TYPEC_MASK) {
		case UFP_TYPEC_RD3P0_BIT:
			val = TYPEC_CC_RP_3_0;
			break;
		case UFP_TYPEC_RD1P5_BIT:
			val = TYPEC_CC_RP_1_5;
			break;
		case UFP_TYPEC_RDSTD_BIT:
		default:
			val = TYPEC_CC_RP_DEF;
			break;
		}
	}

	if (stat & CC_ORIENTATION_BIT)
		*cc2 = val;
	else
		*cc1 = val;

done:
	dev_dbg(dev, "get_cc: stat 0x%08x cc1 0x%08x cc2 0x%08x attached %d\n",
		stat, *cc1, *cc2, attached);
	return ret;
}

/*
 * A fresh detection cycle needs an idle transition to raise a CC interrupt
 * after TCPM's PORT_RESET. Reapplying the active Rd/Rp from set_cc(), however,
 * must not reset the FSM: TCPM also does this during source PD startup.
 */
static int smb2_port_set_role(struct pmic_typec_port_smb2 *port,
			      unsigned int val, bool force_restart)
{
	unsigned int reg = port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL;
	unsigned int stat;
	bool source;
	int rc;

	guard(mutex)(&port->role_lock);

	if (!force_restart) {
		rc = smb2_port_read_status4(port, &stat);
		if (rc)
			return rc;

		source = !!(stat & UFP_DFP_MODE_STATUS_BIT);
		if ((stat & CC_ATTACHED_BIT) &&
		    source == (val == DFP_EN_CMD_BIT))
			return regmap_update_bits(port->regmap, reg,
						  TYPEC_POWER_ROLE_CMD_MASK, val);
	}

	rc = regmap_update_bits(port->regmap, reg, TYPEC_POWER_ROLE_CMD_MASK,
				TYPEC_DISABLE_CMD_BIT);
	if (rc < 0)
		return rc;

	/* time the FSM needs to reach idle */
	msleep(200);

	rc = regmap_update_bits(port->regmap, reg, TYPEC_POWER_ROLE_CMD_MASK,
				val);
	if (rc < 0)
		return rc;

	return 0;
}

static int smb2_port_set_cc(struct tcpc_dev *tcpc, enum typec_cc_status cc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	unsigned int reg = port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL;
	unsigned int val;
	int rc;

	switch (cc) {
	case TYPEC_CC_RD:
		val = UFP_EN_CMD_BIT;
		break;
	case TYPEC_CC_RP_DEF:
	case TYPEC_CC_RP_1_5:
	case TYPEC_CC_RP_3_0:
		val = DFP_EN_CMD_BIT;
		break;
	case TYPEC_CC_OPEN:
		/* tcpm times out of its reset on its own; nothing to detect */
		mutex_lock(&port->role_lock);
		rc = regmap_update_bits(port->regmap, reg,
					        TYPEC_POWER_ROLE_CMD_MASK,
					        TYPEC_DISABLE_CMD_BIT);
		mutex_unlock(&port->role_lock);
		return rc;
	default:
		return -EINVAL;
	}

	rc = smb2_port_set_role(port, val, false);
	dev_dbg(port->dev, "set_cc: cc %d role 0x%x rc %d\n", cc, val, rc);
	return rc;
}

static int smb2_port_set_polarity(struct tcpc_dev *tcpc,
				  enum typec_cc_polarity pol)
{
	/* Orientation is read from TYPE_C_STATUS_4 per event. */
	return 0;
}

static int smb2_port_set_vconn(struct tcpc_dev *tcpc, bool on)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	unsigned int mask, val, orientation, stat;
	int rc;

	guard(spinlock_irqsave)(&port->lock);

	rc = smb2_port_read_status4(port, &stat);
	if (rc)
		return rc;

	/* VCONN sits on the inverse of the active CC channel */
	orientation = (stat & CC_ORIENTATION_BIT) ? 0 : VCONN_EN_ORIENTATION_BIT;
	if (on) {
		mask = VCONN_EN_ORIENTATION_BIT | VCONN_EN_VALUE_BIT;
		val = orientation | VCONN_EN_VALUE_BIT;
	} else {
		mask = VCONN_EN_VALUE_BIT;
		val = 0;
	}

	return regmap_update_bits(port->regmap,
				  port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
				  mask, val);
}

static int smb2_port_start_toggling(struct tcpc_dev *tcpc,
				    enum typec_port_type port_type,
				    enum typec_cc_status cc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	unsigned int val;

	switch (port_type) {
	case TYPEC_PORT_SRC:
		val = DFP_EN_CMD_BIT;
		break;
	case TYPEC_PORT_SNK:
		val = UFP_EN_CMD_BIT;
		break;
	case TYPEC_PORT_DRP:
	default:
		/* role bits 0 = hardware DRP toggling, try.sink via CFG_3 */
		val = 0;
		break;
	}

	return smb2_port_set_role(port, val, true);
}

static int smb2_port_set_vbus(struct tcpc_dev *tcpc, bool on, bool sink)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	int rc = 0;

	mutex_lock(&port->vbus_lock);
	if (port->vbus_enabled == on)
		goto done;

	/* the OTG boost ramps and settles inside the smb2-vbus regulator */
	if (on)
		rc = regulator_enable(port->vdd_vbus);
	else
		rc = regulator_disable(port->vdd_vbus);
	if (rc)
		goto done;

	port->vbus_enabled = on;
	tcpm_vbus_change(tcpm->tcpm_port);

done:
	dev_dbg(tcpm->dev, "set_vbus set: %d result %d\n", on, rc);
	mutex_unlock(&port->vbus_lock);

	return rc;
}

static int smb2_port_set_current_limit(struct tcpc_dev *tcpc, u32 max_ma,
				       u32 mv)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	int rc;

	if (!port->chip)
		return 0;

	/* 5V-only board: the contract voltage is always 5000mV here */
	rc = qcom_smbx_vote_icl(port->chip, SMBX_VOTER_TCPM, max_ma > 0,
				max_ma * 1000);

	dev_dbg(port->dev, "set_current_limit: %u mA/%u mV rc %d\n",
		max_ma, mv, rc);
	return rc;
}

#define SMB2_TYPEC_CFG3_MASK						 \
	(TYPEC_LEGACY_CABLE_INT_EN_BIT |				 \
	 TYPEC_NONCOMPLIANT_LEGACY_CABLE_INT_EN |			 \
	 TYPEC_TRYSOURCE_DETECT_INT_EN_BIT |				 \
	 TYPEC_TRYSINK_DETECT_INT_EN_BIT | EN_TRYSINK_MODE_BIT)

static int smb2_port_start(struct pmic_typec *tcpm, struct tcpm_port *tcpm_port)
{
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	int i, rc;

	/* try.sink DRP, legacy cable detection, interrupt sources */
	rc = regmap_update_bits(port->regmap, port->base + TYPE_C_CFG_3,
				SMB2_TYPEC_CFG3_MASK, SMB2_TYPEC_CFG3_MASK);
	if (rc)
		return rc;

	/* no factory mode, no VCONN OC forced source state */
	rc = regmap_update_bits(port->regmap, port->base + TYPE_C_CFG,
				FACTORY_MODE_DETECTION_EN_BIT | VCONN_OC_CFG_BIT,
				0);
	if (rc)
		return rc;

	/* VCONN for software control, exit sink cleanly on CC removal */
	rc = regmap_update_bits(port->regmap,
				port->base + TYPE_C_INTRPT_ENB_SOFTWARE_CTRL,
				VCONN_EN_SRC_BIT | VCONN_EN_VALUE_BIT |
				EXIT_SNK_BASED_ON_CC_BIT,
				VCONN_EN_SRC_BIT | EXIT_SNK_BASED_ON_CC_BIT);
	if (rc)
		return rc;

	/* Role programming is left to tcpm: its registration always runs
	 * PORT_RESET and then asks this port to (re)start a role. */
	port->tcpm_port = tcpm_port;

	for (i = 0; i < port->nr_irqs; i++) {
		/* the shared vbus line stays under the charger's enable */
		if (port->irq_data[i].virq == PMIC_TYPEC_SMB2_VBUS_IRQ)
			continue;
		enable_irq(port->irq_data[i].irq);
	}

	return 0;
}

static void smb2_port_stop(struct pmic_typec *tcpm)
{
	struct pmic_typec_port_smb2 *port = (struct pmic_typec_port_smb2 *)tcpm->pmic_typec_port;
	int i;

	for (i = 0; i < port->nr_irqs; i++) {
		/* the shared vbus line stays under the charger's enable */
		if (port->irq_data[i].virq == PMIC_TYPEC_SMB2_VBUS_IRQ)
			continue;
		disable_irq(port->irq_data[i].irq);
	}
}

int qcom_pmic_typec_port_smb2_probe(struct platform_device *pdev,
				    struct pmic_typec *tcpm,
				    const struct pmic_typec_port_resources *res,
				    struct regmap *regmap,
				    u32 base)
{
	struct pmic_typec_port_smb2_irq_data *irq_data;
	struct pmic_typec_port_smb2 *port;
	unsigned long irq_flags;
	int i, ret, irq;

	port = devm_kzalloc(&pdev->dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;

	if (!res->nr_irqs || res->nr_irqs > PMIC_TYPEC_MAX_IRQS)
		return -EINVAL;

	irq_data = devm_kcalloc(&pdev->dev, res->nr_irqs, sizeof(*irq_data),
				GFP_KERNEL);
	if (!irq_data)
		return -ENOMEM;

	mutex_init(&port->vbus_lock);

	port->vdd_vbus = devm_regulator_get(&pdev->dev, "vdd-vbus");
	if (IS_ERR(port->vdd_vbus))
		return PTR_ERR(port->vdd_vbus);

	/* PD contract lifts the PMIC input limit through the charger vote */
	port->chip = qcom_smbx_get_chip(pdev->dev.of_node);

	port->dev = &pdev->dev;
	port->base = base;
	port->regmap = regmap;
	port->nr_irqs = res->nr_irqs;
	port->irq_data = irq_data;
	mutex_init(&port->role_lock);
	spin_lock_init(&port->lock);

	for (i = 0; i < res->nr_irqs; i++, irq_data++) {
		irq = platform_get_irq_byname(pdev, res->irq_params[i].irq_name);
		if (irq < 0)
			return irq;

		irq_data->port = port;
		irq_data->irq = irq;
		irq_data->virq = res->irq_params[i].virq;
		/* usbin-plugin is requested shared by the charger when this
		 * port is bound to the PMIC. A shared request must keep
		 * auto-enable (IRQF_NO_AUTOEN is rejected on shared lines),
		 * so the enable state of that line belongs to the charger
		 * alone and is not touched in start/stop. */
		if (res->irq_params[i].virq == PMIC_TYPEC_SMB2_VBUS_IRQ)
			irq_flags = IRQF_ONESHOT | IRQF_SHARED;
		else
			irq_flags = IRQF_ONESHOT | IRQF_NO_AUTOEN;
		ret = devm_request_threaded_irq(&pdev->dev, irq, NULL,
						pmic_typec_port_smb2_isr,
						irq_flags,
						res->irq_params[i].irq_name,
						irq_data);
		if (ret)
			return ret;
	}

	tcpm->pmic_typec_port = (struct pmic_typec_port *)port;

	tcpm->tcpc.get_vbus = smb2_port_get_vbus;
	tcpm->tcpc.set_vbus = smb2_port_set_vbus;
	tcpm->tcpc.set_cc = smb2_port_set_cc;
	tcpm->tcpc.get_cc = smb2_port_get_cc;
	tcpm->tcpc.set_polarity = smb2_port_set_polarity;
	tcpm->tcpc.set_vconn = smb2_port_set_vconn;
	tcpm->tcpc.start_toggling = smb2_port_start_toggling;
	tcpm->tcpc.set_current_limit = smb2_port_set_current_limit;

	tcpm->port_start = smb2_port_start;
	tcpm->port_stop = smb2_port_stop;

	vooc_sink_lock_port = port;

	return 0;
}

const struct pmic_typec_port_resources smb2_port_res = {
	.irq_params = {
		{
			.irq_name = "type-c-change",
			.virq = PMIC_TYPEC_SMB2_CC_STATE_IRQ,
		},
		{
			.irq_name = "usbin-plugin",
			.virq = PMIC_TYPEC_SMB2_VBUS_IRQ,
		},
	},
	.nr_irqs = 2,
};
