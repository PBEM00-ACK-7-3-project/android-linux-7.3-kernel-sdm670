// SPDX-License-Identifier: GPL-2.0-only
/* Knowles IA6xx UART firmware transport and Special PDM microphone supply. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/serdev.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <sound/soc.h>

#include "ia6xx.h"

#define IA6XX_BOOT_BAUD		115200
#define IA6XX_FW_BAUD		2000000
#define IA6XX_MCLK_RATE		9600000
#define IA6XX_REPLY_MS		250
#define IA6XX_WRITE_MS		5000
#define IA6XX_SLEEP_MS		5000
#define IA6XX_SYNC		0x80000000
#define IA6XX_SET_BAUD		0x80194e20
#define IA6XX_BOOT_START		0x90040001
#define IA6XX_STOP_ROUTE	0x80330000
#define IA6XX_PDM_ON		0x80310007
#define IA6XX_FW_SLEEP		0x90100003
#define IA6XX_GET_EVENT		0x806d0000
#define IA6XX_NO_REPLY		BIT(28)

enum ia6xx_state {
	IA6XX_OFF,
	IA6XX_IDLE,
	IA6XX_PDM,
	IA6XX_ASLEEP,
};

struct ia6xx {
	struct serdev_device *serdev;
	struct gpio_desc *enable;
	struct clk *mclk;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pdm_active;
	struct pinctrl_state *pdm_sleep;
	const char *fw_name[2]; /* UART image, then hardware image. */
	struct mutex lock; /* State, UART transactions, pins and clock ownership. */
	spinlock_t rx_lock;
	DECLARE_KFIFO(rx, u8, 256);
	wait_queue_head_t rx_wait;
	struct delayed_work sleep_work;
	enum ia6xx_state state;
	bool rx_enabled;
	bool rx_overflow;
	bool uart_open;
	bool powered;
	bool clock_enabled;
	bool pins_active;
	bool pdm_ready;
	bool mic3_lease;
	bool mic4_lease;
	bool stopping;
	bool irq_enabled;
	int irq;
	int mic3_result;
	int mic4_result;
	int pdm_result; /* Published aggregate: 0 if unrequested or ready. */
};

static void ia6xx_rx_clear(struct ia6xx *ia)
{
	unsigned long flags;

	spin_lock_irqsave(&ia->rx_lock, flags);
	kfifo_reset(&ia->rx);
	ia->rx_overflow = false;
	spin_unlock_irqrestore(&ia->rx_lock, flags);
}

static size_t ia6xx_receive(struct serdev_device *serdev, const u8 *data,
			   size_t count)
{
	struct ia6xx *ia = serdev_device_get_drvdata(serdev);
	unsigned long flags;

	spin_lock_irqsave(&ia->rx_lock, flags);
	if (ia->rx_enabled && kfifo_in(&ia->rx, data, count) != count)
		ia->rx_overflow = true;
	spin_unlock_irqrestore(&ia->rx_lock, flags);
	wake_up(&ia->rx_wait);

	/* Never backpressure unsolicited data; overflow fails the transaction. */
	return count;
}

static const struct serdev_device_ops ia6xx_serdev_ops = {
	.receive_buf = ia6xx_receive,
	.write_wakeup = serdev_device_write_wakeup,
};

static bool ia6xx_rx_ready(struct ia6xx *ia)
{
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&ia->rx_lock, flags);
	ready = ia->rx_overflow || !kfifo_is_empty(&ia->rx);
	spin_unlock_irqrestore(&ia->rx_lock, flags);
	return ready;
}

static int ia6xx_read(struct ia6xx *ia, u8 *data, size_t len,
		      unsigned long deadline)
{
	unsigned long flags;
	size_t copied;
	long ret;

	while (len) {
		spin_lock_irqsave(&ia->rx_lock, flags);
		if (ia->rx_overflow) {
			spin_unlock_irqrestore(&ia->rx_lock, flags);
			return -EOVERFLOW;
		}
		copied = kfifo_out(&ia->rx, data, len);
		spin_unlock_irqrestore(&ia->rx_lock, flags);
		data += copied;
		len -= copied;
		if (!len)
			return 0;
		ret = (long)(deadline - jiffies);
		if (ret <= 0)
			return -ETIMEDOUT;
		ret = wait_event_interruptible_timeout(ia->rx_wait,
				ia6xx_rx_ready(ia), ret);
		if (ret < 0)
			return ret;
		if (!ret)
			return -ETIMEDOUT;
	}
	return 0;
}

static int ia6xx_read_byte(struct ia6xx *ia, u8 expected, bool leading_zero)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(IA6XX_REPLY_MS);
	u8 byte;
	int ret;

	ret = ia6xx_read(ia, &byte, 1, deadline);
	if (!ret && leading_zero && !byte)
		ret = ia6xx_read(ia, &byte, 1, deadline);
	if (ret)
		return ret;
	return byte == expected ? 0 : -EPROTO;
}

static int ia6xx_read_word(struct ia6xx *ia, u32 *reply, bool leading_zero)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(IA6XX_REPLY_MS);
	u8 data[4];
	int ret;

	ret = ia6xx_read(ia, data, 1, deadline);
	if (ret)
		return ret;
	if (leading_zero && !data[0])
		ret = ia6xx_read(ia, data, sizeof(data), deadline);
	else
		ret = ia6xx_read(ia, data + 1, sizeof(data) - 1, deadline);
	if (ret)
		return ret;
	*reply = get_unaligned_be32(data);
	return 0;
}

static int ia6xx_write(struct ia6xx *ia, const void *data, size_t len)
{
	ssize_t ret;

	ret = serdev_device_write(ia->serdev, data, len,
				 msecs_to_jiffies(IA6XX_WRITE_MS));
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -ETIMEDOUT;
}

static int ia6xx_write_word(struct ia6xx *ia, u32 command)
{
	__be32 wire = cpu_to_be32(command);

	return ia6xx_write(ia, &wire, sizeof(wire));
}

static void ia6xx_drain(struct ia6xx *ia)
{
	/* serdev exposes a bounded drain, but no transmitter-empty return value. */
	serdev_device_wait_until_sent(ia->serdev, msecs_to_jiffies(1000));
}

static int ia6xx_configure(struct ia6xx *ia, unsigned int baud)
{
	int ret;

	ia6xx_drain(ia);
	serdev_device_set_flow_control(ia->serdev, false);
	ret = serdev_device_set_parity(ia->serdev, SERDEV_PARITY_NONE);
	if (ret)
		return ret;
	ret = serdev_device_set_stopbits(ia->serdev, 2);
	if (ret)
		return ret;
	if (serdev_device_set_baudrate(ia->serdev, baud) != baud)
		return -EINVAL;
	return 0;
}

static void ia6xx_uart_close(struct ia6xx *ia)
{
	unsigned long flags;

	if (!ia->uart_open)
		return;
	serdev_device_close(ia->serdev);
	ia->uart_open = false;
	spin_lock_irqsave(&ia->rx_lock, flags);
	ia->rx_enabled = false;
	spin_unlock_irqrestore(&ia->rx_lock, flags);
	ia6xx_rx_clear(ia);
}

static int ia6xx_uart_open(struct ia6xx *ia, unsigned int baud)
{
	unsigned long flags;
	int ret;

	if (ia->uart_open)
		return 0;
	ia6xx_rx_clear(ia);
	spin_lock_irqsave(&ia->rx_lock, flags);
	ia->rx_enabled = true;
	spin_unlock_irqrestore(&ia->rx_lock, flags);
	ret = serdev_device_open(ia->serdev);
	if (ret) {
		spin_lock_irqsave(&ia->rx_lock, flags);
		ia->rx_enabled = false;
		spin_unlock_irqrestore(&ia->rx_lock, flags);
		return ret;
	}
	ia->uart_open = true;
	ret = ia6xx_configure(ia, baud);
	if (ret)
		ia6xx_uart_close(ia);
	return ret;
}

static void ia6xx_mask_irq(struct ia6xx *ia)
{
	if (ia->irq_enabled) {
		disable_irq_nosync(ia->irq);
		ia->irq_enabled = false;
	}
}

static void ia6xx_unmask_irq(struct ia6xx *ia)
{
	if (ia->irq > 0 && !ia->irq_enabled && !ia->stopping) {
		ia->irq_enabled = true;
		enable_irq(ia->irq);
	}
}

static void ia6xx_power_off(struct ia6xx *ia)
{
	ia6xx_mask_irq(ia);
	ia6xx_uart_close(ia); /* Controller owns UART active/sleep pinctrl. */
	if (ia->powered) {
		gpiod_set_value_cansleep(ia->enable, 0);
		msleep(150);
		usleep_range(50000, 55000);
		ia->powered = false;
	}
	ia->state = IA6XX_OFF;
	ia->pdm_ready = false;
}

static int ia6xx_power_on(struct ia6xx *ia)
{
	int ret;

	gpiod_set_value_cansleep(ia->enable, 1);
	ia->powered = true;
	msleep(50);
	ret = ia6xx_uart_open(ia, IA6XX_BOOT_BAUD);
	if (ret)
		return ret;
	usleep_range(50000, 55000);
	return 0;
}

static int ia6xx_command(struct ia6xx *ia, u32 command, bool leading_zero,
			 bool exact, u32 *response)
{
	u32 reply;
	int ret;

	ret = ia6xx_write_word(ia, command);
	if (ret)
		return ret;
	if (command & IA6XX_NO_REPLY) {
		ia6xx_drain(ia);
		return 0;
	}
	usleep_range(4000, 4500);
	ret = ia6xx_read_word(ia, &reply, leading_zero);
	if (ret)
		return ret;
	if ((reply >> 16) == 0xffff ||
	    (exact ? reply != command : (reply >> 16) != (command >> 16)))
		return -EPROTO;
	if (response)
		*response = reply;
	return 0;
}

static int ia6xx_wakeup(struct ia6xx *ia)
{
	const u8 zero = 0;
	int ret = -ETIMEDOUT;
	int attempt;

	for (attempt = 0; attempt < 4; attempt++) {
		ret = ia6xx_write(ia, &zero, 1);
		if (ret)
			return ret;
		ia6xx_drain(ia);
		usleep_range(15000, 16000);
		ia6xx_rx_clear(ia);
		ret = ia6xx_command(ia, IA6XX_SYNC, true, true, NULL);
		if (!ret)
			break;
	}
	return ret;
}

static int ia6xx_interface_detect(struct ia6xx *ia)
{
	const u8 zeros[2] = {};
	const u8 detect = 0xb7;
	int ret;

	ret = ia6xx_configure(ia, IA6XX_BOOT_BAUD);
	if (ret)
		return ret;
	ia6xx_rx_clear(ia);
	ret = ia6xx_write(ia, zeros, sizeof(zeros));
	if (ret)
		return ret;
	usleep_range(20000, 20500);
	ia6xx_rx_clear(ia);
	ret = ia6xx_write(ia, &detect, 1);
	if (ret)
		return ret;
	usleep_range(10000, 10050);
	return ia6xx_read_byte(ia, detect, true);
}

static int ia6xx_set_boot_baud(struct ia6xx *ia)
{
	const u8 zeros[4] = {};
	u32 reply;
	int ret;

	ret = ia6xx_write_word(ia, IA6XX_SET_BAUD);
	if (ret)
		return ret;
	ret = ia6xx_configure(ia, IA6XX_FW_BAUD);
	if (ret)
		return ret;
	usleep_range(5000, 5005);
	ret = ia6xx_write(ia, zeros, sizeof(zeros));
	if (ret)
		return ret;
	usleep_range(35000, 40000);
	ret = ia6xx_read_word(ia, &reply, true);
	if (ret)
		return ret;
	return reply == IA6XX_SET_BAUD ? 0 : -EPROTO;
}

static int ia6xx_boot_setup(struct ia6xx *ia, bool first)
{
	const u8 boot = 1;
	int ret;

	if (first) {
		ret = ia6xx_interface_detect(ia);
		if (ret)
			return ret;
		ret = ia6xx_set_boot_baud(ia);
		if (ret)
			return ret;
	}
	ret = ia6xx_write_word(ia, IA6XX_BOOT_START);
	if (ret)
		return ret;
	usleep_range(5000, 5005);
	ret = ia6xx_write(ia, &boot, 1);
	if (ret)
		return ret;
	usleep_range(20000, 20500);
	return ia6xx_read_byte(ia, boot, false);
}

static int ia6xx_boot_finish(struct ia6xx *ia)
{
	int attempt, ret;

	ia6xx_drain(ia);
	msleep(20);
	ret = ia6xx_configure(ia, IA6XX_FW_BAUD);
	if (ret)
		return ret;
	for (attempt = 0; attempt < 4; attempt++) {
		ia6xx_rx_clear(ia);
		ret = ia6xx_command(ia, IA6XX_SYNC, false, true, NULL);
		if (!ret)
			return 0;
		if (attempt != 3)
			ia6xx_wakeup(ia);
	}
	return ret;
}

static int ia6xx_load_firmware(struct ia6xx *ia)
{
	const struct firmware *uart_fw, *hw_fw;
	struct device *dev = &ia->serdev->dev;
	int attempt, ret;

	/* Do not block component registration, or pretend absent firmware is ready. */
	ret = request_firmware(&uart_fw, ia->fw_name[0], dev);
	if (ret)
		return ret;
	ret = request_firmware(&hw_fw, ia->fw_name[1], dev);
	if (ret)
		goto release_uart;
	if (uart_fw->size < 36 || hw_fw->size < 36 ||
	    get_unaligned_le32(uart_fw->data + 32) !=
	    get_unaligned_le32(hw_fw->data + 32)) {
		ret = -EINVAL;
		dev_err(dev, "Firmware pair has invalid or mismatched signatures\n");
		goto release_hw;
	}

	for (attempt = 0; attempt < 2; attempt++) {
		ret = ia6xx_power_on(ia);
		if (!ret)
			ret = ia6xx_boot_setup(ia, true);
		/* The entire files, including their AUDIENCE headers, go to the DSP. */
		if (!ret)
			ret = ia6xx_write(ia, hw_fw->data, hw_fw->size);
		if (!ret)
			ret = ia6xx_boot_setup(ia, false);
		if (!ret)
			ret = ia6xx_write(ia, uart_fw->data, uart_fw->size);
		if (!ret)
			ret = ia6xx_boot_finish(ia);
		ia6xx_uart_close(ia);
		if (!ret) {
			ia->state = IA6XX_IDLE;
			break;
		}
		dev_warn(dev, "Firmware boot attempt %d failed: %d\n", attempt + 1, ret);
		ia6xx_power_off(ia);
	}
release_hw:
	release_firmware(hw_fw);
release_uart:
	release_firmware(uart_fw);
	return ret;
}

static void ia6xx_clock_off(struct ia6xx *ia)
{
	if (ia->clock_enabled) {
		clk_disable_unprepare(ia->mclk);
		ia->clock_enabled = false;
	}
}

static int ia6xx_clock_on(struct ia6xx *ia)
{
	int ret;

	if (ia->clock_enabled)
		return 0;
	ret = clk_set_rate(ia->mclk, IA6XX_MCLK_RATE);
	if (ret)
		return ret;
	/* Unlike set_rate, prepare obtains the real DSP clock-enable ACK. */
	ret = clk_prepare_enable(ia->mclk);
	if (!ret)
		ia->clock_enabled = true;
	return ret;
}

/* Only the last pin lease may stop the shared clock or wake Special PDM. */
static int ia6xx_pdm_off(struct ia6xx *ia)
{
	int ret = 0;

	ia->pdm_ready = false;
	if (ia->pins_active) {
		ret = pinctrl_select_state(ia->pinctrl, ia->pdm_sleep);
		if (ret)
			return ret; /* Keep the real clock vote until pins are safe. */
		ia->pins_active = false;
		usleep_range(3000, 3500);
	}
	if (ia->state == IA6XX_PDM) {
		ret = ia6xx_uart_open(ia, IA6XX_FW_BAUD);
		if (!ret) {
			usleep_range(20000, 25000);
			ret = ia6xx_wakeup(ia);
			/* Do not clear PDM until the firmware acknowledges wake. */
			if (!ret)
				ia->state = IA6XX_IDLE;
		}
		ia6xx_uart_close(ia);
	}
	ia6xx_clock_off(ia);
	if (!ret && ia->state == IA6XX_IDLE && !ia->stopping)
		mod_delayed_work(system_wq, &ia->sleep_work,
				 msecs_to_jiffies(IA6XX_SLEEP_MS));
	return ret;
}

/* Recover a failed final release, without touching any live pin lease. */
static int ia6xx_recover_pins(struct ia6xx *ia)
{
	int ret;

	if (!ia->pins_active && ia->state != IA6XX_PDM)
		return 0;
	ret = ia6xx_pdm_off(ia);
	if (ret) {
		if (ia->pins_active)
			return ret;
		ia6xx_power_off(ia);
	}
	cancel_delayed_work(&ia->sleep_work);
	return 0;
}

static bool ia6xx_pins_ready(struct ia6xx *ia)
{
	return ia->pins_active && ia->clock_enabled;
}

static int ia6xx_mic3_on(struct ia6xx *ia)
{
	int ret, cleanup;

	if (ia->mic3_lease)
		return ia6xx_pins_ready(ia) ? 0 : -EIO;
	if (ia->mic4_lease) {
		if (!ia->pdm_ready || !ia6xx_pins_ready(ia))
			return -EIO;
		ia->mic3_lease = true;
		return 0;
	}
	ret = ia6xx_recover_pins(ia);
	if (ret)
		return ret;
	/* Standalone DMIC3 only needs the pins, never firmware or LDO power. */
	ia6xx_mask_irq(ia);
	ret = ia6xx_clock_on(ia);
	if (ret)
		return ret;
	ia->pins_active = true; /* Also tracks a partially applied active state. */
	ret = pinctrl_select_state(ia->pinctrl, ia->pdm_active);
	if (!ret) {
		ia->mic3_lease = true;
		return 0;
	}
	cleanup = ia6xx_pdm_off(ia);
	if (cleanup)
		dev_err(&ia->serdev->dev, "DMIC3 pin rollback failed: %d\n", cleanup);
	return ret;
}

static int ia6xx_pdm_on(struct ia6xx *ia)
{
	bool was_asleep;
	int ret, cleanup;

	if (ia->mic4_lease)
		return ia->pdm_ready && ia6xx_pins_ready(ia) ? 0 : -EIO;
	if (ia->mic3_lease) {
		/* Rejoin a retained, confirmed PDM mode without changing hardware. */
		if (ia->state == IA6XX_PDM && ia->pdm_ready && ia6xx_pins_ready(ia)) {
			ia->mic4_lease = true;
			return 0;
		}
		/* Live first-mode reconfiguration is not proven safe: restart PCM. */
		return -EBUSY;
	}
	ia6xx_mask_irq(ia);
	ret = ia6xx_recover_pins(ia);
	if (ret)
		return ret;
	if (ia->state == IA6XX_OFF) {
		ret = ia6xx_load_firmware(ia);
		if (ret)
			goto failed;
	}
	/* No LPI access in probe, and no LPASS vote during the UART upload. */
	ret = ia6xx_clock_on(ia);
	if (ret)
		goto failed;
	ia->pins_active = true; /* A failed partial selection needs rollback. */
	ret = pinctrl_select_state(ia->pinctrl, ia->pdm_sleep);
	if (ret)
		goto failed;
	ia->pins_active = false;
	was_asleep = ia->state == IA6XX_ASLEEP;
	ret = ia6xx_uart_open(ia, IA6XX_FW_BAUD);
	if (ret)
		goto failed;
	if (was_asleep) {
		ret = ia6xx_wakeup(ia);
		if (ret)
			goto failed;
		ia->state = IA6XX_IDLE;
	} else {
		/* Stock forces STOP even after the first, otherwise idle, boot. */
		ret = ia6xx_command(ia, IA6XX_STOP_ROUTE, true, false, NULL);
		if (ret)
			goto failed;
		usleep_range(25000, 26000);
	}
	ret = ia6xx_command(ia, IA6XX_PDM_ON, false, false, NULL);
	if (ret)
		goto failed;
	ia6xx_drain(ia);
	usleep_range(10000, 12000);
	ia->state = IA6XX_PDM;
	ia6xx_uart_close(ia);

	ia->pins_active = true;
	ret = pinctrl_select_state(ia->pinctrl, ia->pdm_active);
	if (!ret) {
		ia->pdm_ready = true;
		ia->mic4_lease = true;
		return 0;
	}
failed:
	cleanup = ia6xx_pdm_off(ia);
	if (cleanup)
		dev_err(&ia->serdev->dev, "PDM rollback failed: %d\n", cleanup);
	cancel_delayed_work(&ia->sleep_work);
	ia6xx_power_off(ia);
	if (!ia->pins_active)
		ia6xx_clock_off(ia);
	return ret;
}

static int ia6xx_release_pins(struct ia6xx *ia, bool special)
{
	if (special)
		ia->mic4_lease = false;
	else
		ia->mic3_lease = false;
	if (ia->mic3_lease || ia->mic4_lease)
		return 0;
	/* Mic4-off while Mic3 runs defers this entire sequence to Mic3-off. */
	return ia6xx_pdm_off(ia);
}

static void ia6xx_sleep_work(struct work_struct *work)
{
	struct ia6xx *ia = container_of(to_delayed_work(work), struct ia6xx, sleep_work);
	int ret;

	mutex_lock(&ia->lock);
	if (ia->stopping || ia->state != IA6XX_IDLE ||
	    ia->mic3_lease || ia->mic4_lease || ia->pins_active)
		goto out;
	ret = ia6xx_uart_open(ia, IA6XX_FW_BAUD);
	if (!ret)
		ret = ia6xx_command(ia, IA6XX_FW_SLEEP, false, false, NULL);
	if (!ret) {
		msleep(70);
		ia->state = IA6XX_ASLEEP;
	}
	ia6xx_uart_close(ia);
	if (!ret)
		ia6xx_unmask_irq(ia);
	else {
		dev_err(&ia->serdev->dev, "Firmware sleep failed: %d\n", ret);
		ia6xx_power_off(ia);
	}
out:
	mutex_unlock(&ia->lock);
}

static irqreturn_t ia6xx_irq_thread(int irq, void *data)
{
	struct ia6xx *ia = data;
	u32 event;
	int ret;

	mutex_lock(&ia->lock);
	if (!ia->irq_enabled || ia->stopping)
		goto out;
	ia6xx_mask_irq(ia);
	if (ia->state != IA6XX_ASLEEP && ia->state != IA6XX_IDLE)
		goto out;
	ret = ia6xx_uart_open(ia, IA6XX_FW_BAUD);
	if (!ret) {
		usleep_range(30000, 31000);
		/* Discard the unsolicited event word, then query its proven status. */
		ia6xx_rx_clear(ia);
		ret = ia6xx_command(ia, IA6XX_GET_EVENT, false, false, &event);
	}
	ia6xx_uart_close(ia);
	if (ret || (event & 0xffff) == 0xffff) {
		dev_err(&ia->serdev->dev, "Firmware event query failed: %d\n",
			ret ?: -EIO);
		ia6xx_power_off(ia);
	} else {
		/* Preserve event acknowledgement, not the vendor keyword-detection UAPI. */
		dev_dbg(&ia->serdev->dev, "Firmware event %#x\n", event & 0xffff);
		ia->state = IA6XX_IDLE;
		mod_delayed_work(system_wq, &ia->sleep_work,
				 msecs_to_jiffies(IA6XX_SLEEP_MS));
	}
out:
	mutex_unlock(&ia->lock);
	return IRQ_HANDLED;
}

int ia6xx_pdm_status(struct snd_soc_component *component)
{
	struct ia6xx *ia = snd_soc_component_get_drvdata(component);

	/* Do not touch UART, firmware, clocks or the driver mutex in PCM trigger. */
	return READ_ONCE(ia->pdm_result);
}
EXPORT_SYMBOL_GPL(ia6xx_pdm_status);

static int ia6xx_mic_event(struct snd_soc_dapm_widget *widget, int event,
			   bool special)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(widget->dapm);
	struct ia6xx *ia = snd_soc_component_get_drvdata(component);
	int *result = special ? &ia->mic4_result : &ia->mic3_result;
	int ret;

	if (event == SND_SOC_DAPM_PRE_PMU)
		WRITE_ONCE(ia->pdm_result, -EINPROGRESS);
	/* Never wait for a worker while holding the mutex it needs. */
	cancel_delayed_work_sync(&ia->sleep_work);
	mutex_lock(&ia->lock);
	if (ia->stopping)
		ret = -ESHUTDOWN;
	else if (event == SND_SOC_DAPM_PRE_PMU)
		ret = special ? ia6xx_pdm_on(ia) : ia6xx_mic3_on(ia);
	else
		ret = ia6xx_release_pins(ia, special);
	/* A failed PRE still has logical DAPM power; retain its exact error. */
	*result = event == SND_SOC_DAPM_PRE_PMU ? ret : 0;
	WRITE_ONCE(ia->pdm_result, ia->mic4_result ?: ia->mic3_result);
	mutex_unlock(&ia->lock);
	if (ret)
		dev_err(component->dev, "%s %s failed: %d\n", widget->name,
			event == SND_SOC_DAPM_PRE_PMU ? "enable" : "disable", ret);
	return ret;
}

static int ia6xx_mic4_event(struct snd_soc_dapm_widget *widget,
			    struct snd_kcontrol *control, int event)
{
	return ia6xx_mic_event(widget, event, true);
}

static int ia6xx_mic3_event(struct snd_soc_dapm_widget *widget,
			    struct snd_kcontrol *control, int event)
{
	return ia6xx_mic_event(widget, event, false);
}

static const struct snd_soc_dapm_widget ia6xx_widgets[] = {
	{
		/* Separate serial paths avoid combining the two audio endpoints. */
		.id = snd_soc_dapm_micbias,
		.name = "ADNC SPL Mode",
		.reg = SND_SOC_NOPM,
		.subseq = 0,
		.event = ia6xx_mic4_event,
		.event_flags = SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD,
	},
	{
		.id = snd_soc_dapm_micbias,
		.name = "DMIC3 Pin State",
		.reg = SND_SOC_NOPM,
		/* Combined power-up starts firmware before leasing shared pins. */
		.subseq = 1,
		.event = ia6xx_mic3_event,
		.event_flags = SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD,
	},
};

static const struct snd_soc_component_driver ia6xx_component = {
	.dapm_widgets = ia6xx_widgets,
	.num_dapm_widgets = ARRAY_SIZE(ia6xx_widgets),
};

static void ia6xx_cleanup(void *data)
{
	struct ia6xx *ia = data;
	int ret;

	mutex_lock(&ia->lock);
	ia->stopping = true;
	WRITE_ONCE(ia->pdm_result, -ESHUTDOWN);
	ia6xx_mask_irq(ia);
	mutex_unlock(&ia->lock);
	cancel_delayed_work_sync(&ia->sleep_work);
	if (ia->irq > 0)
		synchronize_irq(ia->irq);
	mutex_lock(&ia->lock);
	ret = ia6xx_pdm_off(ia);
	if (ret)
		dev_err(&ia->serdev->dev, "PDM shutdown failed: %d\n", ret);
	ia6xx_power_off(ia);
	/* Power removal also makes the mic safe if the pin controller failed. */
	ia6xx_clock_off(ia);
	mutex_unlock(&ia->lock);
}

static int ia6xx_suspend(struct device *dev)
{
	struct ia6xx *ia = dev_get_drvdata(dev);
	int ret = 0;

	cancel_delayed_work_sync(&ia->sleep_work);
	mutex_lock(&ia->lock);
	if (ia->mic3_lease || ia->mic4_lease || ia->state == IA6XX_PDM || ia->pins_active)
		ret = -EBUSY;
	else
		ia6xx_power_off(ia);
	mutex_unlock(&ia->lock);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ia6xx_pm_ops, ia6xx_suspend, NULL);

static int ia6xx_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct ia6xx *ia;
	int ret;

	ia = devm_kzalloc(dev, sizeof(*ia), GFP_KERNEL);
	if (!ia)
		return -ENOMEM;
	ia->serdev = serdev;
	mutex_init(&ia->lock);
	spin_lock_init(&ia->rx_lock);
	INIT_KFIFO(ia->rx);
	init_waitqueue_head(&ia->rx_wait);
	INIT_DELAYED_WORK(&ia->sleep_work, ia6xx_sleep_work);
	serdev_device_set_drvdata(serdev, ia);
	serdev_device_set_client_ops(serdev, &ia6xx_serdev_ops);

	if (device_property_string_array_count(dev, "firmware-name") != 2)
		return dev_err_probe(dev, -EINVAL, "Expected UART and hardware firmware names\n");
	ret = device_property_read_string_array(dev, "firmware-name", ia->fw_name, 2);
	if (ret < 0)
		return ret;
	ia->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ia->enable))
		return dev_err_probe(dev, PTR_ERR(ia->enable), "Missing LDO enable GPIO\n");
	ia->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(ia->mclk))
		return dev_err_probe(dev, PTR_ERR(ia->mclk), "Missing PDM pin access clock\n");
	ia->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(ia->pinctrl))
		return dev_err_probe(dev, PTR_ERR(ia->pinctrl), "Missing PDM pinctrl\n");
	ia->pdm_active = pinctrl_lookup_state(ia->pinctrl, "pdm-active");
	if (IS_ERR(ia->pdm_active))
		return dev_err_probe(dev, PTR_ERR(ia->pdm_active), "Missing active PDM pins\n");
	ia->pdm_sleep = pinctrl_lookup_state(ia->pinctrl, "pdm-sleep");
	if (IS_ERR(ia->pdm_sleep))
		return dev_err_probe(dev, PTR_ERR(ia->pdm_sleep), "Missing sleep PDM pins\n");

	if (device_property_present(dev, "interrupts") ||
	    device_property_present(dev, "interrupts-extended")) {
		ia->irq = of_irq_get(dev->of_node, 0);
		if (ia->irq <= 0)
			return dev_err_probe(dev, ia->irq ?: -EINVAL, "Invalid firmware IRQ\n");
		ret = devm_request_threaded_irq(dev, ia->irq, NULL, ia6xx_irq_thread,
				IRQF_ONESHOT | IRQF_NO_AUTOEN, dev_name(dev), ia);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot request firmware IRQ\n");
	}
	ret = devm_add_action_or_reset(dev, ia6xx_cleanup, ia);
	if (ret)
		return ret;
	/* Register last: devres removes DAPM before tearing down the transport. */
	return devm_snd_soc_register_component(dev, &ia6xx_component, NULL, 0);
}

static void ia6xx_shutdown(struct serdev_device *serdev)
{
	ia6xx_cleanup(serdev_device_get_drvdata(serdev));
}

static const struct of_device_id ia6xx_of_match[] = {
	{ .compatible = "knowles,ia6xx" },
	{}
};
MODULE_DEVICE_TABLE(of, ia6xx_of_match);

static struct serdev_device_driver ia6xx_driver = {
	.probe = ia6xx_probe,
	.shutdown = ia6xx_shutdown,
	.driver = {
		.name = "ia6xx-uart",
		.of_match_table = ia6xx_of_match,
		.pm = pm_sleep_ptr(&ia6xx_pm_ops),
	},
};
module_serdev_device_driver(ia6xx_driver);

MODULE_DESCRIPTION("Knowles IA6xx UART Special PDM microphone driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("audience/ia6xx/ia6xx-vs-uart.bin");
MODULE_FIRMWARE("audience/ia6xx/ia6xx-vs-hw.bin");
MODULE_FIRMWARE("audience/ia6xx/ia6xx-bargein-uart.bin");
MODULE_FIRMWARE("audience/ia6xx/ia6xx-bargein-hw.bin");
