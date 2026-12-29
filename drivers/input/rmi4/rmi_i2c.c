// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 */

#include <linux/i2c.h>
#include <linux/rmi.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <drm/drm_panel.h>
#include "rmi_driver.h"

#define BUFFER_SIZE_INCREMENT 32

/**
 * struct rmi_i2c_xport - stores information for i2c communication
 *
 * @xport: The transport interface structure
 * @client: The I2C client device structure
 *
 * @page_mutex: Locks current page to avoid changing pages in unexpected ways.
 * @page: Keeps track of the current virtual page
 *
 * @tx_buf: Buffer used for transmitting data to the sensor over i2c.
 * @tx_buf_size: Size of the buffer
 *
 * @supplies: Array of voltage regulators
 * @startup_delay: Milliseconds to pause after powering up the regulators
 */
struct rmi_i2c_xport {
	struct rmi_transport_dev xport;
	struct i2c_client *client;

	struct mutex page_mutex;
	int page;

	u8 *tx_buf;
	size_t tx_buf_size;

	struct regulator_bulk_data supplies[2];
	u32 startup_delay;
	struct gpio_desc *reset_gpiod;

	/* Panel-follower screen-state linkage. */
	struct drm_panel_follower panel_follower;
	struct work_struct panel_work;
	bool is_panel_follower;
	bool panel_work_finished;
	bool panel_off;
	/* True while the panel follower owns the suspend path. */
	bool follower_suspended;
};

#define RMI_PAGE_SELECT_REGISTER 0xff
#define RMI_I2C_PAGE(addr) (((addr) >> 8) & 0xff)

/*
 * rmi_set_page - Set RMI page
 * @xport: The pointer to the rmi_transport_dev struct
 * @page: The new page address.
 *
 * RMI devices have 16-bit addressing, but some of the transport
 * implementations (like SMBus) only have 8-bit addressing. So RMI implements
 * a page address at 0xff of every page so we can reliable page addresses
 * every 256 registers.
 *
 * The page_mutex lock must be held when this function is entered.
 *
 * Returns zero on success, non-zero on failure.
 */
static int rmi_set_page(struct rmi_i2c_xport *rmi_i2c, u8 page)
{
	struct i2c_client *client = rmi_i2c->client;
	u8 txbuf[2] = {RMI_PAGE_SELECT_REGISTER, page};
	int retval;

	retval = i2c_master_send(client, txbuf, sizeof(txbuf));
	if (retval != sizeof(txbuf)) {
		dev_err(&client->dev,
			"%s: set page failed: %d.", __func__, retval);
		return (retval < 0) ? retval : -EIO;
	}

	rmi_i2c->page = page;
	return 0;
}

/*
 * Any hardware reset or power cycle zeroes the chip's page register, so
 * the cached page must be invalidated or the next block access will land
 * on the wrong page.
 */
static void rmi_i2c_page_invalidate(struct rmi_i2c_xport *rmi_i2c)
{
	mutex_lock(&rmi_i2c->page_mutex);
	rmi_i2c->page = -1;
	mutex_unlock(&rmi_i2c->page_mutex);
}

static int rmi_i2c_write_block(struct rmi_transport_dev *xport, u16 addr,
			       const void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	size_t tx_size = len + 1;
	int retval;

	mutex_lock(&rmi_i2c->page_mutex);

	if (!rmi_i2c->tx_buf || rmi_i2c->tx_buf_size < tx_size) {
		if (rmi_i2c->tx_buf)
			devm_kfree(&client->dev, rmi_i2c->tx_buf);
		rmi_i2c->tx_buf_size = tx_size + BUFFER_SIZE_INCREMENT;
		rmi_i2c->tx_buf = devm_kzalloc(&client->dev,
					       rmi_i2c->tx_buf_size,
					       GFP_KERNEL);
		if (!rmi_i2c->tx_buf) {
			rmi_i2c->tx_buf_size = 0;
			retval = -ENOMEM;
			goto exit;
		}
	}

	rmi_i2c->tx_buf[0] = addr & 0xff;
	memcpy(rmi_i2c->tx_buf + 1, buf, len);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = i2c_master_send(client, rmi_i2c->tx_buf, tx_size);
	if (retval == tx_size)
		retval = 0;
	else if (retval >= 0)
		retval = -EIO;

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"write %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

static int rmi_i2c_read_block(struct rmi_transport_dev *xport, u16 addr,
			      void *buf, size_t len)
{
	struct rmi_i2c_xport *rmi_i2c =
		container_of(xport, struct rmi_i2c_xport, xport);
	struct i2c_client *client = rmi_i2c->client;
	u8 addr_offset = addr & 0xff;
	int retval;
	struct i2c_msg msgs[] = {
		{
			.addr	= client->addr,
			.len	= sizeof(addr_offset),
			.buf	= &addr_offset,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		},
	};

	mutex_lock(&rmi_i2c->page_mutex);

	if (RMI_I2C_PAGE(addr) != rmi_i2c->page) {
		retval = rmi_set_page(rmi_i2c, RMI_I2C_PAGE(addr));
		if (retval)
			goto exit;
	}

	retval = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (retval == ARRAY_SIZE(msgs))
		retval = 0; /* success */
	else if (retval >= 0)
		retval = -EIO;

exit:
	rmi_dbg(RMI_DEBUG_XPORT, &client->dev,
		"read %zd bytes at %#06x: %d (%*ph)\n",
		len, addr, retval, (int)len, buf);

	mutex_unlock(&rmi_i2c->page_mutex);
	return retval;
}

#define RMI_I2C_DT2W_DOZE_INTERVAL 3 /* 30ms, from the 4.9 gesture path */

static void rmi_i2c_panel_work(struct work_struct *work);
static const struct drm_panel_follower_funcs rmi_i2c_panel_follower_funcs;

static const struct rmi_transport_ops rmi_i2c_ops = {
	.write_block	= rmi_i2c_write_block,
	.read_block	= rmi_i2c_read_block,
};

#ifdef CONFIG_OF
static const struct of_device_id rmi_i2c_of_match[] = {
	{ .compatible = "syna,rmi4-i2c" },
	{},
};
MODULE_DEVICE_TABLE(of, rmi_i2c_of_match);
#endif

static void rmi_i2c_regulator_bulk_disable(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;

	/* Assert reset before cutting the rails: keeps the ESD diode of
	 * the reset pin from back-feeding the unpowered sensor. */
	if (rmi_i2c->reset_gpiod)
		gpiod_set_value_cansleep(rmi_i2c->reset_gpiod, 1);

	regulator_bulk_disable(ARRAY_SIZE(rmi_i2c->supplies),
			       rmi_i2c->supplies);
}

static void rmi_i2c_unregister_transport(void *data)
{
	struct rmi_i2c_xport *rmi_i2c = data;

	rmi_unregister_transport_device(&rmi_i2c->xport);
}

static int rmi_i2c_check_panel(struct device *dev)
{
	struct device_node *panel_node;
	struct drm_panel *panel;

	panel_node = of_parse_phandle(dev->of_node, "panel", 0);
	if (!panel_node)
		return dev_err_probe(dev, -ENODEV, "Invalid panel phandle\n");

	panel = of_drm_find_panel(panel_node);
	of_node_put(panel_node);
	if (IS_ERR(panel))
		return dev_err_probe(dev, PTR_ERR(panel), "Failed to find panel\n");

	drm_panel_put(panel);
	return 0;
}

static int rmi_i2c_probe(struct i2c_client *client)
{
	struct rmi_device_platform_data *pdata;
	struct rmi_device_platform_data *client_pdata =
					dev_get_platdata(&client->dev);
	struct rmi_i2c_xport *rmi_i2c;
	bool panel_follower;
	int error;

	rmi_i2c = devm_kzalloc(&client->dev, sizeof(struct rmi_i2c_xport),
				GFP_KERNEL);
	if (!rmi_i2c)
		return -ENOMEM;

	pdata = &rmi_i2c->xport.pdata;

	if (!client->dev.of_node && client_pdata)
		*pdata = *client_pdata;

	pdata->irq = client->irq;

	rmi_dbg(RMI_DEBUG_XPORT, &client->dev, "Probing %s.\n",
			dev_name(&client->dev));

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev,
			"adapter does not support required functionality\n");
		return -ENODEV;
	}

	/*
	 * Binding an RMI child retriggers deferred probes. Check the panel
	 * before powering up and creating children so that a missing panel
	 * cannot make this transport trigger its own retry.
	 */
	panel_follower = IS_REACHABLE(CONFIG_DRM) &&
			 drm_is_panel_follower(&client->dev);
	if (panel_follower && dev_of_node(&client->dev)) {
		error = rmi_i2c_check_panel(&client->dev);
		if (error)
			return error;
	}

	rmi_i2c->supplies[0].supply = "vdd";
	rmi_i2c->supplies[1].supply = "vio";
	error = devm_regulator_bulk_get(&client->dev,
					 ARRAY_SIZE(rmi_i2c->supplies),
					 rmi_i2c->supplies);
	if (error < 0)
		return error;

	error = regulator_bulk_enable(ARRAY_SIZE(rmi_i2c->supplies),
				       rmi_i2c->supplies);
	if (error < 0)
		return error;

	error = devm_add_action_or_reset(&client->dev,
					  rmi_i2c_regulator_bulk_disable,
					  rmi_i2c);
	if (error)
		return error;

	/*
	 * Hardware reset (TS_RESET is active low, GPIO_ACTIVE_LOW in DT).
	 * Deasserted before the startup delay so the sensor boots cleanly;
	 * power rails stay up afterwards.
	 */
	rmi_i2c->reset_gpiod = devm_gpiod_get_optional(&client->dev, "reset",
						       GPIOD_OUT_HIGH);
	if (IS_ERR(rmi_i2c->reset_gpiod))
		return PTR_ERR(rmi_i2c->reset_gpiod);

	if (rmi_i2c->reset_gpiod) {
		usleep_range(10000, 11000);
		gpiod_set_value_cansleep(rmi_i2c->reset_gpiod, 0);
	}

	of_property_read_u32(client->dev.of_node, "syna,startup-delay-ms",
			     &rmi_i2c->startup_delay);

	msleep(rmi_i2c->startup_delay);

	rmi_i2c->client = client;
	mutex_init(&rmi_i2c->page_mutex);

	rmi_i2c->xport.dev = &client->dev;
	rmi_i2c->xport.proto_name = "i2c";
	rmi_i2c->xport.ops = &rmi_i2c_ops;

	i2c_set_clientdata(client, rmi_i2c);

	/*
	 * Setting the page to zero will (a) make sure the PSR is in a
	 * known state, and (b) make sure we can talk to the device.
	 */
	error = rmi_set_page(rmi_i2c, 0);
	if (error) {
		dev_err(&client->dev, "Failed to set page select to 0\n");
		return error;
	}

	dev_info(&client->dev, "registering I2C-connected sensor\n");

	error = rmi_register_transport_device(&rmi_i2c->xport);
	if (error) {
		dev_err(&client->dev, "failed to register sensor: %d\n", error);
		return error;
	}

	error = devm_add_action_or_reset(&client->dev,
					  rmi_i2c_unregister_transport,
					  rmi_i2c);
	if (error)
		return error;

	/*
	 * Android screen-off keeps the AP awake and never suspends this
	 * device through SYSTEM_SLEEP_PM_OPS; the panel follower is the
	 * only reliable screen-state hook.  DT2W hands the wake role to
	 * the panel follower machine via the standard wakeup sysfs knob.
	 */
	if (panel_follower) {
		rmi_i2c->is_panel_follower = true;
		device_set_wakeup_capable(&client->dev, true);
		rmi_i2c->panel_follower.funcs = &rmi_i2c_panel_follower_funcs;
		INIT_WORK(&rmi_i2c->panel_work, rmi_i2c_panel_work);
		error = devm_drm_panel_add_follower(&client->dev,
						    &rmi_i2c->panel_follower);
		if (error)
			return dev_err_probe(&client->dev, error,
					     "Failed to add panel follower\n");
	}

	return 0;
}

/*
 * Panel-follower machine (F01 sleep only, rails stay up).
 *
 * Screen off + DT2W off: park the sensor in F01 SENSOR_SLEEP (0x81, the
 * value the stock 4.9 driver writes).  The AP keeps running, so the
 * SYSTEM_SLEEP_OPS never fire and this is the only power-down hook.
 * Screen off + DT2W on: keep the sensor in normal operation with the
 * wake-gesture IRQ armed; F12 parks it in doze (30ms interval) and the
 * PDC-mapped IRQ 100 wakes the AP.  Screen on: restore normal mode and
 * the 10ms doze interval.
 *
 * rmi_driver_suspend() unconditionally disable_irq()s, which would kill
 * the wake source in the DT2W state, so the machine never goes through
 * it while a panel follower owns the path.  SYSTEM_SLEEP_PM_OPS below
 * only run for non-follower devices (plain AP suspend without DT).
 *
 * The wake IRQ role follows device_may_wakeup(): rmi_f01_suspend()
 * selects F01 RESERVED1 (wake-on-gesture) vs SENSOR_SLEEP, and
 * rmi_disable_irq(enable_wake=true) arms enable_irq_wake() for the
 * deep-sleep case.  Both are driven off the same standard knob.
 */
static void rmi_i2c_panel_work(struct work_struct *work)
{
	struct rmi_i2c_xport *rmi_i2c = container_of(work, struct rmi_i2c_xport,
						     panel_work);
	struct rmi_device *rmi_dev = rmi_i2c->xport.rmi_dev;
	bool first = !dev_get_drvdata(&rmi_dev->dev);
	int ret;

	if (rmi_i2c->panel_off) {
		/*
		 * Screen off.  When DT2W is enabled (wakeup cap on) the
		 * sensor stays awake in gesture/doze mode; otherwise it
		 * takes F01 SENSOR_SLEEP.  rmi_driver_suspend(false) with
		 * wakeup-capable device writes RESERVED1 via F01 suspend;
		 * to force plain sleep when DT2W is off we drive F01
		 * directly through the function suspend callback below.
		 */
		if (device_may_wakeup(&rmi_i2c->client->dev)) {
			/* DT2W path: keep IRQ alive, enter doze via F01. */
			ret = rmi_f01_set_doze_interval(rmi_dev,
							RMI_I2C_DT2W_DOZE_INTERVAL);
			if (ret)
				dev_warn(&rmi_i2c->client->dev,
					 "DT2W doze interval failed: %d\n", ret);
			rmi_i2c->follower_suspended = false;
		} else {
			ret = rmi_driver_suspend(rmi_dev, false);
			if (ret)
				dev_warn(&rmi_i2c->client->dev,
					 "Screen-off suspend failed: %d\n", ret);
			rmi_i2c->follower_suspended = true;
		}
	} else {
		if (rmi_i2c->follower_suspended) {
			ret = rmi_driver_resume(rmi_dev, false);
			if (ret)
				dev_warn(&rmi_i2c->client->dev,
					 "Screen-on resume failed: %d\n", ret);
			/* The sensor may have been hard reset in between. */
			rmi_i2c_page_invalidate(rmi_i2c);
			rmi_i2c->follower_suspended = false;
		}
		WARN_ON_ONCE(first);
	}

	WRITE_ONCE(rmi_i2c->panel_work_finished, true);
	smp_wmb();
}

static int rmi_i2c_panel_follower_resume(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c = container_of(follower,
					struct rmi_i2c_xport, panel_follower);

	/* Sensor wake is quick, but keep it off the panel power-up path. */
	WRITE_ONCE(rmi_i2c->panel_work_finished, false);
	rmi_i2c->panel_off = false;
	schedule_work(&rmi_i2c->panel_work);

	return 0;
}

static int rmi_i2c_panel_follower_suspend(struct drm_panel_follower *follower)
{
	struct rmi_i2c_xport *rmi_i2c = container_of(follower,
					struct rmi_i2c_xport, panel_follower);

	cancel_work_sync(&rmi_i2c->panel_work);

	/* Match with rmi_i2c_panel_work(). */
	smp_rmb();
	if (!READ_ONCE(rmi_i2c->panel_work_finished))
		return 0;

	rmi_i2c->panel_off = true;
	WRITE_ONCE(rmi_i2c->panel_work_finished, false);
	schedule_work(&rmi_i2c->panel_work);

	return 0;
}

static const struct drm_panel_follower_funcs rmi_i2c_panel_follower_funcs = {
	.panel_prepared = rmi_i2c_panel_follower_resume,
	.panel_unpreparing = rmi_i2c_panel_follower_suspend,
	.panel_enabled = rmi_i2c_panel_follower_resume,
	.panel_disabling = rmi_i2c_panel_follower_suspend,
};

/* System sleep for devices without a panel-phandle (plain AP suspend). */
static int rmi_i2c_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->is_panel_follower)
		return 0;

	ret = rmi_driver_suspend(rmi_i2c->xport.rmi_dev, true);
	if (ret)
		dev_warn(dev, "Failed to suspend device: %d\n", ret);

	return ret;
}

static int rmi_i2c_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	if (rmi_i2c->is_panel_follower)
		return 0;

	ret = rmi_driver_resume(rmi_i2c->xport.rmi_dev, true);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	return ret;
}

static int rmi_i2c_runtime_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	ret = rmi_driver_suspend(rmi_i2c->xport.rmi_dev, false);
	if (ret)
		dev_warn(dev, "Failed to suspend device: %d\n", ret);

	return 0;
}

static int rmi_i2c_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct rmi_i2c_xport *rmi_i2c = i2c_get_clientdata(client);
	int ret;

	ret = rmi_driver_resume(rmi_i2c->xport.rmi_dev, false);
	if (ret)
		dev_warn(dev, "Failed to resume device: %d\n", ret);

	return ret;
}

static const struct dev_pm_ops rmi_i2c_pm = {
	SYSTEM_SLEEP_PM_OPS(rmi_i2c_suspend, rmi_i2c_resume)
	RUNTIME_PM_OPS(rmi_i2c_runtime_suspend, rmi_i2c_runtime_resume, NULL)
};

static const struct i2c_device_id rmi_id[] = {
	{ .name = "rmi4_i2c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rmi_id);

static struct i2c_driver rmi_i2c_driver = {
	.driver = {
		.name	= "rmi4_i2c",
		.pm	= pm_ptr(&rmi_i2c_pm),
		.of_match_table = of_match_ptr(rmi_i2c_of_match),
	},
	.id_table	= rmi_id,
	.probe		= rmi_i2c_probe,
};

module_i2c_driver(rmi_i2c_driver);

MODULE_AUTHOR("Christopher Heiny <cheiny@synaptics.com>");
MODULE_AUTHOR("Andrew Duggan <aduggan@synaptics.com>");
MODULE_DESCRIPTION("RMI I2C driver");
MODULE_LICENSE("GPL");
