// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix fingerprint sensor shim for Xiaomi POCO F4 (munch).
 *
 * Clean-room rewrite for mainline 7.4. Spec from the E404 4.19 driver
 * (drivers/input/fingerprint/goodix/gf_spi.c): this driver is a
 * power/reset/IRQ shim for a userspace trusted-application client. It
 * performs no SPI transfer, reads no chip ID, loads no firmware and
 * loads no TA in-kernel. Matching happens in userspace
 * (libgoodixhwfingerprint.so). The userspace ABI is preserved exactly
 * so the stock HAL keeps working: char device /dev/goodix_fp,
 * input device "uinput-goodix", netlink protocol 25, ioctls
 * GF_IOC_INIT/RESET/ENABLE_IRQ/DISABLE_IRQ ('g', 0/2/3/4).
 * Hardware (E404 munch DTS): reset tlmm 24, irq tlmm 23,
 * fp_vdd_vreg 3.0 V / 100 mA (L13A).
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define GF_DEV_NAME		"goodix_fp"
#define GF_IOC_MAGIC		'g'
#define GF_IOC_INIT		_IO(GF_IOC_MAGIC, 0)
#define GF_IOC_RESET		_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ	_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ	_IO(GF_IOC_MAGIC, 4)
#define GF_NETLINK		25
#define GF_WAKELOCK_MS		400

struct goodix_fp {
	struct device *dev;
	struct cdev cdev;
	dev_t devt;
	struct class *class;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct regulator *vdd;
	int irq;
	bool irq_enabled;
	struct wakeup_source *ws;
	struct sock *nl_sk;
};

static void goodix_reset(struct goodix_fp *fp)
{
	gpiod_set_value_cansleep(fp->reset_gpio, 1);
	msleep(3);
	gpiod_set_value_cansleep(fp->reset_gpio, 0);
	msleep(3);
	gpiod_set_value_cansleep(fp->reset_gpio, 1);
	msleep(3);
}

static irqreturn_t goodix_irq(int irq, void *data)
{
	struct goodix_fp *fp = data;
	char msg[2] = { 0x01, 0x00 };

	pm_wakeup_event(fp->dev, GF_WAKELOCK_MS);
	if (fp->nl_sk) {
		struct sk_buff *skb = nlmsg_new(sizeof(msg), GFP_ATOMIC);
		struct nlmsghdr *nlh;

		if (skb) {
			nlh = nlmsg_put(skb, 0, 0, NLMSG_DONE, sizeof(msg), 0);
			if (nlh)
				memcpy(nlmsg_data(nlh), msg, sizeof(msg));
			nlmsg_unicast(fp->nl_sk, skb, 0);
		}
	}
	return IRQ_HANDLED;
}

static int goodix_setup(struct goodix_fp *fp)
{
	int ret;

	ret = regulator_set_voltage(fp->vdd, 3000000, 3000000);
	if (ret)
		return ret;
	ret = regulator_set_load(fp->vdd, 100000);
	if (ret)
		return ret;
	ret = regulator_enable(fp->vdd);
	if (ret)
		return ret;

	gpiod_direction_output(fp->reset_gpio, 1);
	gpiod_direction_input(fp->irq_gpio);
	fp->irq = gpiod_to_irq(fp->irq_gpio);
	if (fp->irq < 0)
		return fp->irq;
	ret = devm_request_threaded_irq(fp->dev, fp->irq, NULL, goodix_irq,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					GF_DEV_NAME, fp);
	if (ret)
		return ret;
	irq_set_irq_wake(fp->irq, 1);
	fp->irq_enabled = true;
	goodix_reset(fp);
	return 0;
}

static int goodix_open(struct inode *inode, struct file *file)
{
	struct goodix_fp *fp = container_of(inode->i_cdev, struct goodix_fp, cdev);

	file->private_data = fp;
	return goodix_setup(fp);
}

static long goodix_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct goodix_fp *fp = file->private_data;

	switch (cmd) {
	case GF_IOC_INIT:
		return 0;
	case GF_IOC_RESET:
		goodix_reset(fp);
		return 0;
	case GF_IOC_ENABLE_IRQ:
		if (!fp->irq_enabled) {
			enable_irq(fp->irq);
			fp->irq_enabled = true;
		}
		return 0;
	case GF_IOC_DISABLE_IRQ:
		if (fp->irq_enabled) {
			disable_irq(fp->irq);
			fp->irq_enabled = false;
		}
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations goodix_fops = {
	.owner = THIS_MODULE,
	.open = goodix_open,
	.unlocked_ioctl = goodix_ioctl,
};

static int goodix_probe(struct platform_device *pdev)
{
	struct goodix_fp *fp;
	struct device *dev = &pdev->dev;
	int ret;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->dev = dev;
	platform_set_drvdata(pdev, fp);

	fp->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fp->reset_gpio))
		return PTR_ERR(fp->reset_gpio);
	fp->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(fp->irq_gpio))
		return PTR_ERR(fp->irq_gpio);
	fp->vdd = devm_regulator_get(dev, "fp_vdd_vreg");
	if (IS_ERR(fp->vdd))
		return PTR_ERR(fp->vdd);

	fp->ws = devm_wakeup_source_register(dev, "goodix_fp");
	if (IS_ERR(fp->ws))
		return PTR_ERR(fp->ws);

	ret = alloc_chrdev_region(&fp->devt, 0, 1, GF_DEV_NAME);
	if (ret)
		return ret;
	fp->class = class_create(GF_DEV_NAME);
	if (IS_ERR(fp->class)) {
		ret = PTR_ERR(fp->class);
		goto err_chrdev;
	}
	cdev_init(&fp->cdev, &goodix_fops);
	ret = cdev_add(&fp->cdev, fp->devt, 1);
	if (ret)
		goto err_class;
	device_create(fp->class, dev, fp->devt, NULL, GF_DEV_NAME);

	fp->input = devm_input_allocate_device(dev);
	if (!fp->input) {
		ret = -ENOMEM;
		goto err_cdev;
	}
	fp->input->name = "uinput-goodix";
	input_set_capability(fp->input, EV_KEY, BTN_TOUCH);
	ret = input_register_device(fp->input);
	if (ret)
		goto err_cdev;

	fp->nl_sk = netlink_kernel_create(&init_net, GF_NETLINK, NULL);
	dev_info(dev, "Goodix fingerprint shim ready\n");
	return 0;

err_cdev:
	cdev_del(&fp->cdev);
err_class:
	class_destroy(fp->class);
err_chrdev:
	unregister_chrdev_region(fp->devt, 1);
	return ret;
}

static const struct of_device_id goodix_of_match[] = {
	{ .compatible = "goodix,fingerprint" },
	{},
};
MODULE_DEVICE_TABLE(of, goodix_of_match);

static struct platform_driver goodix_driver = {
	.probe = goodix_probe,
	.driver = {
		.name = "goodix_fp",
		.of_match_table = goodix_of_match,
	},
};
module_platform_driver(goodix_driver);

MODULE_DESCRIPTION("Goodix fingerprint shim for Xiaomi POCO F4 (munch)");
MODULE_LICENSE("GPL");
