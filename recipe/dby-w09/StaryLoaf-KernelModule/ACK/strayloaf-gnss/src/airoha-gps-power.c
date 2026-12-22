// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>
#include <linux/types.h>

#define AIROHA_GPS_POWER_CTRL		0xc0ad
#define AIROHA_GPS_HOST_WAKEUP_CTRL	0xc0ae
#define AIROHA_GPS_GET_DCXO_TYPE	0xc0af

struct airoha_gps {
	struct device *dev;
	struct regulator *vdd;
	struct gpio_desc *wakeup_host;
	struct gpio_desc *host_wakeup;
	struct gpio_desc *power_enable;
	struct miscdevice misc;
	bool gpio_power;
	bool powered;
};

static struct device_node *airoha_gps_info_node(void)
{
	return of_find_node_by_path("/huawei_gps_info");
}

static int airoha_gps_dcxo_type(void)
{
	struct device_node *info = airoha_gps_info_node();
	int dcxo;

	if (!info)
		return -ENODEV;

	dcxo = of_property_read_bool(info, "qcom,gps_dcxo");
	of_node_put(info);

	return dcxo;
}

static int airoha_gps_power(struct airoha_gps *gps, bool on)
{
	int ret;

	if (gps->gpio_power) {
		gpiod_set_value_cansleep(gps->power_enable, on);
		return 0;
	}

	if (on)
		ret = regulator_enable(gps->vdd);
	else
		ret = regulator_disable(gps->vdd);
	if (ret)
		dev_err(gps->dev, "稳压器%s失败: %d\n", on ? "使能" : "关断", ret);

	return ret;
}

static long airoha_gps_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct airoha_gps *gps = container_of(file->private_data, struct airoha_gps, misc);
	bool on;
	int ret;

	switch (cmd) {
	case AIROHA_GPS_POWER_CTRL:
		if (arg > 1)
			return -EINVAL;

		on = arg;
		if (gps->powered != on) {
			ret = airoha_gps_power(gps, on);
			if (ret)
				return ret;
			gps->powered = on;
		}

		fallthrough;
	case AIROHA_GPS_HOST_WAKEUP_CTRL:
		if (arg > 1)
			return -EINVAL;

		gpiod_set_value_cansleep(gps->host_wakeup, arg);
		return 0;
	case AIROHA_GPS_GET_DCXO_TYPE:
		return airoha_gps_dcxo_type();
	default:
		return -ENOTTY;
	}
}

static const struct file_operations airoha_gps_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = airoha_gps_ioctl,
	.compat_ioctl = airoha_gps_ioctl,
	.llseek = noop_llseek,
};

static ssize_t gps_gpio_debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct airoha_gps *gps = dev_get_drvdata(dev);

	return sysfs_emit(buf, "host_wakeup_gps=%d\n", gpiod_get_value_cansleep(gps->host_wakeup));
}

static ssize_t gps_gpio_debug_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct airoha_gps *gps = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 0, &value);
	if (ret)
		return ret;
	if (value > 1)
		return -EINVAL;

	gpiod_set_value_cansleep(gps->host_wakeup, value);

	return count;
}

static DEVICE_ATTR_RW(gps_gpio_debug);

static struct attribute *airoha_gps_attrs[] = {
	&dev_attr_gps_gpio_debug.attr,
	NULL,
};

static const struct attribute_group airoha_gps_group = {
	.attrs = airoha_gps_attrs,
};

static irqreturn_t airoha_gps_wakeup_host_isr(int irq, void *data)
{
	struct airoha_gps *gps = data;

	dev_info(gps->dev, "GPS 请求唤醒主机\n");

	return IRQ_HANDLED;
}

static int airoha_gps_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct airoha_gps *gps;
	struct device_node *info;
	int irq;
	int ret;

	gps = devm_kzalloc(dev, sizeof(*gps), GFP_KERNEL);
	if (!gps)
		return -ENOMEM;
	gps->dev = dev;

	info = airoha_gps_info_node();
	gps->gpio_power = info && of_property_read_bool(info, "qcom,gps_power_gpio_ctrl");
	of_node_put(info);

	gps->power_enable = devm_gpiod_get_optional(dev, "power-enable", GPIOD_OUT_LOW);
	if (IS_ERR(gps->power_enable))
		return dev_err_probe(dev, PTR_ERR(gps->power_enable), "申请电源使能脚失败\n");
	if (gps->gpio_power && !gps->power_enable)
		return dev_err_probe(dev, -EINVAL, "设备树声明了 gpio 电源路径，却缺少电源使能脚\n");

	if (!gps->gpio_power) {
		gps->vdd = devm_regulator_get(dev, "vdd");
		if (IS_ERR(gps->vdd))
			return dev_err_probe(dev, PTR_ERR(gps->vdd), "申请稳压器失败\n");
	}

	gps->host_wakeup = devm_gpiod_get(dev, "host-wakeup-gps", GPIOD_OUT_HIGH);
	if (IS_ERR(gps->host_wakeup))
		return dev_err_probe(dev, PTR_ERR(gps->host_wakeup), "申请主机唤醒脚失败\n");

	gps->wakeup_host = devm_gpiod_get(dev, "gps-wakeup-host", GPIOD_IN);
	if (IS_ERR(gps->wakeup_host))
		return dev_err_probe(dev, PTR_ERR(gps->wakeup_host), "申请 GPS 唤醒脚失败\n");

	irq = gpiod_to_irq(gps->wakeup_host);
	if (irq < 0)
		return dev_err_probe(dev, irq, "GPS 唤醒脚没有中断\n");

	ret = devm_request_irq(dev, irq, airoha_gps_wakeup_host_isr, IRQF_TRIGGER_RISING,
			       "airoha-gps-wakeup", gps);
	if (ret)
		return dev_err_probe(dev, ret, "登记 GPS 唤醒中断失败\n");

	gps->misc.minor = MISC_DYNAMIC_MINOR;
	gps->misc.name = "airoha_gps";
	gps->misc.fops = &airoha_gps_fops;
	gps->misc.parent = dev;
	ret = misc_register(&gps->misc);
	if (ret)
		return dev_err_probe(dev, ret, "登记 /dev/airoha_gps 失败\n");

	ret = devm_device_add_group(dev, &airoha_gps_group);
	if (ret) {
		misc_deregister(&gps->misc);
		return dev_err_probe(dev, ret, "登记 sysfs 属性失败\n");
	}

	platform_set_drvdata(pdev, gps);

	dev_info(dev, "AG3335 控制就绪：DCXO=%d，电源路径=%s，唤醒中断=%d\n",
		 airoha_gps_dcxo_type(), gps->gpio_power ? "gpio" : "稳压器", irq);

	return 0;
}

static void airoha_gps_remove(struct platform_device *pdev)
{
	struct airoha_gps *gps = platform_get_drvdata(pdev);

	misc_deregister(&gps->misc);

	if (gps->powered)
		airoha_gps_power(gps, false);
}

static const struct of_device_id airoha_gps_of_match[] = {
	{ .compatible = "lbs,airoha" },
	{ }
};
MODULE_DEVICE_TABLE(of, airoha_gps_of_match);

static struct platform_driver airoha_gps_driver = {
	.probe = airoha_gps_probe,
	.remove = airoha_gps_remove,
	.driver = {
		.name = "airoha-gps-power",
		.of_match_table = airoha_gps_of_match,
	},
};
module_platform_driver(airoha_gps_driver);

MODULE_DESCRIPTION("Airoha AG3335 GNSS power and wakeup control");
MODULE_LICENSE("GPL");
