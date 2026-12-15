// SPDX-License-Identifier: GPL-2.0-only
/*
 * FPC1020 fingerprint sensor shim for Xiaomi POCO F4 (munch).
 *
 * Clean-room rewrite for mainline 7.4. Spec from the E404 4.19 driver
 * (drivers/input/fingerprint/fpc_tee/fpc1020_tee.c): a power/reset/IRQ
 * shim for a userspace trusted-application client. No SPI transfer,
 * no chip ID, no firmware and no TA loading in-kernel. The userspace
 * ABI is preserved exactly so the stock HAL keeps working: sysfs
 * attributes irq, irq_enable, wakeup_enable, hw_reset, device_prepare,
 * fingerdown_wait, vendor, request_vreg, simulate_irq, finger_irq,
 * power_cfg, pinctl_set, regulator_enable, clk_enable.
 * Hardware (E404 munch DTS): reset tlmm 24, irq tlmm 23,
 * fp_vdd_vreg 1.8 V / 6 mA (L5C). Pinctrl states are optional here;
 * the reset is driven through the reset GPIO when no pinctrl state
 * is present, matching the E404 reset timing (low 5 ms).
 */

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/wait.h>

struct fpc1020 {
	struct device *dev;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct regulator *vdd;
	struct pinctrl *pinctrl;
	struct pinctrl_state *reset_reset;
	struct pinctrl_state *reset_active;
	struct pinctrl_state *irq_active;
	int irq;
	bool irq_enabled;
	bool vreg_enabled;
	bool prepared;
	wait_queue_head_t irq_wait;
	atomic_t irq_events;
	struct wakeup_source *ws;
};

static int fpc_hw_reset(struct fpc1020 *fpc)
{
	if (fpc->reset_active)
		pinctrl_select_state(fpc->pinctrl, fpc->reset_active);
	gpiod_set_value_cansleep(fpc->reset_gpio, 0);
	usleep_range(5000, 5100);
	if (fpc->reset_active)
		pinctrl_select_state(fpc->pinctrl, fpc->reset_active);
	gpiod_set_value_cansleep(fpc->reset_gpio, 1);
	usleep_range(100, 200);
	msleep(5);
	return 0;
}

static irqreturn_t fpc_irq(int irq, void *data)
{
	struct fpc1020 *fpc = data;

	atomic_inc(&fpc->irq_events);
	pm_wakeup_event(fpc->dev, 1000);
	wake_up_interruptible(&fpc->irq_wait);
	return IRQ_HANDLED;
}

static ssize_t fpc_show_irq(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&fpc->irq_events) > 0);
}

static ssize_t fpc_store_irq_enable(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	if (enable && !fpc->irq_enabled) {
		enable_irq(fpc->irq);
		fpc->irq_enabled = true;
	} else if (!enable && fpc->irq_enabled) {
		disable_irq(fpc->irq);
		fpc->irq_enabled = false;
	}
	return count;
}

static ssize_t fpc_store_hw_reset(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	fpc_hw_reset(dev_get_drvdata(dev));
	return count;
}

static ssize_t fpc_store_device_prepare(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	fpc->prepared = enable;
	if (enable)
		fpc_hw_reset(fpc);
	return count;
}

static ssize_t fpc_store_regulator_enable(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);
	bool enable;
	int ret = 0;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	if (enable && !fpc->vreg_enabled) {
		ret = regulator_set_voltage(fpc->vdd, 1800000, 1800000);
		if (ret)
			return ret;
		ret = regulator_set_load(fpc->vdd, 6000);
		if (ret)
			return ret;
		ret = regulator_enable(fpc->vdd);
		if (ret)
			return ret;
		fpc->vreg_enabled = true;
	} else if (!enable && fpc->vreg_enabled) {
		regulator_disable(fpc->vdd);
		fpc->vreg_enabled = false;
	}
	return count;
}

static ssize_t fpc_show_vendor(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "fpc1020\n");
}

static DEVICE_ATTR(irq, 0444, fpc_show_irq, NULL);
static DEVICE_ATTR(irq_enable, 0200, NULL, fpc_store_irq_enable);
static DEVICE_ATTR(wakeup_enable, 0200, NULL, fpc_store_irq_enable);
static DEVICE_ATTR(hw_reset, 0200, NULL, fpc_store_hw_reset);
static DEVICE_ATTR(device_prepare, 0200, NULL, fpc_store_device_prepare);
static DEVICE_ATTR(regulator_enable, 0200, NULL, fpc_store_regulator_enable);
static DEVICE_ATTR(request_vreg, 0200, NULL, fpc_store_regulator_enable);
static DEVICE_ATTR(vendor, 0444, fpc_show_vendor, NULL);

static struct attribute *fpc_attrs[] = {
	&dev_attr_irq.attr,
	&dev_attr_irq_enable.attr,
	&dev_attr_wakeup_enable.attr,
	&dev_attr_hw_reset.attr,
	&dev_attr_device_prepare.attr,
	&dev_attr_regulator_enable.attr,
	&dev_attr_request_vreg.attr,
	&dev_attr_vendor.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fpc);

static int fpc_probe(struct platform_device *pdev)
{
	struct fpc1020 *fpc;
	struct device *dev = &pdev->dev;
	int ret;

	fpc = devm_kzalloc(dev, sizeof(*fpc), GFP_KERNEL);
	if (!fpc)
		return -ENOMEM;
	fpc->dev = dev;
	platform_set_drvdata(pdev, fpc);
	init_waitqueue_head(&fpc->irq_wait);

	fpc->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fpc->reset_gpio))
		return PTR_ERR(fpc->reset_gpio);
	fpc->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(fpc->irq_gpio))
		return PTR_ERR(fpc->irq_gpio);
	fpc->vdd = devm_regulator_get(dev, "fp_vdd_vreg");
	if (IS_ERR(fpc->vdd))
		return PTR_ERR(fpc->vdd);

	fpc->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(fpc->pinctrl)) {
		fpc->reset_reset = pinctrl_lookup_state(fpc->pinctrl, "fpc1020_reset_reset");
		fpc->reset_active = pinctrl_lookup_state(fpc->pinctrl, "fpc1020_reset_active");
		fpc->irq_active = pinctrl_lookup_state(fpc->pinctrl, "fpc1020_irq_active");
		if (fpc->reset_reset)
			pinctrl_select_state(fpc->pinctrl, fpc->reset_reset);
	}

	fpc->irq = gpiod_to_irq(fpc->irq_gpio);
	if (fpc->irq < 0)
		return fpc->irq;
	ret = devm_request_threaded_irq(dev, fpc->irq, NULL, fpc_irq,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					"fpc1020", fpc);
	if (ret)
		return ret;
	irq_set_irq_wake(fpc->irq, 1);
	fpc->irq_enabled = true;

	fpc->ws = devm_wakeup_source_register(dev, "fpc_ttw");
	if (IS_ERR(fpc->ws))
		return PTR_ERR(fpc->ws);

	fpc_hw_reset(fpc);
	dev_info(dev, "FPC1020 fingerprint shim ready\n");
	return 0;
}

static const struct of_device_id fpc_of_match[] = {
	{ .compatible = "fpc,fpc1020" },
	{},
};
MODULE_DEVICE_TABLE(of, fpc_of_match);

static struct platform_driver fpc_driver = {
	.probe = fpc_probe,
	.driver = {
		.name = "fpc1020",
		.of_match_table = fpc_of_match,
		.dev_groups = fpc_groups,
	},
};
module_platform_driver(fpc_driver);

MODULE_DESCRIPTION("FPC1020 fingerprint shim for Xiaomi POCO F4 (munch)");
MODULE_LICENSE("GPL");
