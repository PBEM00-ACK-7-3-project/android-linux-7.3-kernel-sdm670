// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/bitops.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/slimbus.h>
#include <linux/delay.h>
#include <linux/pm_runtime.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/soc/qcom/pdr.h>
#include <net/sock.h>
#include "slimbus.h"

/* NGD (Non-ported Generic Device) registers */
#define	NGD_CFG			0x0
#define	NGD_CFG_ENABLE		BIT(0)
#define	NGD_CFG_RX_MSGQ_EN	BIT(1)
#define	NGD_CFG_TX_MSGQ_EN	BIT(2)
#define	NGD_STATUS		0x4
#define NGD_LADDR		BIT(1)
#define NGD_RX_PIPE_MASK	GENMASK(9, 2)
#define	NGD_RX_MSGQ_CFG		0x8
#define	NGD_INT_EN		0x10
#define	NGD_INT_RECFG_DONE	BIT(24)
#define	NGD_INT_TX_NACKED_2	BIT(25)
#define	NGD_INT_MSG_BUF_CONTE	BIT(26)
#define	NGD_INT_MSG_TX_INVAL	BIT(27)
#define	NGD_INT_IE_VE_CHG	BIT(28)
#define	NGD_INT_DEV_ERR		BIT(29)
#define	NGD_INT_RX_MSG_RCVD	BIT(30)
#define	NGD_INT_TX_MSG_SENT	BIT(31)
#define	NGD_INT_STAT		0x14
#define	NGD_INT_CLR		0x18
#define DEF_NGD_INT_MASK (NGD_INT_TX_NACKED_2 | NGD_INT_MSG_BUF_CONTE | \
				NGD_INT_MSG_TX_INVAL | NGD_INT_IE_VE_CHG | \
				NGD_INT_DEV_ERR | NGD_INT_TX_MSG_SENT | \
				NGD_INT_RX_MSG_RCVD)

/* Slimbus QMI service */
#define SLIMBUS_QMI_SVC_ID	0x0301
#define SLIMBUS_QMI_SVC_V1	1
#define SLIMBUS_QMI_INS_ID	0
#define SLIMBUS_QMI_SELECT_INSTANCE_REQ_V01	0x0020
#define SLIMBUS_QMI_SELECT_INSTANCE_RESP_V01	0x0020
#define SLIMBUS_QMI_POWER_REQ_V01		0x0021
#define SLIMBUS_QMI_POWER_RESP_V01		0x0021
#define SLIMBUS_QMI_CHECK_FRAMER_STATUS_REQ	0x0022
#define SLIMBUS_QMI_CHECK_FRAMER_STATUS_RESP	0x0022
#define SLIMBUS_QMI_POWER_REQ_MAX_MSG_LEN	14
#define SLIMBUS_QMI_POWER_RESP_MAX_MSG_LEN	7
#define SLIMBUS_QMI_SELECT_INSTANCE_REQ_MAX_MSG_LEN	14
#define SLIMBUS_QMI_SELECT_INSTANCE_RESP_MAX_MSG_LEN	7
#define SLIMBUS_QMI_CHECK_FRAMER_STAT_RESP_MAX_MSG_LEN	7
/* QMI response timeout of 1000ms */
#define SLIMBUS_QMI_RESP_TOUT	1000

/* User defined commands */
#define SLIM_USR_MC_GENERIC_ACK	0x25
#define SLIM_USR_MC_MASTER_CAPABILITY	0x0
#define SLIM_USR_MC_REPORT_SATELLITE	0x1
#define SLIM_USR_MC_ADDR_QUERY		0xD
#define SLIM_USR_MC_ADDR_REPLY		0xE
#define SLIM_USR_MC_DEFINE_CHAN		0x20
#define SLIM_USR_MC_DEF_ACT_CHAN	0x21
#define SLIM_USR_MC_CHAN_CTRL		0x23
#define SLIM_USR_MC_RECONFIG_NOW	0x24
#define SLIM_USR_MC_REQ_BW		0x28
#define SLIM_USR_MC_CONNECT_SRC		0x2C
#define SLIM_USR_MC_CONNECT_SINK	0x2D
#define SLIM_USR_MC_DISCONNECT_PORT	0x2E
#define SLIM_USR_MC_REPEAT_CHANGE_VALUE	0x0

#define SLIM_RX_MSGQ_TIMEOUT_VAL	0x10000

#define SLIM_LA_MGR	0xFF
#define SLIM_ROOT_FREQ	24576000
#define LADDR_RETRY	5

/* Per spec.max 40 bytes per received message */
#define SLIM_MSGQ_BUF_LEN	40
#define QCOM_SLIM_NGD_DESC_NUM	32

#define SLIM_MSG_ASM_FIRST_WORD(l, mt, mc, dt, ad) \
		((l) | ((mt) << 5) | ((mc) << 8) | ((dt) << 15) | ((ad) << 16))

#define INIT_MX_RETRIES 10
#define DEF_RETRY_MS	10
#define SAT_MAGIC_LSB	0xD9
#define SAT_MAGIC_MSB	0xC5
#define SAT_MSG_VER	0x1
#define SAT_MSG_PROT	0x1
#define to_ngd(d)	container_of(d, struct qcom_slim_ngd, dev)

struct ngd_reg_offset_data {
	u32 offset, size;
};

static const struct ngd_reg_offset_data ngd_v1_5_offset_info = {
	.offset = 0x1000,
	.size = 0x1000,
};

enum qcom_slim_ngd_state {
	QCOM_SLIM_NGD_CTRL_AWAKE,
	QCOM_SLIM_NGD_CTRL_IDLE,
	QCOM_SLIM_NGD_CTRL_ASLEEP,
	QCOM_SLIM_NGD_CTRL_DOWN,
};

struct qcom_slim_ngd_qmi {
	struct qmi_handle qmi;
	struct sockaddr_qrtr svc_info;
	struct qmi_handle svc_event_hdl;
	struct qmi_response_type_v01 resp;
	struct qmi_handle *handle;
	struct completion qmi_comp;
};

enum qcom_slim_ngd_restart_flag {
	QCOM_SLIM_NGD_QMI_DOWN,
	QCOM_SLIM_NGD_SSR_DOWN,
	QCOM_SLIM_NGD_PD_DOWN,
};

struct qcom_slim_ngd_ctrl;
struct qcom_slim_ngd;

struct qcom_slim_ngd_dma_desc {
	struct dma_async_tx_descriptor *desc;
	struct qcom_slim_ngd_ctrl *ctrl;
	struct completion *comp;
	dma_cookie_t cookie;
	dma_addr_t phys;
	void *base;
};

struct qcom_slim_ngd {
	struct platform_device *pdev;
	void __iomem *base;
	int id;
};

struct qcom_slim_ngd_ctrl {
	struct slim_framer framer;
	struct slim_controller ctrl;
	struct qcom_slim_ngd_qmi qmi;
	struct qcom_slim_ngd *ngd;
	struct device *dev;
	void __iomem *base;
	struct dma_chan *dma_rx_channel;
	struct dma_chan	*dma_tx_channel;
	struct qcom_slim_ngd_dma_desc rx_desc[QCOM_SLIM_NGD_DESC_NUM];
	struct qcom_slim_ngd_dma_desc txdesc[QCOM_SLIM_NGD_DESC_NUM];
	struct completion reconf;
	int reconf_result;
	struct work_struct m_work;
	struct work_struct ngd_up_work;
	struct workqueue_struct *mwq;
	struct workqueue_struct *upwq;
	struct completion qmi_up;
	spinlock_t tx_buf_lock;
	/* Serialize MMIO and RX rearming with closing the power gate. */
	spinlock_t irq_lock;
	int irq;
	bool power_ready;
	bool active_vote;
	bool registered;
	bool stopping;
	bool qmi_svc_started;
	bool reconnect_pending;
	struct mutex tx_lock;
	struct mutex ssr_lock;
	struct notifier_block nb;
	void *notifier;
	struct pdr_handle *pdr;
	unsigned long restart_flags;
	enum qcom_slim_ngd_state state;
	dma_addr_t rx_phys_base;
	dma_addr_t tx_phys_base;
	void *rx_base;
	void *tx_base;
	int tx_tail;
	int tx_head;
	u32 ver;
	u32 qmi_instance;
	resource_size_t mmio_size;
};

static bool qcom_slim_ngd_set_power_ready(struct qcom_slim_ngd_ctrl *ctrl,
					  bool ready)
{
	unsigned long flags;

	spin_lock_irqsave(&ctrl->irq_lock, flags);
	ready = ready && !READ_ONCE(ctrl->restart_flags) &&
		!READ_ONCE(ctrl->stopping);
	WRITE_ONCE(ctrl->power_ready, ready);
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);

	return ready;
}

enum slimbus_mode_enum_type_v01 {
	/* To force a 32 bit signed enum. Do not change or use*/
	SLIMBUS_MODE_ENUM_TYPE_MIN_ENUM_VAL_V01 = INT_MIN,
	SLIMBUS_MODE_SATELLITE_V01 = 1,
	SLIMBUS_MODE_MASTER_V01 = 2,
	SLIMBUS_MODE_ENUM_TYPE_MAX_ENUM_VAL_V01 = INT_MAX,
};

enum slimbus_pm_enum_type_v01 {
	/* To force a 32 bit signed enum. Do not change or use*/
	SLIMBUS_PM_ENUM_TYPE_MIN_ENUM_VAL_V01 = INT_MIN,
	SLIMBUS_PM_INACTIVE_V01 = 1,
	SLIMBUS_PM_ACTIVE_V01 = 2,
	SLIMBUS_PM_ENUM_TYPE_MAX_ENUM_VAL_V01 = INT_MAX,
};

enum slimbus_resp_enum_type_v01 {
	SLIMBUS_RESP_ENUM_TYPE_MIN_VAL_V01 = INT_MIN,
	SLIMBUS_RESP_SYNCHRONOUS_V01 = 1,
	SLIMBUS_RESP_ENUM_TYPE_MAX_VAL_V01 = INT_MAX,
};

struct slimbus_select_inst_req_msg_v01 {
	uint32_t instance;
	uint8_t mode_valid;
	enum slimbus_mode_enum_type_v01 mode;
};

struct slimbus_select_inst_resp_msg_v01 {
	struct qmi_response_type_v01 resp;
};

struct slimbus_power_req_msg_v01 {
	enum slimbus_pm_enum_type_v01 pm_req;
	uint8_t resp_type_valid;
	enum slimbus_resp_enum_type_v01 resp_type;
};

struct slimbus_power_resp_msg_v01 {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info slimbus_select_inst_req_msg_v01_ei[] = {
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(uint32_t),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct slimbus_select_inst_req_msg_v01,
				       instance),
		.ei_array   = NULL,
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct slimbus_select_inst_req_msg_v01,
				       mode_valid),
		.ei_array   = NULL,
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(enum slimbus_mode_enum_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct slimbus_select_inst_req_msg_v01,
				       mode),
		.ei_array   = NULL,
	},
	{
		.data_type  = QMI_EOTI,
		.elem_len   = 0,
		.elem_size  = 0,
		.array_type = NO_ARRAY,
		.tlv_type   = 0x00,
		.offset     = 0,
		.ei_array   = NULL,
	},
};

static const struct qmi_elem_info slimbus_select_inst_resp_msg_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct slimbus_select_inst_resp_msg_v01,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.elem_len   = 0,
		.elem_size  = 0,
		.array_type = NO_ARRAY,
		.tlv_type   = 0x00,
		.offset     = 0,
		.ei_array   = NULL,
	},
};

static const struct qmi_elem_info slimbus_power_req_msg_v01_ei[] = {
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(enum slimbus_pm_enum_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct slimbus_power_req_msg_v01,
				       pm_req),
		.ei_array   = NULL,
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct slimbus_power_req_msg_v01,
				       resp_type_valid),
	},
	{
		.data_type  = QMI_SIGNED_4_BYTE_ENUM,
		.elem_len   = 1,
		.elem_size  = sizeof(enum slimbus_resp_enum_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct slimbus_power_req_msg_v01,
				       resp_type),
	},
	{
		.data_type  = QMI_EOTI,
		.elem_len   = 0,
		.elem_size  = 0,
		.array_type = NO_ARRAY,
		.tlv_type   = 0x00,
		.offset     = 0,
		.ei_array   = NULL,
	},
};

static const struct qmi_elem_info slimbus_power_resp_msg_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct slimbus_power_resp_msg_v01, resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.elem_len   = 0,
		.elem_size  = 0,
		.array_type = NO_ARRAY,
		.tlv_type   = 0x00,
		.offset     = 0,
		.ei_array   = NULL,
	},
};

static int qcom_slim_qmi_send_select_inst_req(struct qcom_slim_ngd_ctrl *ctrl,
				struct slimbus_select_inst_req_msg_v01 *req)
{
	struct slimbus_select_inst_resp_msg_v01 resp = { { 0, 0 } };
	struct qmi_txn txn;
	int rc;

	rc = qmi_txn_init(ctrl->qmi.handle, &txn,
				slimbus_select_inst_resp_msg_v01_ei, &resp);
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI TXN init fail: %d\n", rc);
		return rc;
	}

	rc = qmi_send_request(ctrl->qmi.handle, NULL, &txn,
				SLIMBUS_QMI_SELECT_INSTANCE_REQ_V01,
				SLIMBUS_QMI_SELECT_INSTANCE_REQ_MAX_MSG_LEN,
				slimbus_select_inst_req_msg_v01_ei, req);
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI send req fail %d\n", rc);
		qmi_txn_cancel(&txn);
		return rc;
	}

	rc = qmi_txn_wait(&txn, msecs_to_jiffies(SLIMBUS_QMI_RESP_TOUT));
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI TXN wait fail: %d\n", rc);
		return rc;
	}
	/* Check the response */
	if (resp.resp.result != QMI_RESULT_SUCCESS_V01) {
		dev_err(ctrl->dev, "QMI request failed 0x%x\n",
			resp.resp.result);
		return -EREMOTEIO;
	}

	return 0;
}

static void qcom_slim_qmi_power_resp_cb(struct qmi_handle *handle,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *data)
{
	struct slimbus_power_resp_msg_v01 *resp;

	resp = (struct slimbus_power_resp_msg_v01 *)data;
	if (resp->resp.result != QMI_RESULT_SUCCESS_V01)
		pr_err("QMI power request failed 0x%x\n",
				resp->resp.result);

	complete(&txn->completion);
}

static int qcom_slim_qmi_send_power_request(struct qcom_slim_ngd_ctrl *ctrl,
					struct slimbus_power_req_msg_v01 *req)
{
	struct slimbus_power_resp_msg_v01 resp = { { 0, 0 } };
	struct qmi_txn txn;
	int rc;

	rc = qmi_txn_init(ctrl->qmi.handle, &txn,
				slimbus_power_resp_msg_v01_ei, &resp);
	if (rc < 0)
		return rc;

	rc = qmi_send_request(ctrl->qmi.handle, NULL, &txn,
				SLIMBUS_QMI_POWER_REQ_V01,
					SLIMBUS_QMI_POWER_REQ_MAX_MSG_LEN,
					slimbus_power_req_msg_v01_ei, req);
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI send req fail %d\n", rc);
		qmi_txn_cancel(&txn);
		return rc;
	}

	rc = qmi_txn_wait(&txn, msecs_to_jiffies(SLIMBUS_QMI_RESP_TOUT));
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI TXN wait fail: %d\n", rc);
		return rc;
	}

	/* Check the response */
	if (resp.resp.result != QMI_RESULT_SUCCESS_V01) {
		dev_err(ctrl->dev, "QMI request failed 0x%x\n",
			resp.resp.result);
		return -EREMOTEIO;
	}

	return 0;
}

static const struct qmi_msg_handler qcom_slim_qmi_msg_handlers[] = {
	{
		.type = QMI_RESPONSE,
		.msg_id = SLIMBUS_QMI_POWER_RESP_V01,
		.ei = slimbus_power_resp_msg_v01_ei,
		.decoded_size = sizeof(struct slimbus_power_resp_msg_v01),
		.fn = qcom_slim_qmi_power_resp_cb,
	},
	{}
};

static int qcom_slim_qmi_init(struct qcom_slim_ngd_ctrl *ctrl,
			      bool apps_is_master)
{
	struct slimbus_select_inst_req_msg_v01 req;
	struct qmi_handle *handle;
	int rc;

	if (ctrl->qmi.handle)
		return 0;

	handle = devm_kzalloc(ctrl->dev, sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	rc = qmi_handle_init(handle, SLIMBUS_QMI_POWER_REQ_MAX_MSG_LEN,
				NULL, qcom_slim_qmi_msg_handlers);
	if (rc < 0) {
		dev_err(ctrl->dev, "QMI client init failed: %d\n", rc);
		goto qmi_handle_init_failed;
	}

	rc = kernel_connect(handle->sock,
				(struct sockaddr_unsized *)&ctrl->qmi.svc_info,
				sizeof(ctrl->qmi.svc_info), 0);
	if (rc < 0) {
		dev_err(ctrl->dev, "Remote Service connect failed: %d\n", rc);
		goto qmi_connect_to_service_failed;
	}

	/* QMI physical bus instance, independent of the local register window. */
	req.instance = ctrl->qmi_instance;
	req.mode_valid = 1;

	/* Mode indicates the role of the ADSP */
	if (apps_is_master)
		req.mode = SLIMBUS_MODE_SATELLITE_V01;
	else
		req.mode = SLIMBUS_MODE_MASTER_V01;

	ctrl->qmi.handle = handle;

	rc = qcom_slim_qmi_send_select_inst_req(ctrl, &req);
	if (rc) {
		dev_err(ctrl->dev, "failed to select h/w instance\n");
		goto qmi_select_instance_failed;
	}

	return 0;

qmi_select_instance_failed:
	ctrl->qmi.handle = NULL;
qmi_connect_to_service_failed:
	qmi_handle_release(handle);
qmi_handle_init_failed:
	devm_kfree(ctrl->dev, handle);
	return rc;
}

static void qcom_slim_qmi_exit(struct qcom_slim_ngd_ctrl *ctrl)
{
	qcom_slim_ngd_set_power_ready(ctrl, false);
	reinit_completion(&ctrl->qmi.qmi_comp);
	if (!ctrl->qmi.handle)
		return;

	qmi_handle_release(ctrl->qmi.handle);
	devm_kfree(ctrl->dev, ctrl->qmi.handle);
	ctrl->qmi.handle = NULL;
	ctrl->active_vote = false;
}

static int qcom_slim_qmi_power_request(struct qcom_slim_ngd_ctrl *ctrl,
				       bool active)
{
	struct slimbus_power_req_msg_v01 req;
	int ret;

	if (!active)
		qcom_slim_ngd_set_power_ready(ctrl, false);
	if (!ctrl->qmi.handle)
		return -ENODEV;

	if (active)
		req.pm_req = SLIMBUS_PM_ACTIVE_V01;
	else
		req.pm_req = SLIMBUS_PM_INACTIVE_V01;

	req.resp_type_valid = 0;

	ret = qcom_slim_qmi_send_power_request(ctrl, &req);
	if (!ret)
		ctrl->active_vote = active;

	return ret;
}

static u32 *qcom_slim_ngd_tx_msg_get(struct qcom_slim_ngd_ctrl *ctrl, int len,
				     struct completion *comp)
{
	struct qcom_slim_ngd_dma_desc *desc;
	unsigned long flags;

	spin_lock_irqsave(&ctrl->tx_buf_lock, flags);

	if ((ctrl->tx_tail + 1) % QCOM_SLIM_NGD_DESC_NUM == ctrl->tx_head) {
		spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);
		return NULL;
	}
	desc  = &ctrl->txdesc[ctrl->tx_tail];
	desc->base = ctrl->tx_base + ctrl->tx_tail * SLIM_MSGQ_BUF_LEN;
	desc->comp = comp;
	ctrl->tx_tail = (ctrl->tx_tail + 1) % QCOM_SLIM_NGD_DESC_NUM;

	spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);

	return desc->base;
}

static void qcom_slim_ngd_tx_msg_dma_cb(void *args)
{
	struct qcom_slim_ngd_dma_desc *desc = args;
	struct qcom_slim_ngd_ctrl *ctrl = desc->ctrl;
	unsigned long flags;

	spin_lock_irqsave(&ctrl->tx_buf_lock, flags);

	if (desc->comp) {
		complete(desc->comp);
		desc->comp = NULL;
	}

	ctrl->tx_head = (ctrl->tx_head + 1) % QCOM_SLIM_NGD_DESC_NUM;
	spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);
}

static int qcom_slim_ngd_tx_msg_post(struct qcom_slim_ngd_ctrl *ctrl,
				     void *buf, int len)
{
	struct qcom_slim_ngd_dma_desc *desc;
	unsigned long flags;
	int index, offset;

	spin_lock_irqsave(&ctrl->tx_buf_lock, flags);
	offset = buf - ctrl->tx_base;
	index = offset/SLIM_MSGQ_BUF_LEN;

	desc = &ctrl->txdesc[index];
	desc->phys = ctrl->tx_phys_base + offset;
	desc->base = ctrl->tx_base + offset;
	desc->ctrl = ctrl;
	len = (len + 3) & 0xfc;

	desc->desc = dmaengine_prep_slave_single(ctrl->dma_tx_channel,
						desc->phys, len,
						DMA_MEM_TO_DEV,
						DMA_PREP_INTERRUPT);
	if (!desc->desc) {
		dev_err(ctrl->dev, "unable to prepare channel\n");
		spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);
		return -EINVAL;
	}

	desc->desc->callback = qcom_slim_ngd_tx_msg_dma_cb;
	desc->desc->callback_param = desc;
	desc->cookie = dmaengine_submit(desc->desc);
	if (dma_submit_error(desc->cookie)) {
		spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);
		return desc->cookie;
	}
	dma_async_issue_pending(ctrl->dma_tx_channel);
	spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);

	return 0;
}

static void qcom_slim_ngd_rx(struct qcom_slim_ngd_ctrl *ctrl, u8 *buf)
{
	u8 mc, mt, len;

	mt = SLIM_HEADER_GET_MT(buf[0]);
	len = SLIM_HEADER_GET_RL(buf[0]);
	mc = SLIM_HEADER_GET_MC(buf[1]);

	if (len < 4 || len > SLIM_MSGQ_BUF_LEN)
		return;
	if (mt == SLIM_MSG_MT_SRC_REFERRED_USER &&
	    ((mc == SLIM_USR_MC_GENERIC_ACK && len < 5) ||
	     (mc == SLIM_USR_MC_ADDR_REPLY && len < 11)))
		return;

	if (mc == SLIM_USR_MC_MASTER_CAPABILITY &&
			mt == SLIM_MSG_MT_SRC_REFERRED_USER &&
			READ_ONCE(ctrl->power_ready) && !READ_ONCE(ctrl->stopping))
		queue_work(ctrl->mwq, &ctrl->m_work);

	if (mc == SLIM_MSG_MC_REPLY_INFORMATION ||
	    mc == SLIM_MSG_MC_REPLY_VALUE || (mc == SLIM_USR_MC_ADDR_REPLY &&
	    mt == SLIM_MSG_MT_SRC_REFERRED_USER) ||
		(mc == SLIM_USR_MC_GENERIC_ACK &&
		 mt == SLIM_MSG_MT_SRC_REFERRED_USER)) {
		slim_msg_response(&ctrl->ctrl, &buf[4], buf[3], len - 4);
		pm_runtime_mark_last_busy(ctrl->ctrl.dev);
	}
}

static void qcom_slim_ngd_rx_msgq_cb(void *args)
{
	struct qcom_slim_ngd_dma_desc *desc = args;
	struct qcom_slim_ngd_ctrl *ctrl = desc->ctrl;
	unsigned long flags;
	dma_cookie_t cookie;
	int ret = 0;

	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping))
		return;

	qcom_slim_ngd_rx(ctrl, (u8 *)desc->base);

	/* BAM prep/submit/issue are atomic; exclude gate closure until issued. */
	spin_lock_irqsave(&ctrl->irq_lock, flags);
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping) || !ctrl->dma_rx_channel)
		goto unlock;

	desc->desc = dmaengine_prep_slave_single(ctrl->dma_rx_channel,
					desc->phys, SLIM_MSGQ_BUF_LEN,
					DMA_DEV_TO_MEM,
					DMA_PREP_INTERRUPT);
	if (!desc->desc) {
		ret = -ENOMEM;
		goto unlock;
	}

	desc->desc->callback = qcom_slim_ngd_rx_msgq_cb;
	desc->desc->callback_param = desc;
	cookie = dmaengine_submit(desc->desc);
	if (dma_submit_error(cookie)) {
		ret = cookie;
		goto unlock;
	}
	dma_async_issue_pending(ctrl->dma_rx_channel);
unlock:
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);
	if (ret)
		dev_err_ratelimited(ctrl->dev, "Unable to rearm rx channel: %d\n", ret);
}

static int qcom_slim_ngd_post_rx_msgq(struct qcom_slim_ngd_ctrl *ctrl)
{
	struct qcom_slim_ngd_dma_desc *desc;
	int i;

	for (i = 0; i < QCOM_SLIM_NGD_DESC_NUM; i++) {
		desc = &ctrl->rx_desc[i];
		desc->phys = ctrl->rx_phys_base + i * SLIM_MSGQ_BUF_LEN;
		desc->ctrl = ctrl;
		desc->base = ctrl->rx_base + i * SLIM_MSGQ_BUF_LEN;
		desc->desc = dmaengine_prep_slave_single(ctrl->dma_rx_channel,
						desc->phys, SLIM_MSGQ_BUF_LEN,
						DMA_DEV_TO_MEM,
						DMA_PREP_INTERRUPT);
		if (!desc->desc) {
			dev_err(ctrl->dev, "Unable to prepare rx channel\n");
			return -EINVAL;
		}

		desc->desc->callback = qcom_slim_ngd_rx_msgq_cb;
		desc->desc->callback_param = desc;
		desc->desc->cookie = dmaengine_submit(desc->desc);
		if (dma_submit_error(desc->desc->cookie))
			return desc->desc->cookie;
	}
	dma_async_issue_pending(ctrl->dma_rx_channel);

	return 0;
}

static int qcom_slim_ngd_init_rx_msgq(struct qcom_slim_ngd_ctrl *ctrl)
{
	struct device *dev = ctrl->dev;
	int ret, size;

	ctrl->dma_rx_channel = dma_request_chan(dev, "rx");
	if (IS_ERR(ctrl->dma_rx_channel)) {
		dev_err(dev, "Failed to request RX dma channel");
		ret = PTR_ERR(ctrl->dma_rx_channel);
		ctrl->dma_rx_channel = NULL;
		return ret;
	}

	size = QCOM_SLIM_NGD_DESC_NUM * SLIM_MSGQ_BUF_LEN;
	ctrl->rx_base = dma_alloc_coherent(dev, size, &ctrl->rx_phys_base,
					   GFP_KERNEL);
	if (!ctrl->rx_base) {
		ret = -ENOMEM;
		goto rel_rx;
	}

	ret = qcom_slim_ngd_post_rx_msgq(ctrl);
	if (ret) {
		dev_err(dev, "post_rx_msgq() failed 0x%x\n", ret);
		goto rx_post_err;
	}

	return 0;

rx_post_err:
	dmaengine_terminate_sync(ctrl->dma_rx_channel);
	dma_free_coherent(dev, size, ctrl->rx_base, ctrl->rx_phys_base);
	ctrl->rx_base = NULL;
rel_rx:
	dma_release_channel(ctrl->dma_rx_channel);
	ctrl->dma_rx_channel = NULL;
	return ret;
}

static int qcom_slim_ngd_init_tx_msgq(struct qcom_slim_ngd_ctrl *ctrl)
{
	struct device *dev = ctrl->dev;
	unsigned long flags;
	int ret = 0;
	int size;

	ctrl->dma_tx_channel = dma_request_chan(dev, "tx");
	if (IS_ERR(ctrl->dma_tx_channel)) {
		dev_err(dev, "Failed to request TX dma channel");
		ret = PTR_ERR(ctrl->dma_tx_channel);
		ctrl->dma_tx_channel = NULL;
		return ret;
	}

	size = ((QCOM_SLIM_NGD_DESC_NUM + 1) * SLIM_MSGQ_BUF_LEN);
	ctrl->tx_base = dma_alloc_coherent(dev, size, &ctrl->tx_phys_base,
					   GFP_KERNEL);
	if (!ctrl->tx_base) {
		ret = -EINVAL;
		goto rel_tx;
	}

	spin_lock_irqsave(&ctrl->tx_buf_lock, flags);
	ctrl->tx_tail = 0;
	ctrl->tx_head = 0;
	spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);

	return 0;
rel_tx:
	dma_release_channel(ctrl->dma_tx_channel);
	ctrl->dma_tx_channel = NULL;
	return ret;
}

static int qcom_slim_ngd_init_dma(struct qcom_slim_ngd_ctrl *ctrl)
{
	int ret = 0;

	/* Have TX buffers ready before RX can queue a capability reply. */
	if (!ctrl->tx_base) {
		ret = qcom_slim_ngd_init_tx_msgq(ctrl);
		if (ret) {
			dev_err(ctrl->dev, "tx dma init failed\n");
			return ret;
		}
	}

	if (!ctrl->rx_base) {
		ret = qcom_slim_ngd_init_rx_msgq(ctrl);
		if (ret)
			dev_err(ctrl->dev, "rx dma init failed\n");
	}

	return ret;
}

static irqreturn_t qcom_slim_ngd_interrupt(int irq, void *d)
{
	struct qcom_slim_ngd_ctrl *ctrl = d;
	void __iomem *base;
	unsigned long flags;
	u32 stat;

	spin_lock_irqsave(&ctrl->irq_lock, flags);
	if (!READ_ONCE(ctrl->power_ready) || !ctrl->ngd) {
		spin_unlock_irqrestore(&ctrl->irq_lock, flags);
		dev_warn_once(ctrl->dev, "Interrupt received without power grant\n");
		return IRQ_NONE;
	}

	base = ctrl->ngd->base;
	stat = readl(base + NGD_INT_STAT);

	if ((stat & NGD_INT_MSG_BUF_CONTE) ||
		(stat & NGD_INT_MSG_TX_INVAL) || (stat & NGD_INT_DEV_ERR) ||
		(stat & NGD_INT_TX_NACKED_2)) {
		dev_err(ctrl->dev, "Error Interrupt received 0x%x\n", stat);
	}

	writel(stat, base + NGD_INT_CLR);
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);

	return IRQ_HANDLED;
}

static int qcom_slim_ngd_xfer_msg(struct slim_controller *sctrl,
				  struct slim_msg_txn *txn)
{
	struct qcom_slim_ngd_ctrl *ctrl = dev_get_drvdata(sctrl->dev);
	DECLARE_COMPLETION_ONSTACK(tx_sent);
	DECLARE_COMPLETION_ONSTACK(done);
	int ret, i;
	unsigned long time_left;
	u8 wbuf[SLIM_MSGQ_BUF_LEN];
	u8 rbuf[SLIM_MSGQ_BUF_LEN] = {0};
	struct slim_msg_txn saved_txn = *txn;
	struct slim_val_inf saved_msg;
	u32 *pbuf = NULL;
	u8 *puc;
	u8 la = txn->la;
	bool usr_msg = false, posted = false;

	if (txn->mt == SLIM_MSG_MT_CORE &&
		(txn->mc >= SLIM_MSG_MC_BEGIN_RECONFIGURATION &&
		 txn->mc <= SLIM_MSG_MC_RECONFIGURE_NOW))
		return 0;

	if (txn->dt == SLIM_MSG_DEST_ENUMADDR)
		return -EPROTONOSUPPORT;

	if (!txn->msg || txn->rl < 3 ||
	    txn->msg->num_bytes > SLIM_MSGQ_BUF_LEN ||
	    txn->rl > SLIM_MSGQ_BUF_LEN) {
		dev_err(ctrl->dev, "msg exceeds HW limit\n");
		return -EINVAL;
	}

	/*
	 * The message queues and DMA descriptors only exist while the
	 * controller keeps them allocated; a transfer against a released
	 * msgq would consume a ring slot over an unallocated tx base.
	 */
	mutex_lock(&ctrl->tx_lock);
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->stopping) ||
	    READ_ONCE(ctrl->restart_flags) || !ctrl->tx_base) {
		dev_err(ctrl->dev, "slim ctrl msgq unavailable,state:%d\n",
			ctrl->state);
		ret = -EIO;
		goto out_unlock;
	}

	pbuf = qcom_slim_ngd_tx_msg_get(ctrl, txn->rl, &tx_sent);
	if (!pbuf) {
		dev_err(ctrl->dev, "Message buffer unavailable\n");
		ret = -ENOMEM;
		goto out_unlock;
	}

	if (txn->mt == SLIM_MSG_MT_CORE &&
		(txn->mc == SLIM_MSG_MC_CONNECT_SOURCE ||
		txn->mc == SLIM_MSG_MC_CONNECT_SINK ||
		txn->mc == SLIM_MSG_MC_DISCONNECT_PORT)) {
		saved_msg = *txn->msg;
		txn->mt = SLIM_MSG_MT_DEST_REFERRED_USER;
		switch (txn->mc) {
		case SLIM_MSG_MC_CONNECT_SOURCE:
			txn->mc = SLIM_USR_MC_CONNECT_SRC;
			break;
		case SLIM_MSG_MC_CONNECT_SINK:
			txn->mc = SLIM_USR_MC_CONNECT_SINK;
			break;
		case SLIM_MSG_MC_DISCONNECT_PORT:
			txn->mc = SLIM_USR_MC_DISCONNECT_PORT;
			break;
		default:
			ret = -EINVAL;
			goto out_unlock;
		}

		usr_msg = true;
		i = 0;
		wbuf[i++] = txn->la;
		la = SLIM_LA_MGR;
		wbuf[i++] = txn->msg->wbuf[0];
		if (txn->mc != SLIM_USR_MC_DISCONNECT_PORT)
			wbuf[i++] = txn->msg->wbuf[1];

		txn->comp = &done;
		ret = slim_alloc_txn_tid(sctrl, txn);
		if (ret) {
			dev_err(ctrl->dev, "Unable to allocate TID\n");
			goto out_unlock;
		}

		wbuf[i++] = txn->tid;

		txn->msg->num_bytes = i;
		txn->msg->wbuf = wbuf;
		txn->msg->rbuf = rbuf;
		txn->rl = txn->msg->num_bytes + 4;
	}

	/* HW expects length field to be excluded */
	txn->rl--;
	puc = (u8 *)pbuf;
	*pbuf = 0;
	if (txn->dt == SLIM_MSG_DEST_LOGICALADDR) {
		*pbuf = SLIM_MSG_ASM_FIRST_WORD(txn->rl, txn->mt, txn->mc, 0,
				la);
		puc += 3;
	} else {
		*pbuf = SLIM_MSG_ASM_FIRST_WORD(txn->rl, txn->mt, txn->mc, 1,
				la);
		puc += 2;
	}

	if (slim_tid_txn(txn->mt, txn->mc))
		*(puc++) = txn->tid;

	if (slim_ec_txn(txn->mt, txn->mc)) {
		*(puc++) = (txn->ec & 0xFF);
		*(puc++) = (txn->ec >> 8) & 0xFF;
	}

	if (txn->msg && txn->msg->wbuf)
		memcpy(puc, txn->msg->wbuf, txn->msg->num_bytes);

	ret = qcom_slim_ngd_tx_msg_post(ctrl, pbuf, txn->rl);
	if (ret)
		goto out_unlock;
	posted = true;

	time_left = wait_for_completion_timeout(&tx_sent, HZ);
	if (!time_left) {
		dev_err(sctrl->dev, "TX timed out:MC:0x%x,mt:0x%x", txn->mc,
					txn->mt);
		ret = -ETIMEDOUT;
		goto out_unlock;
	}

	if (usr_msg) {
		time_left = wait_for_completion_timeout(&done, HZ);
		if (!time_left) {
			dev_err(sctrl->dev, "TX timed out:MC:0x%x,mt:0x%x",
				txn->mc, txn->mt);
			ret = -ETIMEDOUT;
			goto out_unlock;
		}
	}

	ret = usr_msg && !(rbuf[0] & BIT(5)) ? -EREMOTEIO : 0;
out_unlock:
	if (usr_msg) {
		/* Synchronizes with RX before done/rbuf/wbuf leave the stack. */
		slim_free_txn_tid(sctrl, txn);
		*txn->msg = saved_msg;
		*txn = saved_txn;
	}
	/* A late DMA callback must not complete a vanished stack object. */
	if (pbuf) {
		unsigned long flags;
		int index = ((void *)pbuf - ctrl->tx_base) / SLIM_MSGQ_BUF_LEN;

		spin_lock_irqsave(&ctrl->tx_buf_lock, flags);
		ctrl->txdesc[index].comp = NULL;
		/* An unsubmitted reservation has no callback to reclaim its slot. */
		if (!posted)
			ctrl->tx_tail = index;
		spin_unlock_irqrestore(&ctrl->tx_buf_lock, flags);
	}
	mutex_unlock(&ctrl->tx_lock);
	return ret;
}

static int qcom_slim_ngd_xfer_msg_sync(struct slim_controller *ctrl,
				       struct slim_msg_txn *txn)
{
	DECLARE_COMPLETION_ONSTACK(done);
	int ret;
	unsigned long time_left;

	ret = pm_runtime_resume_and_get(ctrl->dev);
	if (ret < 0) {
		slim_free_txn_tid(ctrl, txn);
		return ret;
	}
	txn->comp = &done;
	/* Zero is a NACK if an ACK payload is malformed or missing. */
	if (txn->msg->rbuf)
		memset(txn->msg->rbuf, 0, txn->msg->num_bytes);
	ret = qcom_slim_ngd_xfer_msg(ctrl, txn);
	if (!ret) {
		time_left = wait_for_completion_timeout(&done, HZ);
		if (!time_left)
			ret = -ETIMEDOUT;
		else if (txn->mc != SLIM_USR_MC_ADDR_QUERY &&
			 !(txn->msg->rbuf[0] & BIT(5)))
			ret = -EREMOTEIO;
	}
	/* Response removal and timeout cancellation share txn_lock. */
	slim_free_txn_tid(ctrl, txn);
	txn->comp = NULL;
	pm_runtime_mark_last_busy(ctrl->dev);
	pm_runtime_put_autosuspend(ctrl->dev);
	return ret;
}

static int qcom_slim_calc_coef(struct slim_stream_runtime *rt, int *exp)
{
	struct slim_controller *ctrl = rt->dev->ctrl;
	int coef;

	if (rt->ratem * ctrl->a_framer->superfreq < rt->rate)
		rt->ratem++;

	coef = rt->ratem;
	*exp = 0;

	/*
	 * CRM = Cx(2^E) is the formula we are using.
	 * Here C is the coffecient and E is the exponent.
	 * CRM is the Channel Rate Multiplier.
	 * Coefficeint should be either 1 or 3 and exponenet
	 * should be an integer between 0 to 9, inclusive.
	 */
	while (1) {
		while ((coef & 0x1) != 0x1) {
			coef >>= 1;
			*exp = *exp + 1;
		}

		if (coef <= 3)
			break;

		coef++;
	}

	/*
	 * we rely on the coef value (1 or 3) to set a bit
	 * in the slimbus message packet. This bit is
	 * BIT(5) which is the segment rate coefficient.
	 */
	if (coef == 1) {
		if (*exp > 9)
			return -EIO;
		coef = 0;
	} else {
		if (*exp > 8)
			return -EIO;
		coef = 1;
	}

	return coef;
}

static int qcom_slim_ngd_stream_ack(struct slim_controller *ctrl, u8 mc,
				    u8 *wbuf, unsigned int len, unsigned int tid_pos)
{
	u8 rbuf[SLIM_MSGQ_BUF_LEN] = {0};
	struct slim_val_inf msg = {0, len, rbuf, wbuf, NULL};
	struct slim_msg_txn txn = {
		.mt = SLIM_MSG_MT_DEST_REFERRED_USER,
		.dt = SLIM_MSG_DEST_LOGICALADDR,
		.la = SLIM_LA_MGR,
		.mc = mc,
		.rl = len + 4,
		.msg = &msg,
	};
	int ret;

	ret = slim_alloc_txn_tid(ctrl, &txn);
	if (ret)
		return ret;
	wbuf[tid_pos] = txn.tid;
	ret = qcom_slim_ngd_xfer_msg_sync(ctrl, &txn);
	if (ret)
		dev_err(ctrl->dev, "satellite command 0x%x failed: %d\n", mc, ret);
	return ret;
}

static int qcom_slim_ngd_stream_reconfigure(struct slim_device *sdev)
{
	u8 wbuf[2] = {0, sdev->laddr};

	return qcom_slim_ngd_stream_ack(sdev->ctrl, SLIM_USR_MC_RECONFIG_NOW,
					wbuf, sizeof(wbuf), 0);
}

static int qcom_slim_ngd_enable_stream(struct slim_stream_runtime *rt)
{
	struct slim_device *sdev = rt->dev;
	struct slim_controller *ctrl = sdev->ctrl;
	struct slim_channel *ch;
	u8 wbuf[SLIM_MSGQ_BUF_LEN];
	int i, ret, coef, exp;

	if (!rt->ports || rt->num_ports <= 0 || rt->num_ports > SLIM_MSGQ_BUF_LEN - 9 ||
	    !rt->rate || !rt->ratem || !sdev->is_laddr_valid)
		return -EINVAL;
	coef = qcom_slim_calc_coef(rt, &exp);
	if (coef < 0)
		return coef;
	ch = &rt->ports[0].ch;
	/* The satellite protocol packs data format above the 5-bit client ID. */
	wbuf[0] = (sdev->laddr & 0x1f) | (ch->data_fmt << 5);
	wbuf[1] = (rt->bps >> 2) | (ch->aux_fmt << 6) | (coef ? BIT(5) : 0);
	wbuf[2] = exp << 4 | rt->prot;
	wbuf[3] = ch->prrate | (rt->prot == SLIM_PROTO_ISO ? SLIM_CHANNEL_CONTENT_FL : 0);
	wbuf[4] = 0;
	for (i = 0; i < rt->num_ports; i++)
		wbuf[5 + i] = rt->ports[i].ch.id;

	/* Define/activate and RECONFIG_NOW are one bus-wide transaction pair. */
	mutex_lock(&ctrl->sched.m_reconf);
	ret = qcom_slim_ngd_stream_ack(ctrl, SLIM_USR_MC_DEF_ACT_CHAN,
				      wbuf, 5 + rt->num_ports, 4);
	if (!ret)
		ret = qcom_slim_ngd_stream_reconfigure(sdev);
	mutex_unlock(&ctrl->sched.m_reconf);
	return ret;
}

static int qcom_slim_ngd_disable_stream(struct slim_stream_runtime *rt)
{
	struct slim_device *sdev = rt->dev;
	struct slim_controller *ctrl = sdev->ctrl;
	u8 wbuf[SLIM_MSGQ_BUF_LEN];
	int i, ret;

	if (!rt->ports || rt->num_ports <= 0 || rt->num_ports > SLIM_MSGQ_BUF_LEN - 6 ||
	    !sdev->is_laddr_valid)
		return -EINVAL;
	/* CAF SLIM_CH_REMOVE = 2, not a generic NEXT_REMOVE_CHANNEL message. */
	wbuf[0] = (2 << 6) | (sdev->laddr & 0x1f);
	wbuf[1] = 0;
	for (i = 0; i < rt->num_ports; i++)
		wbuf[2 + i] = rt->ports[i].ch.id;
	mutex_lock(&ctrl->sched.m_reconf);
	ret = qcom_slim_ngd_stream_ack(ctrl, SLIM_USR_MC_CHAN_CTRL,
				      wbuf, 2 + rt->num_ports, 1);
	if (!ret)
		ret = qcom_slim_ngd_stream_reconfigure(sdev);
	mutex_unlock(&ctrl->sched.m_reconf);
	return ret;
}

static int qcom_slim_ngd_get_laddr(struct slim_controller *ctrl,
				   struct slim_eaddr *ea, u8 *laddr)
{
	struct slim_val_inf msg =  {0};
	u8 failed_ea[6] = {0, 0, 0, 0, 0, 0};
	struct slim_msg_txn txn;
	u8 wbuf[10] = {0};
	u8 rbuf[10] = {0};
	int ret;

	txn.mt = SLIM_MSG_MT_DEST_REFERRED_USER;
	txn.dt = SLIM_MSG_DEST_LOGICALADDR;
	txn.la = SLIM_LA_MGR;
	txn.ec = 0;

	txn.mc = SLIM_USR_MC_ADDR_QUERY;
	txn.rl = 11;
	txn.msg = &msg;
	txn.msg->num_bytes = 7;
	txn.msg->wbuf = wbuf;
	txn.msg->rbuf = rbuf;

	ret = slim_alloc_txn_tid(ctrl, &txn);
	if (ret < 0)
		return ret;

	wbuf[0] = (u8)txn.tid;
	memcpy(&wbuf[1], ea, sizeof(*ea));

	ret = qcom_slim_ngd_xfer_msg_sync(ctrl, &txn);
	if (ret) {
		slim_free_txn_tid(ctrl, &txn);
		return ret;
	}

	if (!memcmp(rbuf, failed_ea, 6))
		return -ENXIO;

	*laddr = rbuf[6];

	return ret;
}

static int qcom_slim_ngd_exit_dma(struct qcom_slim_ngd_ctrl *ctrl)
{
	qcom_slim_ngd_set_power_ready(ctrl, false);
	if (ctrl->dma_rx_channel) {
		dmaengine_terminate_sync(ctrl->dma_rx_channel);
		dma_release_channel(ctrl->dma_rx_channel);
		ctrl->dma_rx_channel = NULL;
	}

	/* RX can no longer queue m_work. Keep BAM TX completion alive until
	 * the worker and any current transfer have stopped using its buffers.
	 */
	cancel_work_sync(&ctrl->m_work);
	mutex_lock(&ctrl->tx_lock);
	if (ctrl->dma_tx_channel) {
		dmaengine_terminate_sync(ctrl->dma_tx_channel);
		dma_release_channel(ctrl->dma_tx_channel);
		ctrl->dma_tx_channel = NULL;
	}

	ctrl->dma_tx_channel = ctrl->dma_rx_channel = NULL;

	if (ctrl->rx_base) {
		dma_free_coherent(ctrl->dev,
				  QCOM_SLIM_NGD_DESC_NUM * SLIM_MSGQ_BUF_LEN,
				  ctrl->rx_base, ctrl->rx_phys_base);
		ctrl->rx_base = NULL;
	}

	if (ctrl->tx_base) {
		dma_free_coherent(ctrl->dev,
				  (QCOM_SLIM_NGD_DESC_NUM + 1) *
					SLIM_MSGQ_BUF_LEN,
				  ctrl->tx_base, ctrl->tx_phys_base);
		ctrl->tx_base = NULL;
	}
	mutex_unlock(&ctrl->tx_lock);

	return 0;
}

static int qcom_slim_ngd_setup(struct qcom_slim_ngd_ctrl *ctrl)
{
	unsigned long flags;
	u32 cfg;
	int ret;

	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping))
		return -EIO;

	/* Both queues must be ready before advertising MSGQ support. */
	ret = qcom_slim_ngd_init_dma(ctrl);
	if (ret)
		return ret;

	/* DMA initialization sleeps, so recheck before touching gated MMIO. */
	spin_lock_irqsave(&ctrl->irq_lock, flags);
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping)) {
		ret = -EIO;
		goto unlock;
	}
	cfg = readl_relaxed(ctrl->ngd->base);

	/* By default enable message queues */
	cfg |= NGD_CFG_RX_MSGQ_EN;
	cfg |= NGD_CFG_TX_MSGQ_EN;

	/* Enable NGD if it's not already enabled*/
	if (!(cfg & NGD_CFG_ENABLE))
		cfg |= NGD_CFG_ENABLE;

	writel_relaxed(cfg, ctrl->ngd->base);
unlock:
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);
	return ret;
}

static int qcom_slim_ngd_validate_msgq_pipes(struct qcom_slim_ngd_ctrl *ctrl,
					  u32 status)
{
	static const char * const names[] = { "rx", "tx" };
	struct device_node *node = ctrl->dev->of_node;
	struct of_phandle_args dma;
	u32 rx_pipe = (status & NGD_RX_PIPE_MASK) >> 2;
	unsigned int i;
	int index, ret;

	/* Validate before requesting channels: their first reset may be gated. */
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		index = of_property_match_string(node, "dma-names", names[i]);
		if (index < 0)
			return index;
		ret = of_parse_phandle_with_args(node, "dmas", "#dma-cells",
						index, &dma);
		if (ret)
			return ret;
		of_node_put(dma.np);
		if (dma.args_count != 1 || dma.args[0] != rx_pipe + i) {
			dev_err(ctrl->dev,
				"%s DMA pipe mismatch: status=0x%x expected=%u\n",
				names[i], status, rx_pipe + i);
			return -EINVAL;
		}
	}

	dev_info_ratelimited(ctrl->dev,
		"NGD MSGQ: status=0x%x rx=%u tx=%u DT match\n",
		status, rx_pipe, rx_pipe + 1);
	return 0;
}

static int qcom_slim_ngd_power_up(struct qcom_slim_ngd_ctrl *ctrl)
{
	enum qcom_slim_ngd_state cur_state = ctrl->state;
	struct qcom_slim_ngd *ngd = ctrl->ngd;
	u32 laddr, rx_msgq;
	int ret = 0;
	unsigned long flags, time_left;

	if (ctrl->state == QCOM_SLIM_NGD_CTRL_DOWN) {
		time_left = wait_for_completion_timeout(&ctrl->qmi.qmi_comp, HZ);
		if (!time_left)
			return -EREMOTEIO;
	}

	/*
	 * The NGD register block is gated until the DSP slim service grants
	 * the power vote; with the gate closed even reads fault with a
	 * synchronous external abort. Vote first and bail out untouched on
	 * a rejection; the vote is retried when the service re-announces or
	 * the runtime resume runs again.
	 */
	if (ctrl->state == QCOM_SLIM_NGD_CTRL_ASLEEP ||
		ctrl->state == QCOM_SLIM_NGD_CTRL_DOWN) {
		int retries = 0;

		qcom_slim_ngd_set_power_ready(ctrl, false);
retry_power_vote:
		if (READ_ONCE(ctrl->restart_flags) || READ_ONCE(ctrl->stopping))
			return -EREMOTEIO;
		ret = qcom_slim_qmi_power_request(ctrl, true);
		if (ret) {
			dev_warn_ratelimited(ctrl->dev,
				"SLIM QMI power request failed:%d, retry:%d\n",
				ret, retries);
			/* Initial DOWN is not a subsystem restart. Balance the
			 * failed vote unless a restart or service loss was reported.
			 */
			if (!READ_ONCE(ctrl->restart_flags)) {
				qcom_slim_qmi_power_request(ctrl, false);
			}
			if (retries < INIT_MX_RETRIES &&
			    !READ_ONCE(ctrl->restart_flags)) {
				retries++;
				msleep(DEF_RETRY_MS);
				goto retry_power_vote;
			}
			if (ctrl->state != QCOM_SLIM_NGD_CTRL_DOWN)
				ctrl->state = QCOM_SLIM_NGD_CTRL_ASLEEP;
			return ret;
		}
	}

	if (!ctrl->active_vote || !qcom_slim_ngd_set_power_ready(ctrl, true))
		return -EREMOTEIO;

	spin_lock_irqsave(&ctrl->irq_lock, flags);
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping)) {
		spin_unlock_irqrestore(&ctrl->irq_lock, flags);
		return -EREMOTEIO;
	}
	ctrl->ver = readl_relaxed(ctrl->base);
	/* Version info in 16 MSbits */
	ctrl->ver >>= 16;

	laddr = readl_relaxed(ngd->base + NGD_STATUS);
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);
	ret = qcom_slim_ngd_validate_msgq_pipes(ctrl, laddr);
	if (ret)
		return ret;
	if (laddr & NGD_LADDR) {
		/*
		 * external MDM restart case where ADSP itself was active framer
		 * For example, modem restarted when playback was active
		 */
		if (cur_state == QCOM_SLIM_NGD_CTRL_AWAKE) {
			dev_info(ctrl->dev, "Subsys restart: ADSP active framer\n");
			return 0;
		}
		return qcom_slim_ngd_setup(ctrl);
	}

	/*
	 * Reinitialize only when registers are not retained or when enumeration
	 * is lost for ngd.
	 */
	reinit_completion(&ctrl->reconf);
	WRITE_ONCE(ctrl->reconf_result, -ETIMEDOUT);

	spin_lock_irqsave(&ctrl->irq_lock, flags);
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping)) {
		spin_unlock_irqrestore(&ctrl->irq_lock, flags);
		return -EREMOTEIO;
	}
	writel_relaxed(DEF_NGD_INT_MASK, ngd->base + NGD_INT_EN);
	rx_msgq = readl_relaxed(ngd->base + NGD_RX_MSGQ_CFG);

	writel_relaxed(rx_msgq|SLIM_RX_MSGQ_TIMEOUT_VAL,
				ngd->base + NGD_RX_MSGQ_CFG);
	spin_unlock_irqrestore(&ctrl->irq_lock, flags);
	ret = qcom_slim_ngd_setup(ctrl);
	if (ret)
		return ret;

	time_left = wait_for_completion_timeout(&ctrl->reconf, HZ);
	if (!time_left) {
		dev_err(ctrl->dev, "capability exchange timed-out\n");
		return -ETIMEDOUT;
	}

	ret = READ_ONCE(ctrl->reconf_result);
	return ret;
}

static void qcom_slim_ngd_master_worker(struct work_struct *work)
{
	struct qcom_slim_ngd_ctrl *ctrl;
	struct slim_msg_txn txn;
	struct slim_val_inf msg = {0};
	int retries = 0;
	u8 wbuf[8];
	int ret = 0;

	ctrl = container_of(work, struct qcom_slim_ngd_ctrl, m_work);
	txn.dt = SLIM_MSG_DEST_LOGICALADDR;
	txn.ec = 0;
	txn.mc = SLIM_USR_MC_REPORT_SATELLITE;
	txn.mt = SLIM_MSG_MT_SRC_REFERRED_USER;
	txn.la = SLIM_LA_MGR;
	wbuf[0] = SAT_MAGIC_LSB;
	wbuf[1] = SAT_MAGIC_MSB;
	wbuf[2] = SAT_MSG_VER;
	wbuf[3] = SAT_MSG_PROT;
	txn.msg = &msg;
	txn.msg->wbuf = wbuf;
	txn.msg->num_bytes = 4;

	dev_info(ctrl->dev, "SLIM SAT: Rcvd master capability\n");

capability_retry:
	/* xfer_msg consumes rl; restore it for each bounded retry. */
	txn.rl = 8;
	ret = qcom_slim_ngd_xfer_msg(&ctrl->ctrl, &txn);
	if (!ret) {
		if (ctrl->state < QCOM_SLIM_NGD_CTRL_ASLEEP)
			dev_err(ctrl->dev, "unexpected state:%d\n", ctrl->state);
	} else if (ret == -EIO) {
		dev_err(ctrl->dev, "capability message NACKed, retrying\n");
		if (retries < INIT_MX_RETRIES && READ_ONCE(ctrl->power_ready) &&
		    !READ_ONCE(ctrl->restart_flags) && !READ_ONCE(ctrl->stopping)) {
			msleep(DEF_RETRY_MS);
			retries++;
			goto capability_retry;
		}
	} else {
		dev_err(ctrl->dev, "SLIM: capability TX failed:%d\n", ret);
	}

	/* The startup worker alone registers devices, after resume succeeds. */
	WRITE_ONCE(ctrl->reconf_result, ret);
	complete(&ctrl->reconf);
}

static int qcom_slim_ngd_update_device_status(struct device *dev, void *null)
{
	slim_report_absent(to_slim_device(dev));

	return 0;
}

static void qcom_slim_ngd_unprepare(struct qcom_slim_ngd_ctrl *ctrl)
{
	qcom_slim_ngd_exit_dma(ctrl);
	if (ctrl->active_vote && ctrl->qmi.handle &&
	    !READ_ONCE(ctrl->restart_flags)) {
		qcom_slim_qmi_power_request(ctrl, false);
	}
}

static int qcom_slim_ngd_runtime_resume(struct device *dev)
{
	struct qcom_slim_ngd_ctrl *ctrl = dev_get_drvdata(dev);
	int ret = 0;

	if (!ctrl->qmi.handle) {
		qcom_slim_ngd_set_power_ready(ctrl, false);
		return -ENODEV;
	}
	if (READ_ONCE(ctrl->restart_flags) || READ_ONCE(ctrl->stopping))
		ret = -EREMOTEIO;
	else if (ctrl->state >= QCOM_SLIM_NGD_CTRL_ASLEEP)
		ret = qcom_slim_ngd_power_up(ctrl);
	if (!ret && !READ_ONCE(ctrl->power_ready))
		ret = -EIO;
	if (ret) {
		qcom_slim_ngd_unprepare(ctrl);
		/* Did SSR cause this power up failure */
		if (ctrl->state != QCOM_SLIM_NGD_CTRL_DOWN)
			ctrl->state = QCOM_SLIM_NGD_CTRL_ASLEEP;
		else
			dev_err(ctrl->dev, "HW wakeup attempt during SSR\n");
	} else {
		ctrl->state = QCOM_SLIM_NGD_CTRL_AWAKE;
	}

	return ret;
}

/* Called with ssr_lock held; runtime callbacks never take that lock. */
static int qcom_slim_ngd_enable(struct qcom_slim_ngd_ctrl *ctrl, bool enable)
{
	struct device *dev = ctrl->ctrl.dev;
	bool pm_enabled = pm_runtime_enabled(dev);
	int ret = 0;

	if (!enable) {
		if (pm_enabled)
			pm_runtime_disable(dev);
		qcom_slim_ngd_set_power_ready(ctrl, false);
		ctrl->state = QCOM_SLIM_NGD_CTRL_DOWN;
		if (ctrl->registered) {
			slim_unregister_controller(&ctrl->ctrl);
			ctrl->registered = false;
		}
		qcom_slim_ngd_unprepare(ctrl);
		qcom_slim_qmi_exit(ctrl);
		pm_runtime_set_suspended(dev);
		if (pm_enabled)
			pm_runtime_enable(dev);
		return 0;
	}

	if (READ_ONCE(ctrl->stopping) || READ_ONCE(ctrl->restart_flags))
		return -EREMOTEIO;

	/* Each attempt owns one reference, including QMI/select failures. */
	pm_runtime_get_noresume(dev);
	if (!ctrl->registered || ctrl->state >= QCOM_SLIM_NGD_CTRL_ASLEEP) {
		if (pm_enabled)
			pm_runtime_disable(dev);
		/* Clear a previous failed resume's runtime_error for event retries. */
		pm_runtime_set_suspended(dev);
		if (pm_enabled)
			pm_runtime_enable(dev);
	}

	ret = qcom_slim_qmi_init(ctrl, false);
	if (ret) {
		dev_err(ctrl->dev, "qmi init fail, ret:%d, state:%d\n",
			ret, ctrl->state);
		goto err_enable;
	}
	complete_all(&ctrl->qmi.qmi_comp);
	if (pm_enabled)
		ret = pm_runtime_resume(dev);
	else
		ret = qcom_slim_ngd_runtime_resume(dev);
	if (ret < 0)
		goto err_enable;
	if (!READ_ONCE(ctrl->power_ready) || READ_ONCE(ctrl->restart_flags) ||
	    READ_ONCE(ctrl->stopping)) {
		ret = -EREMOTEIO;
		goto err_enable;
	}

	if (!ctrl->registered) {
		ret = slim_register_controller(&ctrl->ctrl);
		if (ret) {
			dev_err(ctrl->dev, "error adding slim controller\n");
			goto err_enable;
		}
		ctrl->registered = true;
		dev_info(ctrl->dev, "SLIM controller Registered\n");
	}
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return 0;

err_enable:
	dev_err_ratelimited(ctrl->dev, "Failed to enable NGD: %d\n", ret);
	if (pm_enabled)
		pm_runtime_disable(dev);
	qcom_slim_ngd_unprepare(ctrl);
	qcom_slim_qmi_exit(ctrl);
	ctrl->state = READ_ONCE(ctrl->restart_flags) ?
		QCOM_SLIM_NGD_CTRL_DOWN : QCOM_SLIM_NGD_CTRL_ASLEEP;
	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);
	if (pm_enabled)
		pm_runtime_enable(dev);
	return ret;
}

static int qcom_slim_ngd_qmi_new_server(struct qmi_handle *hdl,
					struct qmi_service *service)
{
	struct qcom_slim_ngd_qmi *qmi =
		container_of(hdl, struct qcom_slim_ngd_qmi, svc_event_hdl);
	struct qcom_slim_ngd_ctrl *ctrl =
		container_of(qmi, struct qcom_slim_ngd_ctrl, qmi);

	qmi->svc_info.sq_family = AF_QIPCRTR;
	qmi->svc_info.sq_node = service->node;
	qmi->svc_info.sq_port = service->port;
	clear_bit(QCOM_SLIM_NGD_QMI_DOWN, &ctrl->restart_flags);

	complete_all(&ctrl->qmi_up);

	/*
	 * The up-worker waits for this service for one second only, which a
	 * remote router or audio PD that starts late easily outlives; without
	 * a re-kick the controller would stay down forever. Stale worker
	 * invocations outside the DOWN and ASLEEP states are dropped in
	 * the worker itself.
	 */
	if (!READ_ONCE(ctrl->stopping))
		queue_work(ctrl->upwq, &ctrl->ngd_up_work);

	return 0;
}

static void qcom_slim_ngd_qmi_del_server(struct qmi_handle *hdl,
					 struct qmi_service *service)
{
	struct qcom_slim_ngd_qmi *qmi =
		container_of(hdl, struct qcom_slim_ngd_qmi, svc_event_hdl);
	struct qcom_slim_ngd_ctrl *ctrl =
		container_of(qmi, struct qcom_slim_ngd_ctrl, qmi);

	set_bit(QCOM_SLIM_NGD_QMI_DOWN, &ctrl->restart_flags);
	WRITE_ONCE(ctrl->reconnect_pending, true);
	qcom_slim_ngd_set_power_ready(ctrl, false);
	reinit_completion(&ctrl->qmi_up);
	qmi->svc_info.sq_node = 0;
	qmi->svc_info.sq_port = 0;
}

static const struct qmi_ops qcom_slim_ngd_qmi_svc_event_ops = {
	.new_server = qcom_slim_ngd_qmi_new_server,
	.del_server = qcom_slim_ngd_qmi_del_server,
};

static int qcom_slim_ngd_qmi_svc_event_init(struct qcom_slim_ngd_ctrl *ctrl)
{
	struct qcom_slim_ngd_qmi *qmi = &ctrl->qmi;
	int ret;

	ret = qmi_handle_init(&qmi->svc_event_hdl, 0,
				&qcom_slim_ngd_qmi_svc_event_ops, NULL);
	if (ret < 0) {
		dev_err(ctrl->dev, "qmi_handle_init failed: %d\n", ret);
		return ret;
	}

	ret = qmi_add_lookup(&qmi->svc_event_hdl, SLIMBUS_QMI_SVC_ID,
			SLIMBUS_QMI_SVC_V1, SLIMBUS_QMI_INS_ID);
	if (ret < 0) {
		dev_err(ctrl->dev, "qmi_add_lookup failed: %d\n", ret);
		qmi_handle_release(&qmi->svc_event_hdl);
	}
	if (!ret)
		ctrl->qmi_svc_started = true;
	return ret;
}

static void qcom_slim_ngd_qmi_svc_event_deinit(struct qcom_slim_ngd_ctrl *ctrl)
{
	if (ctrl->qmi_svc_started) {
		qmi_handle_release(&ctrl->qmi.svc_event_hdl);
		ctrl->qmi_svc_started = false;
	}
}

static struct platform_driver qcom_slim_ngd_driver;
#define QCOM_SLIM_NGD_DRV_NAME	"qcom,slim-ngd"

static const struct of_device_id qcom_slim_ngd_dt_match[] = {
	{
		.compatible = "qcom,slim-ngd-v1.5.0",
		.data = &ngd_v1_5_offset_info,
	},{
		.compatible = "qcom,slim-ngd-v2.1.0",
		.data = &ngd_v1_5_offset_info,
	},
	{}
};

MODULE_DEVICE_TABLE(of, qcom_slim_ngd_dt_match);

static void qcom_slim_ngd_down(struct qcom_slim_ngd_ctrl *ctrl)
{
	mutex_lock(&ctrl->ssr_lock);
	if (ctrl->ctrl.dev && !READ_ONCE(ctrl->stopping)) {
		if (ctrl->registered)
			device_for_each_child(ctrl->ctrl.dev, NULL,
					      qcom_slim_ngd_update_device_status);
		qcom_slim_ngd_enable(ctrl, false);
	}
	mutex_unlock(&ctrl->ssr_lock);
}

static void qcom_slim_ngd_up_worker(struct work_struct *work)
{
	struct qcom_slim_ngd_ctrl *ctrl;
	long time_left;

	ctrl = container_of(work, struct qcom_slim_ngd_ctrl, ngd_up_work);

	if (READ_ONCE(ctrl->stopping))
		return;

	/* Make sure qmi service is up before continuing */
	time_left = wait_for_completion_interruptible_timeout(&ctrl->qmi_up,
						msecs_to_jiffies(MSEC_PER_SEC));
	if (time_left <= 0) {
		dev_err(ctrl->dev, "QMI wait timeout\n");
		return;
	}

	/* Re-announcements may retry a failed enable, with a fresh QMI client.
	 * Successful stale invocations must not register the controller twice.
	 */
	mutex_lock(&ctrl->ssr_lock);
	if (!READ_ONCE(ctrl->stopping) && !READ_ONCE(ctrl->restart_flags)) {
		/* A QMI-only DEL/NEW also invalidates the selected client. */
		if (xchg(&ctrl->reconnect_pending, false))
			qcom_slim_ngd_enable(ctrl, false);
		if (!ctrl->registered || ctrl->state >= QCOM_SLIM_NGD_CTRL_ASLEEP)
			qcom_slim_ngd_enable(ctrl, true);
	}
	mutex_unlock(&ctrl->ssr_lock);
}

static int qcom_slim_ngd_ssr_pdr_notify(struct qcom_slim_ngd_ctrl *ctrl,
					unsigned long action)
{
	switch (action) {
	case QCOM_SSR_BEFORE_SHUTDOWN:
		set_bit(QCOM_SLIM_NGD_SSR_DOWN, &ctrl->restart_flags);
		qcom_slim_ngd_set_power_ready(ctrl, false);
		qcom_slim_ngd_down(ctrl);
		break;
	case SERVREG_SERVICE_STATE_DOWN:
		set_bit(QCOM_SLIM_NGD_PD_DOWN, &ctrl->restart_flags);
		qcom_slim_ngd_set_power_ready(ctrl, false);
		qcom_slim_ngd_down(ctrl);
		break;
	case QCOM_SSR_AFTER_POWERUP:
		clear_bit(QCOM_SLIM_NGD_SSR_DOWN, &ctrl->restart_flags);
		if (!READ_ONCE(ctrl->stopping))
			queue_work(ctrl->upwq, &ctrl->ngd_up_work);
		break;
	case SERVREG_SERVICE_STATE_UP:
		clear_bit(QCOM_SLIM_NGD_PD_DOWN, &ctrl->restart_flags);
		/* Retry only on an external UP event, never in an unbounded loop. */
		if (!READ_ONCE(ctrl->stopping))
			queue_work(ctrl->upwq, &ctrl->ngd_up_work);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static int qcom_slim_ngd_ssr_notify(struct notifier_block *nb,
				    unsigned long action,
				    void *data)
{
	struct qcom_slim_ngd_ctrl *ctrl = container_of(nb,
					       struct qcom_slim_ngd_ctrl, nb);

	return qcom_slim_ngd_ssr_pdr_notify(ctrl, action);
}

static void slim_pd_status(int state, char *svc_path, void *priv)
{
	struct qcom_slim_ngd_ctrl *ctrl = (struct qcom_slim_ngd_ctrl *)priv;

	qcom_slim_ngd_ssr_pdr_notify(ctrl, state);
}
static int of_qcom_slim_ngd_register(struct device *parent,
				     struct qcom_slim_ngd_ctrl *ctrl)
{
	const struct ngd_reg_offset_data *data;
	struct qcom_slim_ngd *ngd;
	const struct of_device_id *match;
	u32 id;
	int ret;

	match = of_match_node(qcom_slim_ngd_dt_match, parent->of_node);
	data = match->data;
	for_each_available_child_of_node_scoped(parent->of_node, node) {
		if (of_property_read_u32(node, "reg", &id))
			continue;
		if (!id || id > 2 ||
		    (u64)id * (data->offset + data->size) > ctrl->mmio_size)
			return dev_err_probe(parent, -EINVAL, "invalid NGD window %u\n", id);
		ctrl->qmi_instance = id >> 1;
		if (of_find_property(node, "qcom,ngd-instance", NULL)) {
			ret = of_property_read_u32(node, "qcom,ngd-instance",
						   &ctrl->qmi_instance);
			if (ret || ctrl->qmi_instance > 1)
				return dev_err_probe(parent, -EINVAL, "invalid QMI bus instance\n");
		}

		ngd = kzalloc_obj(*ngd);
		if (!ngd)
			return -ENOMEM;

		/* Hardware window IDs repeat on different physical controllers. */
		ngd->pdev = platform_device_alloc(QCOM_SLIM_NGD_DRV_NAME,
						  PLATFORM_DEVID_AUTO);
		if (!ngd->pdev) {
			kfree(ngd);
			return -ENOMEM;
		}
		ngd->id = id;
		ngd->pdev->dev.parent = parent;

		ret = device_set_driver_override(&ngd->pdev->dev,
						 QCOM_SLIM_NGD_DRV_NAME);
		if (ret) {
			platform_device_put(ngd->pdev);
			kfree(ngd);
			return ret;
		}
		platform_device_set_of_node(ngd->pdev, node);
		ngd->base = ctrl->base + ngd->id * data->offset +
					(ngd->id - 1) * data->size;
		ctrl->ngd = ngd;

		ret = platform_device_add(ngd->pdev);
		if (ret) {
			ctrl->ngd = NULL;
			platform_device_put(ngd->pdev);
			kfree(ngd);
			return ret;
		}

		return 0;
	}

	return -ENODEV;
}

static void qcom_slim_ngd_unregister(struct qcom_slim_ngd_ctrl *ctrl)
{
	struct qcom_slim_ngd *ngd = ctrl->ngd;

	platform_device_unregister(ngd->pdev);
	kfree(ngd);
	ctrl->ngd = NULL;
}

static int qcom_slim_ngd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_slim_ngd_ctrl *ctrl = dev_get_drvdata(dev->parent);
	int ret;

	ctrl->ctrl.dev = dev;

	platform_set_drvdata(pdev, ctrl);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	WRITE_ONCE(ctrl->stopping, false);
	ret = qcom_slim_ngd_qmi_svc_event_init(ctrl);
	if (ret) {
		dev_err(&pdev->dev, "QMI service registration failed:%d", ret);
		WRITE_ONCE(ctrl->stopping, true);
		cancel_work_sync(&ctrl->ngd_up_work);
		mutex_lock(&ctrl->ssr_lock);
		qcom_slim_ngd_enable(ctrl, false);
		mutex_unlock(&ctrl->ssr_lock);
		pm_runtime_dont_use_autosuspend(dev);
		pm_runtime_disable(dev);
	}

	return ret;
}

static int qcom_slim_ngd_ctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_slim_ngd_ctrl *ctrl;
	struct resource *res;
	int irq;
	int ret;
	struct pdr_service *pds;

	ctrl = devm_kzalloc(dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	dev_set_drvdata(dev, ctrl);

	ctrl->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(ctrl->base))
		return PTR_ERR(ctrl->base);
	ctrl->mmio_size = resource_size(res);


	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(dev, irq, qcom_slim_ngd_interrupt,
			       IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN,
			       "slim-ngd", ctrl);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "request IRQ failed\n");

	ctrl->dev = dev;
	ctrl->framer.rootfreq = SLIM_ROOT_FREQ >> 3;
	ctrl->framer.superfreq =
		ctrl->framer.rootfreq / SLIM_CL_PER_SUPERFRAME_DIV8;

	ctrl->ctrl.a_framer = &ctrl->framer;
	ctrl->ctrl.clkgear = SLIM_MAX_CLK_GEAR;
	ctrl->ctrl.get_laddr = qcom_slim_ngd_get_laddr;
	ctrl->ctrl.enable_stream = qcom_slim_ngd_enable_stream;
	ctrl->ctrl.disable_stream = qcom_slim_ngd_disable_stream;
	ctrl->ctrl.xfer_msg = qcom_slim_ngd_xfer_msg;
	ctrl->ctrl.wakeup = NULL;
	ctrl->state = QCOM_SLIM_NGD_CTRL_DOWN;
	set_bit(QCOM_SLIM_NGD_QMI_DOWN, &ctrl->restart_flags);

	mutex_init(&ctrl->tx_lock);
	mutex_init(&ctrl->ssr_lock);
	spin_lock_init(&ctrl->tx_buf_lock);
	spin_lock_init(&ctrl->irq_lock);
	ctrl->irq = irq;
	init_completion(&ctrl->reconf);
	init_completion(&ctrl->qmi.qmi_comp);
	init_completion(&ctrl->qmi_up);

	INIT_WORK(&ctrl->m_work, qcom_slim_ngd_master_worker);
	INIT_WORK(&ctrl->ngd_up_work, qcom_slim_ngd_up_worker);

	ctrl->mwq = create_singlethread_workqueue("ngd_master");
	if (!ctrl->mwq)
		return dev_err_probe(dev, -ENOMEM, "Failed to start master worker\n");

	/* power_up waits for m_work: it must never occupy the master queue. */
	ctrl->upwq = alloc_ordered_workqueue("ngd_up", 0);
	if (!ctrl->upwq) {
		ret = dev_err_probe(dev, -ENOMEM, "Failed to start up worker\n");
		goto err_destroy_mwq;
	}

	ctrl->pdr = pdr_handle_alloc(slim_pd_status, ctrl);
	if (IS_ERR(ctrl->pdr)) {
		ret = dev_err_probe(dev, PTR_ERR(ctrl->pdr), "Failed to init PDR handle\n");
		goto err_destroy_upwq;
	}

	ret = of_qcom_slim_ngd_register(dev, ctrl);
	if (ret)
		goto err_pdr_release;

	pds = pdr_add_lookup(ctrl->pdr, "avs/audio", "msm/adsp/audio_pd");
	if (IS_ERR(pds) && PTR_ERR(pds) != -EALREADY) {
		ret = dev_err_probe(dev, PTR_ERR(pds), "pdr add lookup failed\n");
		goto err_unregister_ngd;
	}

	ctrl->nb.notifier_call = qcom_slim_ngd_ssr_notify;
	ctrl->notifier = qcom_register_ssr_notifier("lpass", &ctrl->nb);
	if (IS_ERR(ctrl->notifier)) {
		ret = PTR_ERR(ctrl->notifier);
		goto err_unregister_ngd;
	}

	enable_irq(irq);

	return 0;

err_unregister_ngd:
	WRITE_ONCE(ctrl->stopping, true);
	pdr_handle_release(ctrl->pdr);
	qcom_slim_ngd_unregister(ctrl);
	goto err_destroy_upwq;
err_pdr_release:
	pdr_handle_release(ctrl->pdr);
err_destroy_upwq:
	cancel_work_sync(&ctrl->ngd_up_work);
	destroy_workqueue(ctrl->upwq);
err_destroy_mwq:
	cancel_work_sync(&ctrl->m_work);
	destroy_workqueue(ctrl->mwq);

	return ret;
}

static void qcom_slim_ngd_ctrl_remove(struct platform_device *pdev)
{
	struct qcom_slim_ngd_ctrl *ctrl = platform_get_drvdata(pdev);

	WRITE_ONCE(ctrl->stopping, true);
	pdr_handle_release(ctrl->pdr);
	qcom_unregister_ssr_notifier(ctrl->notifier, &ctrl->nb);

	qcom_slim_ngd_unregister(ctrl);

	cancel_work_sync(&ctrl->ngd_up_work);
	destroy_workqueue(ctrl->upwq);
	cancel_work_sync(&ctrl->m_work);
	destroy_workqueue(ctrl->mwq);
}

static void qcom_slim_ngd_remove(struct platform_device *pdev)
{
	struct qcom_slim_ngd_ctrl *ctrl = platform_get_drvdata(pdev);

	WRITE_ONCE(ctrl->stopping, true);
	qcom_slim_ngd_qmi_svc_event_deinit(ctrl);
	cancel_work_sync(&ctrl->ngd_up_work);
	mutex_lock(&ctrl->ssr_lock);
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	qcom_slim_ngd_enable(ctrl, false);
	ctrl->ctrl.dev = NULL;
	mutex_unlock(&ctrl->ssr_lock);
	qcom_slim_ngd_set_power_ready(ctrl, false);
	synchronize_irq(ctrl->irq);
}

static int __maybe_unused qcom_slim_ngd_runtime_idle(struct device *dev)
{
	struct qcom_slim_ngd_ctrl *ctrl = dev_get_drvdata(dev);

	if (ctrl->state == QCOM_SLIM_NGD_CTRL_AWAKE)
		ctrl->state = QCOM_SLIM_NGD_CTRL_IDLE;
	pm_request_autosuspend(dev);
	return -EAGAIN;
}

static int __maybe_unused qcom_slim_ngd_runtime_suspend(struct device *dev)
{
	struct qcom_slim_ngd_ctrl *ctrl = dev_get_drvdata(dev);
	int ret = 0;

	qcom_slim_ngd_exit_dma(ctrl);
	/* The queues are gone even if the remote INACTIVE request fails. */
	ctrl->state = QCOM_SLIM_NGD_CTRL_ASLEEP;
	if (!ctrl->qmi.handle)
		return 0;

	ret = qcom_slim_qmi_power_request(ctrl, false);
	if (ret)
		dev_warn_ratelimited(ctrl->dev,
			"INACTIVE vote failed: %d; queues suspended, remote power may remain\n",
			ret);

	/* Local teardown completed; resume must reacquire power and rebuild queues. */
	return 0;
}

static const struct dev_pm_ops qcom_slim_ngd_dev_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
	SET_RUNTIME_PM_OPS(
		qcom_slim_ngd_runtime_suspend,
		qcom_slim_ngd_runtime_resume,
		qcom_slim_ngd_runtime_idle
	)
};

static struct platform_driver qcom_slim_ngd_ctrl_driver = {
	.probe = qcom_slim_ngd_ctrl_probe,
	.remove = qcom_slim_ngd_ctrl_remove,
	.driver	= {
		.name = "qcom,slim-ngd-ctrl",
		.of_match_table = qcom_slim_ngd_dt_match,
	},
};

static struct platform_driver qcom_slim_ngd_driver = {
	.probe = qcom_slim_ngd_probe,
	.remove = qcom_slim_ngd_remove,
	.driver	= {
		.name = QCOM_SLIM_NGD_DRV_NAME,
		.pm = &qcom_slim_ngd_dev_pm_ops,
	},
};

static int qcom_slim_ngd_init(void)
{
	int ret;

	ret = platform_driver_register(&qcom_slim_ngd_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&qcom_slim_ngd_ctrl_driver);
	if (ret)
		platform_driver_unregister(&qcom_slim_ngd_driver);

	return ret;
}

static void qcom_slim_ngd_exit(void)
{
	platform_driver_unregister(&qcom_slim_ngd_ctrl_driver);
	platform_driver_unregister(&qcom_slim_ngd_driver);
}

module_init(qcom_slim_ngd_init);
module_exit(qcom_slim_ngd_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm SLIMBus NGD controller");
