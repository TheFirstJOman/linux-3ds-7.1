// SPDX-License-Identifier: GPL-2.0-only
/*
 * Nintendo 3DS dual-LCD backlight control.
 *
 * LCD configuration blocks are at 0x10202200 (top) and 0x10202a00
 * (bottom). Backlight PWM duty is at +0x40; ABL enable is bit 0 at +0x00.
 * Nacre exposes one logical slider for both panels. Updating it disables ABL
 * so the requested manual brightness remains stable.
 */

#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define CTR_LCD_FLAGS_OFF       0x00U
#define CTR_LCD_BACKLIGHT_OFF   0x40U
#define CTR_LCD_ABL_ENABLE      BIT(0)
#define CTR_BL_PWM_MASK         0x3ffU
#define CTR_BL_PWM_MIN          13U
#define CTR_BL_PWM_MAX          512U
#define CTR_BL_MAX_BRIGHTNESS   100

struct ctr_backlight {
	void __iomem *top_lcd;
	void __iomem *bottom_lcd;
};

static unsigned int ctr_backlight_to_pwm(int brightness)
{
	if (brightness <= 0)
		return 0;
	if (brightness > CTR_BL_MAX_BRIGHTNESS)
		brightness = CTR_BL_MAX_BRIGHTNESS;
	return CTR_BL_PWM_MIN + DIV_ROUND_CLOSEST(
		(unsigned int)brightness * (CTR_BL_PWM_MAX - CTR_BL_PWM_MIN),
		CTR_BL_MAX_BRIGHTNESS);
}

static int ctr_pwm_to_backlight(unsigned int pwm)
{
	if (!pwm)
		return 0;
	if (pwm <= CTR_BL_PWM_MIN)
		return 1;
	if (pwm >= CTR_BL_PWM_MAX)
		return CTR_BL_MAX_BRIGHTNESS;
	return DIV_ROUND_CLOSEST((pwm - CTR_BL_PWM_MIN) *
				 CTR_BL_MAX_BRIGHTNESS,
				 CTR_BL_PWM_MAX - CTR_BL_PWM_MIN);
}

static unsigned int ctr_backlight_read_pwm(void __iomem *lcd)
{
	return readl(lcd + CTR_LCD_BACKLIGHT_OFF) & CTR_BL_PWM_MASK;
}

static int ctr_backlight_get_brightness(struct backlight_device *backlight)
{
	struct ctr_backlight *data = bl_get_data(backlight);
	unsigned int top = ctr_backlight_read_pwm(data->top_lcd);
	unsigned int bottom = ctr_backlight_read_pwm(data->bottom_lcd);

	return ctr_pwm_to_backlight((top + bottom + 1U) / 2U);
}

static void ctr_backlight_write_panel(void __iomem *lcd, unsigned int pwm)
{
	unsigned int flags;
	unsigned int value;

	/* Disable adaptive brightness before applying a manual PWM setting. */
	flags = readl(lcd + CTR_LCD_FLAGS_OFF);
	if (flags & CTR_LCD_ABL_ENABLE)
		writel(flags & ~CTR_LCD_ABL_ENABLE, lcd + CTR_LCD_FLAGS_OFF);

	value = readl(lcd + CTR_LCD_BACKLIGHT_OFF);
	writel((value & ~CTR_BL_PWM_MASK) | (pwm & CTR_BL_PWM_MASK),
	       lcd + CTR_LCD_BACKLIGHT_OFF);
}

static int ctr_backlight_update_status(struct backlight_device *backlight)
{
	struct ctr_backlight *data = bl_get_data(backlight);
	int brightness = backlight_get_brightness(backlight);
	unsigned int pwm;

	if (backlight_is_blank(backlight))
		brightness = 0;
	pwm = ctr_backlight_to_pwm(brightness);

	ctr_backlight_write_panel(data->top_lcd, pwm);
	ctr_backlight_write_panel(data->bottom_lcd, pwm);
	return 0;
}

static const struct backlight_ops ctr_backlight_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.get_brightness = ctr_backlight_get_brightness,
	.update_status = ctr_backlight_update_status,
};

static int ctr_backlight_probe(struct platform_device *pdev)
{
	struct backlight_properties properties = { 0 };
	struct backlight_device *backlight;
	struct ctr_backlight *data;
	unsigned int top;
	unsigned int bottom;
	int initial;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->top_lcd = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(data->top_lcd))
		return PTR_ERR(data->top_lcd);

	data->bottom_lcd = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(data->bottom_lcd))
		return PTR_ERR(data->bottom_lcd);

	top = ctr_backlight_read_pwm(data->top_lcd);
	bottom = ctr_backlight_read_pwm(data->bottom_lcd);
	initial = ctr_pwm_to_backlight((top + bottom + 1U) / 2U);

	properties.type = BACKLIGHT_RAW;
	properties.max_brightness = CTR_BL_MAX_BRIGHTNESS;
	properties.brightness = initial;

	backlight = devm_backlight_device_register(&pdev->dev, "nintendo3ds",
						   &pdev->dev, data,
						   &ctr_backlight_ops,
						   &properties);
	if (IS_ERR(backlight))
		return dev_err_probe(&pdev->dev, PTR_ERR(backlight),
				     "failed to register backlight device\n");

	dev_info(&pdev->dev,
		 "registered dual LCD backlight (PWM range 0-%u)\n",
		 CTR_BL_PWM_MAX);
	return 0;
}

static const struct of_device_id ctr_backlight_of_match[] = {
	{ .compatible = "nintendo,3ds-backlight" },
	{ }
};
MODULE_DEVICE_TABLE(of, ctr_backlight_of_match);

static struct platform_driver ctr_backlight_driver = {
	.probe = ctr_backlight_probe,
	.driver = {
		.name = "nintendo3ds-backlight",
		.of_match_table = ctr_backlight_of_match,
	},
};
module_platform_driver(ctr_backlight_driver);

MODULE_DESCRIPTION("Nintendo 3DS dual LCD backlight driver");
MODULE_AUTHOR("Nacre project");
MODULE_LICENSE("GPL");
