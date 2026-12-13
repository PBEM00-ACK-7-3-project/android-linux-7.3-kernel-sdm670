// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPPO VOOC STM8S fast-charge MCU driver for the PBEM00 (R17).
 *
 * The STM8S at 0x26 on the charger I2C bus runs a VOOC 5V/4A session with
 * the adapter while the AP drives it through a single-wire GPIO protocol:
 * the MCU raises the data line, the AP clocks out 7 bits (a 0b101-prefixed
 * frame), and answers with 3 bits. During fast charging the MCU becomes the
 * active master of the shared gauge bus and only hands it back inside
 * ALLOW_READING windows, so the gauge driver is gated to cache-only access
 * in between. The MCU firmware (0x42) ships flashed and is never touched.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pm_wakeup.h>
#include <linux/power/bq27xxx_battery.h>
#include <linux/power/qcom_smbx_ext.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

/* one-wire frame codes from the MCU */
#define VOOC_NOTIFY_FAST_PRESENT		0x52
#define VOOC_NOTIFY_FAST_ABSENT			0x54
#define VOOC_NOTIFY_ALLOW_READING_IIC		0x58
#define VOOC_NOTIFY_NORMAL_TEMP_FULL		0x5A
#define VOOC_NOTIFY_LOW_TEMP_FULL		0x53
#define VOOC_NOTIFY_BAD_CONNECTED		0x59
#define VOOC_NOTIFY_TEMP_OVER			0x5C
#define VOOC_NOTIFY_BTB_TEMP_OVER		0x5D

/* BQ27411 gauge device type byte in the window reply */
#define DEVICE_TYPE_FOR_VOOC_BQ27411		1

#define VOOC_MODE				0
#define NORMAL_CHARGER_MODE			1

#define VOOC_FRAME_BITS				7
#define VOOC_FRAME_PREFIX			0x50	/* first 3 bits 0b101 */

/* bit timing, vendor values */
#define VOOC_CLK_LOW_US				1000
#define VOOC_CLK_HIGH_US			19000

#define VOOC_WATCHDOG_MS			25000

/* replies: 0x2 = keep normal fast current */
#define VOOC_REPLY_NORMAL			0x2
#define VOOC_REPLY_KEEP				0x1

/* trigger windows, 0.1degC / percent */
#define VOOC_TEMP_DEFAULT_LOW			120	/* 12.0degC */
#define VOOC_TEMP_DEFAULT_HIGH			450	/* 45.0degC */
#define VOOC_SOC_DEFAULT_LOW			1
#define VOOC_SOC_DEFAULT_HIGH			85

struct vooc_stm8s {
	struct device *dev;
	struct i2c_client *client;
	struct gpio_desc *sw1_gpio;	/* D+/D- mux */
	struct gpio_desc *reset_gpio;
	struct gpio_desc *clk_gpio;
	struct gpio_desc *data_gpio;
	struct gpio_desc *mcu_id_gpio;
	struct gpio_desc *chargerid_gpio;
	struct iio_channel *charger_id_chan;
	struct smb_chip *smb;
	struct bq27xxx_device_info *gauge;
	struct power_supply *batt_psy;
	struct power_supply *charger_psy;
	struct notifier_block psy_nb;

	struct delayed_work fastchg_work;
	struct delayed_work switch_work;
	struct delayed_work check_charger_work;
	struct work_struct watchdog_work;
	struct timer_list watchdog;
	struct wakeup_source *ws;
	int data_irq;

	struct mutex session_lock;	/* mode transitions and bit-banging */

	bool allow_reading;
	bool fastchg_started;
	bool fastchg_ing;
	bool fastchg_allow;
	bool fastchg_dummy_started;
	bool fastchg_to_normal;
	bool fastchg_to_warm;
	bool fastchg_low_temp_full;
	bool btb_temp_over;
	bool session_active;
	int dpdm_mode;

	unsigned int low_temp;
	unsigned int high_temp;
	unsigned int low_soc;
	unsigned int high_soc;
	int chargerid_volt;
	bool chargerid_volt_got;
};

/* ---- GPIO primitives (vendor opchg_set_* semantics) ---- */

static void vooc_clk_low(struct vooc_stm8s *v)
{
	gpiod_set_value_cansleep(v->clk_gpio, 0);
}

static void vooc_clk_high(struct vooc_stm8s *v)
{
	gpiod_set_value_cansleep(v->clk_gpio, 1);
}

static void vooc_data_input(struct vooc_stm8s *v)
{
	gpiod_direction_input(v->data_gpio);
}

static void vooc_data_output_low(struct vooc_stm8s *v)
{
	gpiod_direction_output(v->data_gpio, 0);
}

/* one clock edge: pull the clock low, sample the data line after it rises */
static int vooc_read_bit(struct vooc_stm8s *v)
{
	int bit;

	vooc_clk_low(v);
	usleep_range(VOOC_CLK_LOW_US, VOOC_CLK_LOW_US + 100);
	vooc_clk_high(v);
	usleep_range(VOOC_CLK_HIGH_US, VOOC_CLK_HIGH_US + 500);
	bit = gpiod_get_value(v->data_gpio);
	return bit;
}

static void vooc_reply_bit(struct vooc_stm8s *v, int bit)
{
	gpiod_set_value(v->data_gpio, bit);
	vooc_clk_low(v);
	usleep_range(VOOC_CLK_LOW_US, VOOC_CLK_LOW_US + 100);
	vooc_clk_high(v);
	usleep_range(VOOC_CLK_HIGH_US, VOOC_CLK_HIGH_US + 500);
}

/* reset pulse: low 5ms, high 10ms, low 5ms, ends low (idle) */
static void vooc_reset_mcu(struct vooc_stm8s *v)
{
	gpiod_direction_output(v->reset_gpio, 0);
	usleep_range(5000, 5500);
	gpiod_set_value(v->reset_gpio, 1);
	usleep_range(10000, 10500);
	gpiod_set_value(v->reset_gpio, 0);
	usleep_range(5000, 5500);
}

/* ---- session plumbing ---- */

static int vooc_switch_mode(struct vooc_stm8s *v, int mode)
{
	int rc = 0;

	guard(mutex)(&v->session_lock);

	if (mode == v->dpdm_mode)
		return 0;

	if (mode == VOOC_MODE) {
		/* sink-only first: the PMIC must not drive D+/D- (vendor order) */
		rc = qcom_pmic_typec_vooc_sink_lock(true);
		if (rc) {
			dev_err(v->dev, "sink-only latch failed rc=%d\n", rc);
			return rc;
		}
		gpiod_direction_output(v->sw1_gpio, 1);
		v->session_active = true;
		__pm_stay_awake(v->ws);
		enable_irq_wake(v->data_irq);
	} else {
		gpiod_direction_output(v->sw1_gpio, 0);
		v->session_active = false;
		disable_irq_wake(v->data_irq);
		__pm_relax(v->ws);
		/* D+/D- is back on the AP before ordinary DRP returns */
		qcom_pmic_typec_vooc_sink_lock(false);
	}
	v->dpdm_mode = mode;

	return rc;
}

static void vooc_chargerid_switch(struct vooc_stm8s *v, int value)
{
	if (!v->chargerid_gpio)
		return;

	gpiod_set_value_cansleep(v->chargerid_gpio, value);
	if (value) {
		msleep(20);
		if (!IS_ERR(v->charger_id_chan) &&
		    iio_read_channel_processed(v->charger_id_chan,
					       &v->chargerid_volt) >= 0) {
			v->chargerid_volt_got = true;
			dev_dbg(v->dev, "chargerid_volt %d\n", v->chargerid_volt);
		}
	} else {
		v->chargerid_volt_got = false;
	}
}

static int vooc_batt_read(struct vooc_stm8s *v, int psp, int *out)
{
	union power_supply_propval val = { 0, };

	if (!v->batt_psy) {
		v->batt_psy = power_supply_get_by_name("battery");
		if (!v->batt_psy)
			return -ENODEV;
	}

	if (power_supply_get_property(v->batt_psy, psp, &val) < 0)
		return -EINVAL;
	*out = val.intval;
	return 0;
}

static bool vooc_allow_fast_chg_real(struct vooc_stm8s *v)
{
	int online = 0, type = 0, temp = 0, soc = 0;
	union power_supply_propval val = { 0, };

	if (!v->charger_psy) {
		v->charger_psy = power_supply_get_by_name("pm660-charger");
		if (!v->charger_psy)
			return false;
	}

	if (power_supply_get_property(v->charger_psy, POWER_SUPPLY_PROP_ONLINE,
				      &val) < 0 || !val.intval)
		return false;
	online = val.intval;

	if (power_supply_get_property(v->charger_psy,
				      POWER_SUPPLY_PROP_USB_TYPE, &val) < 0)
		return false;
	type = val.intval;
	if (type != POWER_SUPPLY_USB_TYPE_DCP)
		return false;

	if (vooc_batt_read(v, POWER_SUPPLY_PROP_TEMP, &temp) < 0)
		return false;
	if (vooc_batt_read(v, POWER_SUPPLY_PROP_CAPACITY, &soc) < 0)
		return false;

	if (temp < (int)v->low_temp || temp > (int)v->high_temp)
		return false;
	if (soc < (int)v->low_soc || soc > (int)v->high_soc)
		return false;
	if (v->fastchg_to_normal)
		return false;

	return true;
}

static void vooc_stop_fastchg(struct vooc_stm8s *v)
{
	bool active;

	active = v->fastchg_started || v->fastchg_ing || v->fastchg_dummy_started ||
		 v->fastchg_to_normal || v->fastchg_to_warm || v->session_active;

	WRITE_ONCE(v->fastchg_allow, false);

	if (active) {
		timer_delete_sync(&v->watchdog);
		vooc_chargerid_switch(v, 0);
		WRITE_ONCE(v->btb_temp_over, false);
		vooc_switch_mode(v, NORMAL_CHARGER_MODE);
		vooc_reset_mcu(v);
	}

	WRITE_ONCE(v->allow_reading, true);
	WRITE_ONCE(v->fastchg_started, false);
	WRITE_ONCE(v->fastchg_ing, false);
	WRITE_ONCE(v->fastchg_dummy_started, false);
	WRITE_ONCE(v->fastchg_to_normal, false);
	WRITE_ONCE(v->fastchg_to_warm, false);
	WRITE_ONCE(v->fastchg_low_temp_full, false);

	if (active && v->smb && v->charger_psy)
		power_supply_changed(v->charger_psy);
}

static void vooc_watchdog_feed(struct vooc_stm8s *v)
{
	mod_timer(&v->watchdog, jiffies + msecs_to_jiffies(VOOC_WATCHDOG_MS));
}

static void vooc_watchdog_work(struct work_struct *work)
{
	struct vooc_stm8s *v = container_of(work, struct vooc_stm8s,
					    watchdog_work);

	dev_err(v->dev, "watchdog bark: cannot receive mcu data\n");
	vooc_stop_fastchg(v);
}

static void vooc_watchdog_fn(struct timer_list *t)
{
	struct vooc_stm8s *v = container_of(t, struct vooc_stm8s, watchdog);

	schedule_work(&v->watchdog_work);
}

static int vooc_reply_mcu_data(struct vooc_stm8s *v, int ret_info,
			       int device_type)
{
	int i;

	vooc_data_output_low(v);
	msleep(2);

	for (i = 0; i < 3; i++) {
		if (i == 0)
			vooc_reply_bit(v, ret_info >> 1);
		else if (i == 1)
			vooc_reply_bit(v, ret_info & 0x1);
		else
			vooc_reply_bit(v, device_type);
	}

	/* reopen the line and resync the clock for the next window */
	vooc_data_input(v);
	vooc_clk_low(v);
	usleep_range(10000, 10500);
	vooc_clk_high(v);
	usleep_range(25000, 25500);

	return 0;
}

/* -- the one-wire session state machine, vendor fastchg_func shape -- */

static void vooc_exit_session(struct vooc_stm8s *v)
{
	timer_delete_sync(&v->watchdog);
	vooc_chargerid_switch(v, 0);
	vooc_switch_mode(v, NORMAL_CHARGER_MODE);
	WRITE_ONCE(v->fastchg_started, false);
	WRITE_ONCE(v->fastchg_ing, false);
	if (v->smb)
		qcom_smbx_vooc_leave(v->smb);
	if (v->charger_psy)
		power_supply_changed(v->charger_psy);
	if (v->batt_psy)
		power_supply_changed(v->batt_psy);
}

static void vooc_fastchg_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct vooc_stm8s *v = container_of(dwork, struct vooc_stm8s,
					    fastchg_work);
	int i, bit, data = 0, ret_info;
	int volt = 0, temp = 0, soc = 0, curr = 0;
	bool was_active = READ_ONCE(v->fastchg_started) || READ_ONCE(v->fastchg_ing);

	if (qcom_smbx_input_suspended(v->smb)) {
		vooc_stop_fastchg(v);
		return;
	}

	/* a spurious edge: the line must idle high to start a frame */
	if (gpiod_get_value(v->data_gpio) != 1)
		return;

	disable_irq_nosync(v->data_irq);

	for (i = 0; i < VOOC_FRAME_BITS; i++) {
		bit = vooc_read_bit(v);
		data |= bit << (VOOC_FRAME_BITS - 1 - i);
		if (i == 2 && data != VOOC_FRAME_PREFIX) {
			/* frame did not start with 0b101 */
			dev_dbg(v->dev, "data err 0x%x\n", data);
			if (READ_ONCE(v->fastchg_started)) {
				WRITE_ONCE(v->allow_reading, true);
				vooc_exit_session(v);
				vooc_reset_mcu(v);
			}
			__pm_relax(v->ws);
			goto out;
		}
	}

	dev_dbg(v->dev, "recv data 0x%x\n", data);

	switch (data) {
	case VOOC_NOTIFY_FAST_PRESENT:
		__pm_stay_awake(v->ws);
		WRITE_ONCE(v->fastchg_ing, false);
		WRITE_ONCE(v->btb_temp_over, false);
		WRITE_ONCE(v->fastchg_allow, vooc_allow_fast_chg_real(v));
		if (READ_ONCE(v->fastchg_allow)) {
			/* handshake current cap, main charging stays on */
			if (v->smb)
				qcom_smbx_vooc_enter(v->smb);
			WRITE_ONCE(v->allow_reading, false);
			WRITE_ONCE(v->fastchg_started, true);
			WRITE_ONCE(v->fastchg_dummy_started, false);
		} else {
			/* dummy run: complete the handshake but refuse fast */
			WRITE_ONCE(v->allow_reading, true);
			WRITE_ONCE(v->fastchg_dummy_started, true);
			WRITE_ONCE(v->fastchg_started, false);
			vooc_chargerid_switch(v, 0);
			vooc_switch_mode(v, NORMAL_CHARGER_MODE);
		}
		vooc_watchdog_feed(v);
		ret_info = VOOC_REPLY_NORMAL;
		break;

	case VOOC_NOTIFY_ALLOW_READING_IIC:
		WRITE_ONCE(v->fastchg_ing, true);
		/* MCU handed the shared bus back: fresh gauge sample now */
		if (v->gauge) {
			bq27xxx_set_bus_access(v->gauge, true);
			bq27xxx_force_refresh(v->gauge);
		}
		if (vooc_batt_read(v, POWER_SUPPLY_PROP_VOLTAGE_NOW, &volt) < 0)
			volt = 0;
		if (vooc_batt_read(v, POWER_SUPPLY_PROP_TEMP, &temp) < 0)
			temp = 0;
		if (vooc_batt_read(v, POWER_SUPPLY_PROP_CURRENT_NOW, &curr) < 0)
			curr = 0;
		if (vooc_batt_read(v, POWER_SUPPLY_PROP_CAPACITY, &soc) < 0)
			soc = 0;

		if (v->smb)
			qcom_smbx_vooc_hold(v->smb);

		vooc_watchdog_feed(v);

		/* temperature escape hatch mid-session */
		if (temp > (int)v->high_temp + 50 || temp < (int)v->low_temp - 50) {
			vooc_exit_session(v);
			vooc_switch_mode(v, NORMAL_CHARGER_MODE);
		}
		ret_info = READ_ONCE(v->fastchg_started) ?
			   VOOC_REPLY_NORMAL : VOOC_REPLY_KEEP;
		break;

	case VOOC_NOTIFY_FAST_ABSENT:
		WRITE_ONCE(v->allow_reading, true);
		vooc_exit_session(v);
		vooc_reset_mcu(v);
		ret_info = VOOC_REPLY_NORMAL;
		break;

	case VOOC_NOTIFY_NORMAL_TEMP_FULL:
	case VOOC_NOTIFY_LOW_TEMP_FULL:
	case VOOC_NOTIFY_BAD_CONNECTED:
	case VOOC_NOTIFY_TEMP_OVER:
		WRITE_ONCE(v->allow_reading, true);
		WRITE_ONCE(v->fastchg_low_temp_full,
			   data == VOOC_NOTIFY_LOW_TEMP_FULL);
		WRITE_ONCE(v->fastchg_to_warm,
			   data == VOOC_NOTIFY_TEMP_OVER);
		WRITE_ONCE(v->fastchg_to_normal,
			   data == VOOC_NOTIFY_NORMAL_TEMP_FULL ||
			   data == VOOC_NOTIFY_BAD_CONNECTED);
		vooc_exit_session(v);
		vooc_reset_mcu(v);
		ret_info = VOOC_REPLY_NORMAL;
		break;

	case VOOC_NOTIFY_BTB_TEMP_OVER:
		WRITE_ONCE(v->fastchg_ing, false);
		WRITE_ONCE(v->btb_temp_over, true);
		vooc_watchdog_feed(v);
		ret_info = VOOC_REPLY_NORMAL;
		break;

	default:
		vooc_chargerid_switch(v, 0);
		vooc_switch_mode(v, NORMAL_CHARGER_MODE);
		vooc_reset_mcu(v);
		msleep(100);
		WRITE_ONCE(v->allow_reading, true);
		WRITE_ONCE(v->fastchg_started, false);
		WRITE_ONCE(v->fastchg_ing, false);
		WRITE_ONCE(v->btb_temp_over, false);
		if (v->smb)
			qcom_smbx_vooc_leave(v->smb);
		goto out;
	}

	/* answer inside the bus window; the gate closes before we return */
	if (v->gauge)
		bq27xxx_set_bus_access(v->gauge, false);

	vooc_reply_mcu_data(v, ret_info, DEVICE_TYPE_FOR_VOOC_BQ27411);

	if (data == VOOC_NOTIFY_FAST_ABSENT || data == VOOC_NOTIFY_ALLOW_READING_IIC)
		usleep_range(350000, 355000);

	/* settle before re-arming the edge source */
	vooc_data_input(v);
	enable_irq(v->data_irq);

	if (was_active != (READ_ONCE(v->fastchg_started) ||
			   READ_ONCE(v->fastchg_ing))) {
		if (v->charger_psy)
			power_supply_changed(v->charger_psy);
		if (v->batt_psy)
			power_supply_changed(v->batt_psy);
	}
	return;

out:
	/* error paths keep the line as input and re-arm immediately */
	vooc_data_input(v);
	enable_irq(v->data_irq);
}

/* -- adapter detection: DCP online -> try a VOOC session -- */

static void vooc_switch_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct vooc_stm8s *v = container_of(dwork, struct vooc_stm8s,
					    switch_work);
	bool allow;

	if (qcom_smbx_input_suspended(v->smb))
		return;

	if (v->dpdm_mode == VOOC_MODE) {
		if (!READ_ONCE(v->fastchg_started)) {
			allow = vooc_allow_fast_chg_real(v);
			WRITE_ONCE(v->fastchg_allow, allow);
		}
		return;
	}

	if (!v->charger_psy) {
		v->charger_psy = power_supply_get_by_name("pm660-charger");
		if (!v->charger_psy)
			return;
	}

	/* only probe the MCU path when a plain DCP wall adapter is present */
	allow = vooc_allow_fast_chg_real(v);
	WRITE_ONCE(v->fastchg_allow, allow);
	if (!allow)
		return;

	vooc_chargerid_switch(v, 1);
	if (vooc_switch_mode(v, VOOC_MODE)) {
		vooc_chargerid_switch(v, 0);
		return;
	}
	vooc_clk_high(v);
	vooc_reset_mcu(v);
	dev_info(v->dev, "VOOC session start (chargerid %d)\n",
		 v->chargerid_volt_got ? v->chargerid_volt : -1);
}

static void vooc_check_charger_out_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct vooc_stm8s *v = container_of(dwork, struct vooc_stm8s,
					    check_charger_work);
	union power_supply_propval val = { 0, };
	int usbin_mv = 0;

	if (!v->charger_psy || power_supply_get_property(v->charger_psy,
			POWER_SUPPLY_PROP_VOLTAGE_NOW, &val) < 0)
		return;
	usbin_mv = val.intval;
	if (usbin_mv >= 0 && usbin_mv < 2000) {
		if (!READ_ONCE(v->fastchg_started)) {
			vooc_chargerid_switch(v, 0);
			vooc_switch_mode(v, NORMAL_CHARGER_MODE);
			WRITE_ONCE(v->fastchg_dummy_started, false);
			WRITE_ONCE(v->fastchg_to_normal, false);
			WRITE_ONCE(v->fastchg_to_warm, false);
			WRITE_ONCE(v->fastchg_low_temp_full, false);
			power_supply_changed(v->batt_psy);
			dev_dbg(v->dev, "charger out, usbin %dmV\n", usbin_mv);
		}
	}
}

static irqreturn_t vooc_data_irq_handler(int irq, void *data)
{
	struct vooc_stm8s *v = data;

	schedule_delayed_work(&v->fastchg_work, 0);
	return IRQ_HANDLED;
}

/* battery/charger status changes re-evaluate the VOOC trigger */
static int vooc_psy_notifier(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	struct vooc_stm8s *v = container_of(nb, struct vooc_stm8s, psy_nb);
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc)
		return NOTIFY_DONE;

	if (strcmp(psy->desc->name, "pm660-charger") == 0 ||
	    strcmp(psy->desc->name, "battery") == 0)
		schedule_delayed_work(&v->switch_work, 0);

	return NOTIFY_DONE;
}

static int vooc_stm8s_probe(struct i2c_client *client)
{
	struct vooc_stm8s *v;
	struct device_node *gauge_np;
	struct i2c_client *gauge_client;
	unsigned int val;
	int rc;

	v = devm_kzalloc(&client->dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;

	v->dev = &client->dev;
	v->client = client;
	/* power-on state: the MCU is idle and D+/D- stays on the charger, so
	 * the zeroed mode would otherwise match VOOC_MODE and run the exit
	 * path (wake disable, sink unlock) on the first NORMAL transition. */
	v->dpdm_mode = NORMAL_CHARGER_MODE;
	mutex_init(&v->session_lock);

	v->sw1_gpio = devm_gpiod_get(v->dev, "switch1", GPIOD_OUT_LOW);
	if (IS_ERR(v->sw1_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->sw1_gpio),
				     "Couldn't get switch1 gpio\n");

	v->reset_gpio = devm_gpiod_get(v->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(v->reset_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->reset_gpio),
				     "Couldn't get reset gpio\n");

	v->clk_gpio = devm_gpiod_get(v->dev, "clock", GPIOD_OUT_HIGH);
	if (IS_ERR(v->clk_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->clk_gpio),
				     "Couldn't get clock gpio\n");

	v->data_gpio = devm_gpiod_get(v->dev, "data", GPIOD_IN);
	if (IS_ERR(v->data_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->data_gpio),
				     "Couldn't get data gpio\n");

	v->mcu_id_gpio = devm_gpiod_get_optional(v->dev, "mcu-id", GPIOD_IN);
	if (IS_ERR(v->mcu_id_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->mcu_id_gpio),
				     "Couldn't get mcu-id gpio\n");

	v->chargerid_gpio = devm_gpiod_get_optional(v->dev, "chargerid-switch",
						    GPIOD_OUT_LOW);
	if (IS_ERR(v->chargerid_gpio))
		return dev_err_probe(v->dev, PTR_ERR(v->chargerid_gpio),
				     "Couldn't get chargerid-switch gpio\n");

	v->charger_id_chan = devm_iio_channel_get(v->dev, "charger_id");
	if (IS_ERR(v->charger_id_chan))
		return dev_err_probe(v->dev, PTR_ERR(v->charger_id_chan),
				     "Couldn't get charger_id channel\n");

	/* Stock binds an identification pull state to this line only on some
	 * projects and defaults to the STM8S when it is absent; on this
	 * board the pin is un-driven and idles low, so the level is
	 * informative only and the I2C protocol decides the real identity. */
	if (v->mcu_id_gpio && gpiod_get_value(v->mcu_id_gpio) == 0)
		dev_info(v->dev,
			 "mcu-id low: un-driven line, assuming STM8S\n");

	v->smb = qcom_smbx_get_chip(v->dev->of_node);
	if (!v->smb)
		return dev_err_probe(v->dev, -EPROBE_DEFER,
				     "charger driver not ready\n");

	gauge_np = of_parse_phandle(v->dev->of_node, "qcom,gauge", 0);
	if (gauge_np) {
		gauge_client = of_find_i2c_device_by_node(gauge_np);
		of_node_put(gauge_np);
		if (gauge_client)
			v->gauge = i2c_get_clientdata(gauge_client);
	}
	if (!v->gauge)
		return dev_err_probe(v->dev, -EPROBE_DEFER,
				     "gauge driver not ready\n");

	rc = of_property_read_u32(v->dev->of_node, "qcom,vooc-low-temp", &val);
	v->low_temp = rc ? VOOC_TEMP_DEFAULT_LOW : val;
	rc = of_property_read_u32(v->dev->of_node, "qcom,vooc-high-temp", &val);
	v->high_temp = rc ? VOOC_TEMP_DEFAULT_HIGH : val;
	rc = of_property_read_u32(v->dev->of_node, "qcom,vooc-low-soc", &val);
	v->low_soc = rc ? VOOC_SOC_DEFAULT_LOW : val;
	rc = of_property_read_u32(v->dev->of_node, "qcom,vooc-high-soc", &val);
	v->high_soc = rc ? VOOC_SOC_DEFAULT_HIGH : val;

	v->ws = wakeup_source_register(v->dev, "vooc_stm8s");
	if (!v->ws)
		return -ENOMEM;

	timer_setup(&v->watchdog, vooc_watchdog_fn, 0);
	INIT_DELAYED_WORK(&v->fastchg_work, vooc_fastchg_work);
	INIT_DELAYED_WORK(&v->switch_work, vooc_switch_work);
	INIT_DELAYED_WORK(&v->check_charger_work, vooc_check_charger_out_work);
	INIT_WORK(&v->watchdog_work, vooc_watchdog_work);

	/* dormant at boot: clock idle high, D+/D- on the AP, one reset pulse */
	vooc_clk_high(v);
	gpiod_direction_output(v->sw1_gpio, 0);
	vooc_data_input(v);
	vooc_reset_mcu(v);

	v->data_irq = gpiod_to_irq(v->data_gpio);
	if (v->data_irq < 0)
		return v->data_irq;

	rc = devm_request_threaded_irq(v->dev, v->data_irq, NULL,
				       vooc_data_irq_handler,
				       IRQF_TRIGGER_RISING | IRQF_ONESHOT,
				       "vooc_mcu_data", v);
	if (rc)
		return dev_err_probe(v->dev, rc,
				     "Couldn't request data irq\n");

	i2c_set_clientdata(client, v);

	/* charger/battery property changes drive the trigger re-check */
	v->psy_nb.notifier_call = vooc_psy_notifier;
	rc = power_supply_reg_notifier(&v->psy_nb);
	if (rc)
		return dev_err_probe(v->dev, rc,
				     "Couldn't register psy notifier\n");

	v->charger_psy = power_supply_get_by_name("pm660-charger");

	schedule_delayed_work(&v->switch_work, msecs_to_jiffies(3000));

	dev_info(v->dev,
		 "STM8S VOOC probe ok, temp window %u..%u (0.1C), soc %u..%u%%\n",
		 v->low_temp, v->high_temp, v->low_soc, v->high_soc);
	return 0;
}

static void vooc_stm8s_remove(struct i2c_client *client)
{
	struct vooc_stm8s *v = i2c_get_clientdata(client);

	power_supply_unreg_notifier(&v->psy_nb);
	cancel_delayed_work_sync(&v->fastchg_work);
	cancel_delayed_work_sync(&v->switch_work);
	cancel_delayed_work_sync(&v->check_charger_work);
	cancel_work_sync(&v->watchdog_work);
	timer_delete_sync(&v->watchdog);

	vooc_chargerid_switch(v, 0);
	vooc_switch_mode(v, NORMAL_CHARGER_MODE);

	wakeup_source_unregister(v->ws);
}

static void vooc_stm8s_shutdown(struct i2c_client *client)
{
	struct vooc_stm8s *v = i2c_get_clientdata(client);

	if (!v)
		return;

	vooc_chargerid_switch(v, 0);
	vooc_switch_mode(v, NORMAL_CHARGER_MODE);
	msleep(10);
	if (READ_ONCE(v->fastchg_started)) {
		vooc_clk_high(v);
		msleep(10);
		vooc_reset_mcu(v);
	}
	msleep(80);
}

static const struct of_device_id vooc_stm8s_of_match[] = {
	{ .compatible = "oplus,stm8s-vooc" },
	{ }
};
MODULE_DEVICE_TABLE(of, vooc_stm8s_of_match);

static struct i2c_driver vooc_stm8s_driver = {
	.driver = {
		.name = "oplus-vooc-stm8s",
		.of_match_table = vooc_stm8s_of_match,
	},
	.probe = vooc_stm8s_probe,
	.remove = vooc_stm8s_remove,
	.shutdown = vooc_stm8s_shutdown,
};
module_i2c_driver(vooc_stm8s_driver);

MODULE_DESCRIPTION("OPPO VOOC STM8S fast-charge MCU driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
