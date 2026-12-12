// SPDX-License-Identifier: GPL-2.0
/*
 *  ctr_gpio.c
 *
 *  Copyright (C) 2021 Santiago Herrera
 *  Copyright (C) 2026 Michael "Techflash" Garofalo
 */

#define DRIVER_NAME "3ds-gpio"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/io.h>
#include <linux/irq.h>
#include <linux/mutex.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/generic.h>
#include <linux/platform_device.h>
#include <linux/mod_devicetable.h>
#include <linux/irqchip/chained_irq.h>

struct ctr_gpio {
	struct device *dev;

	unsigned ngpios;
	void __iomem *dat;
	void __iomem *dir;
	void __iomem *irqedge;
	void __iomem *irqenable;

	struct gpio_generic_chip chip;
	struct irq_chip irqc;
	int *parent_irqs;
	unsigned int num_parent_irqs;
	unsigned int wake_users;
	struct mutex wake_lock;
};

static void ctr_gpio_irqhandler(struct irq_desc *desc)
{
	int i, irq;
	unsigned long flags, pending;
	struct ctr_gpio *gpio =
		gpiochip_get_data(irq_desc_get_handler_data(desc));
	struct irq_chip *chip = irq_desc_get_chip(desc);

	pending = 0;

	raw_spin_lock_irqsave(&gpio->chip.lock, flags);
	for (i = 0; i < (gpio->ngpios / 8); i++) {
		u8 data, edge, enabled;
		data = ioread8(gpio->dat + i);
		edge = ioread8(gpio->irqedge + i);
		enabled = ioread8(gpio->irqenable + i);
		pending |= (~(data ^ edge) & enabled) << (8 * i);
	}
	raw_spin_unlock_irqrestore(&gpio->chip.lock, flags);

	chained_irq_enter(chip, desc);
	for_each_set_bit(irq, &pending, gpio->ngpios) {
		generic_handle_irq(
			irq_find_mapping(gpio->chip.gc.irq.domain, irq));
	}
	chained_irq_exit(chip, desc);
}

static void ctr_gpio_irq_toggle(struct ctr_gpio *gpio, unsigned irq,
				unsigned enable)
{
	u8 mask;
	unsigned offset;
	unsigned long flags;

	offset = irq / 8;

	raw_spin_lock_irqsave(&gpio->chip.lock, flags);
	mask = ioread8(gpio->irqenable + offset);
	mask = enable ? (mask | BIT(irq % 8)) : (mask & ~BIT(irq % 8));
	iowrite8(mask, gpio->irqenable + offset);
	raw_spin_unlock_irqrestore(&gpio->chip.lock, flags);
}

static void ctr_gpio_irq_mask(struct irq_data *data)
{
	struct ctr_gpio *gpio =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));
	ctr_gpio_irq_toggle(gpio, data->hwirq, 0);
}

static void ctr_gpio_irq_unmask(struct irq_data *data)
{
	struct ctr_gpio *gpio =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));
	ctr_gpio_irq_toggle(gpio, data->hwirq, 1);
}

static int ctr_gpio_irq_set_type(struct irq_data *data, unsigned int type)
{
	u8 mask;
	unsigned long flags;
	unsigned irq, offset;
	struct ctr_gpio *gpio =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));

	if (type != IRQ_TYPE_EDGE_RISING && type != IRQ_TYPE_EDGE_FALLING)
		return -EINVAL;

	irq = data->hwirq;
	offset = irq / 8;

	raw_spin_lock_irqsave(&gpio->chip.lock, flags);
	mask = ioread8(gpio->irqedge + offset);

	if (type == IRQ_TYPE_EDGE_RISING) {
		mask |= BIT(irq % 8);
	} else {
		mask &= ~BIT(irq % 8);
	}

	iowrite8(mask, gpio->irqedge + offset);
	raw_spin_unlock_irqrestore(&gpio->chip.lock, flags);
	return 0;
}


/*
 * All parent GIC interrupts share the same chained handler, which scans
 * the complete GPIO block. Keep every parent route wake-enabled while
 * at least one GPIO interrupt is configured as a wake source.
 */
static int ctr_gpio_irq_set_wake(struct irq_data *data, unsigned int enable)
{
	struct ctr_gpio *gpio =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));
	unsigned int i;
	int ret = 0;

	mutex_lock(&gpio->wake_lock);

	if (enable) {
		if (gpio->wake_users) {
			gpio->wake_users++;
			goto out;
		}

		for (i = 0; i < gpio->num_parent_irqs; i++) {
			ret = enable_irq_wake(gpio->parent_irqs[i]);
			if (ret) {
				while (i) {
					i--;
					disable_irq_wake(gpio->parent_irqs[i]);
				}
				goto out;
			}
		}

		gpio->wake_users = 1;
	} else {
		if (!gpio->wake_users) {
			ret = -EINVAL;
			goto out;
		}

		if (--gpio->wake_users == 0) {
			for (i = 0; i < gpio->num_parent_irqs; i++) {
				ret = disable_irq_wake(gpio->parent_irqs[i]);
				if (ret) {
					unsigned int j = i;

					while (j) {
						j--;
						enable_irq_wake(gpio->parent_irqs[j]);
					}
					gpio->wake_users = 1;
					goto out;
				}
			}
		}
	}

out:
	mutex_unlock(&gpio->wake_lock);
	return ret;
}

static int ctr_gpiointc_probe(struct platform_device *pdev)
{
	u32 ngpios;
	struct device *dev;
	int err, i, irq_count;
	struct ctr_gpio *gpio;
	struct gpio_generic_chip_config config;
	unsigned gpio_flags, nregs;

	dev = &pdev->dev;

	gpio = devm_kzalloc(dev, sizeof(*gpio), GFP_KERNEL);
	if (!gpio)
		return -ENOMEM;

	gpio->dev = dev;
	mutex_init(&gpio->wake_lock);
	gpio->dat = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(gpio->dat))
		return PTR_ERR(gpio->dat);

	err = of_property_read_u32(dev->of_node, "ngpios", &ngpios);
	if (err)
		return err;
	if (ngpios < 1 || ngpios > 32)
		return -EINVAL;

	gpio->ngpios = ngpios;
	nregs = ngpios / 8;

	if (of_property_read_bool(dev->of_node, "interrupt-controller")) {
		/* consider only IRQ capable chips have extra registers */
		gpio->dir = gpio->dat + nregs;
		gpio->irqedge = gpio->dir + nregs;
		gpio->irqenable = gpio->irqedge + nregs;
	} else {
		gpio->dir = NULL;
		gpio->irqedge = NULL;
		gpio->irqenable = NULL;
	}

	if (of_property_read_bool(dev->of_node, "no-output")) {
		gpio_flags = GPIO_GENERIC_NO_OUTPUT;
	} else {
		gpio_flags = 0;
	}

	config = (typeof(config)){
		.dev = dev,
		.sz = nregs,
		.dat = gpio->dat,
		.set = gpio->dat,
		.dirout = gpio->dir
	};

	err = gpio_generic_chip_init(&gpio->chip, &config);
	if (err)
		return err;

	/* get all interrupt parents */
	irq_count = platform_irq_count(pdev);
	if (irq_count < 0)
		return irq_count;

	if (irq_count != 0) {
		struct gpio_irq_chip *girq;

		gpio->irqc.name = dev_name(dev);
		gpio->irqc.irq_mask = ctr_gpio_irq_mask;
		gpio->irqc.irq_unmask = ctr_gpio_irq_unmask;
		gpio->irqc.irq_set_type = ctr_gpio_irq_set_type;
		gpio->irqc.irq_set_wake = ctr_gpio_irq_set_wake;

		girq = &gpio->chip.gc.irq;
		girq->chip = &gpio->irqc;
		girq->parent_handler = ctr_gpio_irqhandler;
		girq->num_parents = irq_count;
		gpio->parent_irqs = devm_kcalloc(
			dev, irq_count, sizeof(*gpio->parent_irqs), GFP_KERNEL);
		if (!gpio->parent_irqs)
			return -ENOMEM;

		gpio->num_parent_irqs = irq_count;
		girq->parents = gpio->parent_irqs;

		for (i = 0; i < irq_count; i++) {
			gpio->parent_irqs[i] = platform_get_irq(pdev, i);
			if (gpio->parent_irqs[i] < 0)
				return gpio->parent_irqs[i];
		}

		girq->default_type = IRQ_TYPE_NONE;
		girq->handler = handle_simple_irq;
	}

	return devm_gpiochip_add_data(dev, &gpio->chip.gc, gpio);
}

static const struct of_device_id ctr_gpiointc_of_match[] = {
	{ .compatible = "nintendo," DRIVER_NAME },
	{},
};
MODULE_DEVICE_TABLE(of, ctr_gpiointc_of_match);

static struct platform_driver ctr_gpiointc_driver = {
	.probe		= ctr_gpiointc_probe,

	.driver		= {
		.name	= DRIVER_NAME,
		.owner	= THIS_MODULE,
		.of_match_table = of_match_ptr(ctr_gpiointc_of_match),
	},
};

module_platform_driver(ctr_gpiointc_driver);

MODULE_DESCRIPTION("Nintendo 3DS GPIO driver");
MODULE_AUTHOR("Santiago Herrera");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
