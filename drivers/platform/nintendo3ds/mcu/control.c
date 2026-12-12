// SPDX-License-Identifier: GPL-2.0
/* Nintendo 3DS MCU controls exposed through the parent regmap. */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>

#define DRIVER_NAME "3dsmcu-control"
#define MCU_REG_SLIDER_3D 0x08
#define MCU_REG_LED_3D 0x2c
#define MCU_REG_INFO 0x7f
#define MCU_INFO_SIZE 19
#define MCU_INFO_MODEL_OFFSET 9

struct ctr_mcu_control {
	struct regmap *map;
	u32 model;
};

static ssize_t model_show(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	struct ctr_mcu_control *control = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", control->model);
}
static DEVICE_ATTR_RO(model);

static ssize_t slider_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct ctr_mcu_control *control = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = regmap_read(control->map, MCU_REG_SLIDER_3D, &value);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", value & 0xff);
}
static DEVICE_ATTR_RO(slider);

static ssize_t led_3d_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct ctr_mcu_control *control = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = regmap_read(control->map, MCU_REG_LED_3D, &value);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u\n", !!(value & 0xff));
}

static ssize_t led_3d_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct ctr_mcu_control *control = dev_get_drvdata(dev);
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;

	ret = regmap_write(control->map, MCU_REG_LED_3D, enabled ? 1 : 0);
	if (ret)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(led_3d);

static struct attribute *ctr_mcu_control_attrs[] = {
	&dev_attr_model.attr,
	&dev_attr_slider.attr,
	&dev_attr_led_3d.attr,
	NULL,
};

static const struct attribute_group ctr_mcu_control_group = {
	.attrs = ctr_mcu_control_attrs,
};

static int ctr_mcu_control_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ctr_mcu_control *control;
	u8 info[MCU_INFO_SIZE];
	int ret;

	if (!dev->parent)
		return -ENODEV;

	control = devm_kzalloc(dev, sizeof(*control), GFP_KERNEL);
	if (!control)
		return -ENOMEM;

	control->map = dev_get_regmap(dev->parent, NULL);
	if (!control->map)
		return -ENODEV;

	ret = regmap_bulk_read(control->map, MCU_REG_INFO, info, sizeof(info));
	if (ret)
		return dev_err_probe(dev, ret, "failed to read MCU information\n");

	control->model = info[MCU_INFO_MODEL_OFFSET];
	platform_set_drvdata(pdev, control);

	ret = devm_device_add_group(dev, &ctr_mcu_control_group);
	if (ret)
		return dev_err_probe(dev, ret, "failed to create MCU controls\n");

	dev_info(dev, "MCU model %u control interface ready\n", control->model);
	return 0;
}

static const struct of_device_id ctr_mcu_control_of_match[] = {
	{ .compatible = "nintendo,3dsmcu-control" },
	{}
};
MODULE_DEVICE_TABLE(of, ctr_mcu_control_of_match);

static struct platform_driver ctr_mcu_control_driver = {
	.probe = ctr_mcu_control_probe,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = ctr_mcu_control_of_match,
	},
};
module_platform_driver(ctr_mcu_control_driver);

MODULE_DESCRIPTION("Nintendo 3DS MCU slider and 3D indicator controls");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
