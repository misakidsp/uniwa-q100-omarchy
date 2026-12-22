// SPDX-License-Identifier: GPL-2.0
/*
 * BOE NV3051F 720x672 60Hz MIPI DSI Video Mode Panel Driver for UNIWA Q100
 *
 * Timing and DCS initialization sequence extracted from stock
 * panel-nv3051f-hd672-dsi-vdo-boe.ko, adapted for Linux 7.3+ DRM and
 * MediaTek MT6789 mtk_dsi bootloader handoff.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/version.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <video/mipi_display.h>

struct q100_nv3051f {
	struct device *dev;
	struct drm_panel panel;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *bias_pos_gpio;
	struct gpio_desc *bias_neg_gpio;
	struct gpio_desc *power0_gpio;
	struct gpio_desc *power1_gpio;
	bool prepared;
	int error;
};

static inline struct q100_nv3051f *panel_to_ctx(struct drm_panel *panel)
{
	return container_of(panel, struct q100_nv3051f, panel);
}

static void lcm_dcs_write(struct q100_nv3051f *ctx, const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	ssize_t ret;

	if (ctx->error < 0)
		return;

	ret = mipi_dsi_dcs_write_buffer(dsi, data, len);
	if (ret < 0) {
		dev_err(ctx->dev, "DCS write error %zd for %*ph\n", ret, (int)len, data);
		ctx->error = ret;
	}
}

#define lcm_dcs_write_seq_static(ctx, seq...) \
	({ \
		static const u8 d[] = { seq }; \
		lcm_dcs_write(ctx, d, ARRAY_SIZE(d)); \
	})

static void q100_nv3051f_init_seq(struct q100_nv3051f *ctx)
{
	/* Hardware reset pulse matching stock lcm_panel_init */
	if (ctx->reset_gpio) {
		usleep_range(15000, 16000);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		usleep_range(10000, 11000);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		usleep_range(10000, 11000);
	}

	lcm_dcs_write_seq_static(ctx, 0xff, 0x30);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x52);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xe3, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x28, 0x5f);
	lcm_dcs_write_seq_static(ctx, 0x29, 0x02);
	lcm_dcs_write_seq_static(ctx, 0x2a, 0x9f);
	lcm_dcs_write_seq_static(ctx, 0x30, 0x58);
	lcm_dcs_write_seq_static(ctx, 0x37, 0x9c);
	lcm_dcs_write_seq_static(ctx, 0x38, 0xa7);
	lcm_dcs_write_seq_static(ctx, 0x39, 0x39);
	lcm_dcs_write_seq_static(ctx, 0x44, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x49, 0x7c);
	lcm_dcs_write_seq_static(ctx, 0x59, 0xfe);
	lcm_dcs_write_seq_static(ctx, 0x5c, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xa0, 0x52);
	lcm_dcs_write_seq_static(ctx, 0xa1, 0x50);
	lcm_dcs_write_seq_static(ctx, 0xa4, 0x9c);
	lcm_dcs_write_seq_static(ctx, 0xa7, 0x02);
	lcm_dcs_write_seq_static(ctx, 0xa8, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xa9, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xaa, 0xfc);
	lcm_dcs_write_seq_static(ctx, 0xab, 0x28);
	lcm_dcs_write_seq_static(ctx, 0xac, 0x06);
	lcm_dcs_write_seq_static(ctx, 0xad, 0x06);
	lcm_dcs_write_seq_static(ctx, 0xae, 0x06);
	lcm_dcs_write_seq_static(ctx, 0xaf, 0x03);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x08);
	lcm_dcs_write_seq_static(ctx, 0xb1, 0x26);
	lcm_dcs_write_seq_static(ctx, 0xb2, 0x28);
	lcm_dcs_write_seq_static(ctx, 0xb3, 0x28);
	lcm_dcs_write_seq_static(ctx, 0xb4, 0x03);
	lcm_dcs_write_seq_static(ctx, 0xb5, 0x08);
	lcm_dcs_write_seq_static(ctx, 0xb6, 0x26);
	lcm_dcs_write_seq_static(ctx, 0xb7, 0x08);
	lcm_dcs_write_seq_static(ctx, 0xb8, 0x26);
	lcm_dcs_write_seq_static(ctx, 0xc0, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc1, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc2, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc3, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x30);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x52);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x02);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x02);
	lcm_dcs_write_seq_static(ctx, 0xb1, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xb2, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0xb3, 0x35);
	lcm_dcs_write_seq_static(ctx, 0xb4, 0x37);
	lcm_dcs_write_seq_static(ctx, 0xb5, 0x3c);
	lcm_dcs_write_seq_static(ctx, 0xb6, 0x1a);
	lcm_dcs_write_seq_static(ctx, 0xb7, 0x38);
	lcm_dcs_write_seq_static(ctx, 0xb8, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0xb9, 0x05);
	lcm_dcs_write_seq_static(ctx, 0xba, 0x11);
	lcm_dcs_write_seq_static(ctx, 0xbb, 0x11);
	lcm_dcs_write_seq_static(ctx, 0xbc, 0x13);
	lcm_dcs_write_seq_static(ctx, 0xbd, 0x14);
	lcm_dcs_write_seq_static(ctx, 0xbe, 0x16);
	lcm_dcs_write_seq_static(ctx, 0xbf, 0x0c);
	lcm_dcs_write_seq_static(ctx, 0xc0, 0x17);
	lcm_dcs_write_seq_static(ctx, 0xc1, 0x06);
	lcm_dcs_write_seq_static(ctx, 0xd0, 0x02);
	lcm_dcs_write_seq_static(ctx, 0xd1, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xd2, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0xd3, 0x35);
	lcm_dcs_write_seq_static(ctx, 0xd4, 0x37);
	lcm_dcs_write_seq_static(ctx, 0xd5, 0x3c);
	lcm_dcs_write_seq_static(ctx, 0xd6, 0x1a);
	lcm_dcs_write_seq_static(ctx, 0xd7, 0x39);
	lcm_dcs_write_seq_static(ctx, 0xd8, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0xd9, 0x05);
	lcm_dcs_write_seq_static(ctx, 0xda, 0x11);
	lcm_dcs_write_seq_static(ctx, 0xdb, 0x11);
	lcm_dcs_write_seq_static(ctx, 0xdc, 0x13);
	lcm_dcs_write_seq_static(ctx, 0xdd, 0x14);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x16);
	lcm_dcs_write_seq_static(ctx, 0xdf, 0x0c);
	lcm_dcs_write_seq_static(ctx, 0xe0, 0x17);
	lcm_dcs_write_seq_static(ctx, 0xe1, 0x06);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x30);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x52);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x03);
	lcm_dcs_write_seq_static(ctx, 0x00, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x01, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x02, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x03, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x04, 0x81);
	lcm_dcs_write_seq_static(ctx, 0x06, 0x26);
	lcm_dcs_write_seq_static(ctx, 0x07, 0x02);
	lcm_dcs_write_seq_static(ctx, 0x08, 0x8a);
	lcm_dcs_write_seq_static(ctx, 0x09, 0x89);
	lcm_dcs_write_seq_static(ctx, 0x0a, 0x88);
	lcm_dcs_write_seq_static(ctx, 0x0b, 0x87);
	lcm_dcs_write_seq_static(ctx, 0x20, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x21, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x22, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x23, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x24, 0x81);
	lcm_dcs_write_seq_static(ctx, 0x26, 0x26);
	lcm_dcs_write_seq_static(ctx, 0x27, 0x02);
	lcm_dcs_write_seq_static(ctx, 0x28, 0x22);
	lcm_dcs_write_seq_static(ctx, 0x2a, 0xaa);
	lcm_dcs_write_seq_static(ctx, 0x2b, 0xaa);
	lcm_dcs_write_seq_static(ctx, 0xe0, 0x7a);
	lcm_dcs_write_seq_static(ctx, 0x30, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x31, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x32, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x33, 0x2a);
	lcm_dcs_write_seq_static(ctx, 0x34, 0x81);
	lcm_dcs_write_seq_static(ctx, 0x35, 0x26);
	lcm_dcs_write_seq_static(ctx, 0x37, 0x13);
	lcm_dcs_write_seq_static(ctx, 0x40, 0x87);
	lcm_dcs_write_seq_static(ctx, 0x41, 0x86);
	lcm_dcs_write_seq_static(ctx, 0x42, 0x85);
	lcm_dcs_write_seq_static(ctx, 0x43, 0x84);
	lcm_dcs_write_seq_static(ctx, 0x44, 0x22);
	lcm_dcs_write_seq_static(ctx, 0x45, 0xa1);
	lcm_dcs_write_seq_static(ctx, 0x46, 0xa2);
	lcm_dcs_write_seq_static(ctx, 0x47, 0x22);
	lcm_dcs_write_seq_static(ctx, 0x48, 0xa3);
	lcm_dcs_write_seq_static(ctx, 0x49, 0xa4);
	lcm_dcs_write_seq_static(ctx, 0x50, 0x83);
	lcm_dcs_write_seq_static(ctx, 0x51, 0x82);
	lcm_dcs_write_seq_static(ctx, 0x52, 0x81);
	lcm_dcs_write_seq_static(ctx, 0x53, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x54, 0x22);
	lcm_dcs_write_seq_static(ctx, 0x55, 0xa5);
	lcm_dcs_write_seq_static(ctx, 0x56, 0xa6);
	lcm_dcs_write_seq_static(ctx, 0x57, 0x22);
	lcm_dcs_write_seq_static(ctx, 0x58, 0xa7);
	lcm_dcs_write_seq_static(ctx, 0x59, 0xa8);
	lcm_dcs_write_seq_static(ctx, 0x80, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0x81, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x82, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x83, 0x02);
	lcm_dcs_write_seq_static(ctx, 0x84, 0x05);
	lcm_dcs_write_seq_static(ctx, 0x85, 0x04);
	lcm_dcs_write_seq_static(ctx, 0x86, 0x07);
	lcm_dcs_write_seq_static(ctx, 0x87, 0x06);
	lcm_dcs_write_seq_static(ctx, 0x88, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x89, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0x8a, 0x01);
	lcm_dcs_write_seq_static(ctx, 0x8b, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x96, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0x97, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x98, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x99, 0x02);
	lcm_dcs_write_seq_static(ctx, 0x9a, 0x05);
	lcm_dcs_write_seq_static(ctx, 0x9b, 0x04);
	lcm_dcs_write_seq_static(ctx, 0x9c, 0x07);
	lcm_dcs_write_seq_static(ctx, 0x9d, 0x06);
	lcm_dcs_write_seq_static(ctx, 0x9e, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0x9f, 0x0e);
	lcm_dcs_write_seq_static(ctx, 0xa0, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xa1, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x30);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x52);
	lcm_dcs_write_seq_static(ctx, 0xff, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x36, 0x01);
	lcm_dcs_write_seq_static(ctx, 0x35, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x11);
	msleep(120);
	lcm_dcs_write_seq_static(ctx, 0x29);
	msleep(20);
}

static int q100_nv3051f_prepare(struct drm_panel *panel)
{
	struct q100_nv3051f *ctx = panel_to_ctx(panel);
	int ret;

	if (ctx->prepared)
		return 0;

	ctx->error = 0;

	if (ctx->power0_gpio)
		gpiod_set_value_cansleep(ctx->power0_gpio, 1);
	if (ctx->power1_gpio)
		gpiod_set_value_cansleep(ctx->power1_gpio, 1);
	usleep_range(5000, 6000);

	if (ctx->bias_pos_gpio)
		gpiod_set_value_cansleep(ctx->bias_pos_gpio, 1);
	usleep_range(5000, 6000);
	if (ctx->bias_neg_gpio)
		gpiod_set_value_cansleep(ctx->bias_neg_gpio, 1);
	usleep_range(5000, 6000);

	q100_nv3051f_init_seq(ctx);

	ret = ctx->error;
	if (ret < 0)
		return ret;

	ctx->prepared = true;
	return 0;
}

static int q100_nv3051f_unprepare(struct drm_panel *panel)
{
	struct q100_nv3051f *ctx = panel_to_ctx(panel);

	if (!ctx->prepared)
		return 0;

	ctx->error = 0;
	lcm_dcs_write_seq_static(ctx, MIPI_DCS_SET_DISPLAY_OFF);
	msleep(20);
	lcm_dcs_write_seq_static(ctx, MIPI_DCS_ENTER_SLEEP_MODE);
	msleep(120);

	if (ctx->reset_gpio) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		msleep(50);
	}
	if (ctx->bias_neg_gpio) {
		gpiod_set_value_cansleep(ctx->bias_neg_gpio, 0);
		usleep_range(5000, 6000);
	}
	if (ctx->bias_pos_gpio)
		gpiod_set_value_cansleep(ctx->bias_pos_gpio, 0);
	if (ctx->power0_gpio)
		gpiod_set_value_cansleep(ctx->power0_gpio, 0);
	if (ctx->power1_gpio)
		gpiod_set_value_cansleep(ctx->power1_gpio, 0);
	usleep_range(5000, 6000);

	ctx->prepared = false;
	return 0;
}

static const struct drm_display_mode q100_nv3051f_mode = {
	.clock = 34663,
	.hdisplay = 720,
	.hsync_start = 720 + 46,
	.hsync_end = 720 + 46 + 4,
	.htotal = 720 + 46 + 4 + 44,
	.vdisplay = 672,
	.vsync_start = 672 + 16,
	.vsync_end = 672 + 16 + 4,
	.vtotal = 672 + 16 + 4 + 16,
	.width_mm = 78,
	.height_mm = 72,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int q100_nv3051f_get_modes(struct drm_panel *panel,
				  struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &q100_nv3051f_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = q100_nv3051f_mode.width_mm;
	connector->display_info.height_mm = q100_nv3051f_mode.height_mm;
	connector->display_info.bpc = 8;

	return 1;
}

static const struct drm_panel_funcs q100_nv3051f_funcs = {
	.prepare = q100_nv3051f_prepare,
	.unprepare = q100_nv3051f_unprepare,
	.get_modes = q100_nv3051f_get_modes,
};

static int q100_nv3051f_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct q100_nv3051f *ctx;
	int ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	ctx = devm_drm_panel_alloc(dev, struct q100_nv3051f, panel,
				   &q100_nv3051f_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
#else
	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	drm_panel_init(&ctx->panel, dev, &q100_nv3051f_funcs, DRM_MODE_CONNECTOR_DSI);
#endif

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->dev = dev;

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			  MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	/* Keep bootloader-initialized state intact on first probe (mtk_dsi handoff) */
	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return PTR_ERR(ctx->reset_gpio);

	ctx->bias_pos_gpio = devm_gpiod_get_index_optional(dev, "bias", 0, GPIOD_ASIS);
	if (IS_ERR(ctx->bias_pos_gpio))
		return PTR_ERR(ctx->bias_pos_gpio);

	ctx->bias_neg_gpio = devm_gpiod_get_index_optional(dev, "bias", 1, GPIOD_ASIS);
	if (IS_ERR(ctx->bias_neg_gpio))
		return PTR_ERR(ctx->bias_neg_gpio);

	ctx->power0_gpio = devm_gpiod_get_index_optional(dev, "power", 0, GPIOD_ASIS);
	if (IS_ERR(ctx->power0_gpio))
		return PTR_ERR(ctx->power0_gpio);

	ctx->power1_gpio = devm_gpiod_get_index_optional(dev, "power", 1, GPIOD_ASIS);
	if (IS_ERR(ctx->power1_gpio))
		return PTR_ERR(ctx->power1_gpio);

	ctx->prepared = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return ret;

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	dev_info(dev, "UNIWA Q100 BOE NV3051F 720x672 DSI panel attached\n");
	return 0;
}

static void q100_nv3051f_remove(struct mipi_dsi_device *dsi)
{
	struct q100_nv3051f *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id q100_nv3051f_of_match[] = {
	{ .compatible = "boe,nv3051f-q100" },
	{ .compatible = "nv3051f,hd672,dsi,vdo,boe" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, q100_nv3051f_of_match);

static struct mipi_dsi_driver q100_nv3051f_driver = {
	.probe = q100_nv3051f_probe,
	.remove = q100_nv3051f_remove,
	.driver = {
		.name = "panel-boe-nv3051f-q100",
		.of_match_table = q100_nv3051f_of_match,
	},
};
module_mipi_dsi_driver(q100_nv3051f_driver);

MODULE_AUTHOR("UNIWA Q100 Mainline Bring-up");
MODULE_DESCRIPTION("BOE NV3051F 720x672 MIPI DSI Video Panel Driver for UNIWA Q100");
MODULE_LICENSE("GPL");
