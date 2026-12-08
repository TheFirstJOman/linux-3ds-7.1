// SPDX-License-Identifier: GPL-2.0
#include <linux/fb.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/vmalloc.h>

#include <mach/bottom_lcd.h>

#define CTR_BOTTOM_FB_WIDTH 320
#define CTR_BOTTOM_FB_HEIGHT 240
#define CTR_BOTTOM_FB_BPP 3
#define CTR_BOTTOM_FB_STRIDE (CTR_BOTTOM_FB_WIDTH * CTR_BOTTOM_FB_BPP)
#define CTR_BOTTOM_FB_SIZE (CTR_BOTTOM_FB_STRIDE * CTR_BOTTOM_FB_HEIGHT)

static void ctr_bottom_fb_render_range(struct fb_info *info,
				       unsigned long offset, size_t len)
{
	const u8 *buffer = (const u8 *)info->screen_buffer;
	unsigned long end;
	unsigned long first_pixel;
	unsigned long last_pixel;
	unsigned long pixel;

	if (!len || offset >= info->fix.smem_len)
		return;

	len = min_t(size_t, len, info->fix.smem_len - offset);
	end = offset + len;
	first_pixel = offset / CTR_BOTTOM_FB_BPP;
	last_pixel = DIV_ROUND_UP(end, CTR_BOTTOM_FB_BPP);

	for (pixel = first_pixel; pixel < last_pixel; pixel++) {
		unsigned int x = pixel % CTR_BOTTOM_FB_WIDTH;
		unsigned int y = pixel / CTR_BOTTOM_FB_WIDTH;
		const u8 *src = buffer + pixel * CTR_BOTTOM_FB_BPP;
		u32 color;

		color = ((u32)src[2] << 16) |
			((u32)src[1] << 8) |
			src[0];

		nintendo3ds_bottom_lcd_draw_pixel(x, y, color);
	}
}

static void ctr_bottom_fb_deferred_io(struct fb_info *info,
				     struct list_head *pagelist)
{
	struct fb_deferred_io_pageref *pageref;

	list_for_each_entry(pageref, pagelist, list)
		ctr_bottom_fb_render_range(info, pageref->offset, PAGE_SIZE);
}

static void ctr_bottom_fb_damage_range(struct fb_info *info,
				       off_t offset, size_t len)
{
	if (offset < 0)
		return;

	ctr_bottom_fb_render_range(info, offset, len);
}

static void ctr_bottom_fb_damage_area(struct fb_info *info, u32 x, u32 y,
				      u32 width, u32 height)
{
	u32 row;

	if (x >= CTR_BOTTOM_FB_WIDTH || y >= CTR_BOTTOM_FB_HEIGHT)
		return;

	width = min_t(u32, width, CTR_BOTTOM_FB_WIDTH - x);
	height = min_t(u32, height, CTR_BOTTOM_FB_HEIGHT - y);

	for (row = 0; row < height; row++) {
		unsigned long offset;

		offset = ((unsigned long)(y + row) *
			  CTR_BOTTOM_FB_WIDTH + x) * CTR_BOTTOM_FB_BPP;
		ctr_bottom_fb_render_range(info, offset,
					   width * CTR_BOTTOM_FB_BPP);
	}
}

FB_GEN_DEFAULT_DEFERRED_SYSMEM_OPS(ctr_bottom_fb,
				   ctr_bottom_fb_damage_range,
				   ctr_bottom_fb_damage_area)

static const struct fb_ops ctr_bottom_fb_ops = {
	.owner = THIS_MODULE,
	FB_DEFAULT_DEFERRED_OPS(ctr_bottom_fb),
};

static struct fb_deferred_io ctr_bottom_fb_defio = {
	.delay = HZ / 30,
	.sort_pagereflist = true,
	.deferred_io = ctr_bottom_fb_deferred_io,
};

static const struct fb_fix_screeninfo ctr_bottom_fb_fix = {
	.id = "CTR Bottom",
	.type = FB_TYPE_PACKED_PIXELS,
	.visual = FB_VISUAL_TRUECOLOR,
	.line_length = CTR_BOTTOM_FB_STRIDE,
	.accel = FB_ACCEL_NONE,
};

static const struct fb_var_screeninfo ctr_bottom_fb_var = {
	.xres = CTR_BOTTOM_FB_WIDTH,
	.yres = CTR_BOTTOM_FB_HEIGHT,
	.xres_virtual = CTR_BOTTOM_FB_WIDTH,
	.yres_virtual = CTR_BOTTOM_FB_HEIGHT,
	.bits_per_pixel = 24,
	.red = {
		.offset = 16,
		.length = 8,
	},
	.green = {
		.offset = 8,
		.length = 8,
	},
	.blue = {
		.offset = 0,
		.length = 8,
	},
	.activate = FB_ACTIVATE_NOW,
	.height = -1,
	.width = -1,
	.vmode = FB_VMODE_NONINTERLACED,
};

static int __init ctr_bottom_fb_init(void)
{
	struct fb_info *info;
	int ret;

	info = framebuffer_alloc(sizeof(u32) * 16, NULL);
	if (!info)
		return -ENOMEM;

	info->screen_buffer = vzalloc(CTR_BOTTOM_FB_SIZE);
	if (!info->screen_buffer) {
		ret = -ENOMEM;
		goto err_release;
	}

	info->screen_size = CTR_BOTTOM_FB_SIZE;
	info->fbops = &ctr_bottom_fb_ops;
	info->fix = ctr_bottom_fb_fix;
	info->fix.smem_len = CTR_BOTTOM_FB_SIZE;
	info->var = ctr_bottom_fb_var;
	info->pseudo_palette = info->par;
	info->flags = FBINFO_VIRTFB;
	info->fbdefio = &ctr_bottom_fb_defio;

	ret = fb_deferred_io_init(info);
	if (ret)
		goto err_buffer;

	ret = register_framebuffer(info);
	if (ret)
		goto err_defio;

	pr_info("Nintendo 3DS: bottom framebuffer registered as /dev/fb%d (%ux%u RGB888)\n",
		info->node, CTR_BOTTOM_FB_WIDTH, CTR_BOTTOM_FB_HEIGHT);

	return 0;

err_defio:
	fb_deferred_io_cleanup(info);
err_buffer:
	vfree(info->screen_buffer);
err_release:
	framebuffer_release(info);
	return ret;
}

late_initcall(ctr_bottom_fb_init);
