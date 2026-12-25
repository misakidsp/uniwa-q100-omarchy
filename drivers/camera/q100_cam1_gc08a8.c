// SPDX-License-Identifier: GPL-2.0-only
/*
 * UNIWA Q100 Front Camera Driver (cam1 on I2C4: GalaxyCore GC08A8 8MP RAW10)
 *
 * Power rails: WL28661D AVDD2=2.8V + DVDD2=1.2V, GPIO114 VCAMIO=1.8V
 * Clocks/GPIOs: MCLK=GPIO129/CMMCLK3 (24 MHz), RST=GPIO22, PDN=GPIO21
 * Modes: 3264x2448 (8MP) and 1632x1224 (2MP binned) 4-lane MIPI RAW10.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>

#include "q100_gc08a8_regs.h"

#define GC08A8_REG_STREAM		0x0100
#define GC08A8_REG_CHIP_ID_H		0x03f0
#define GC08A8_REG_CHIP_ID_L		0x03f1
#define GC08A8_REG_EXPOSURE_H		0x0202
#define GC08A8_REG_EXPOSURE_L		0x0203
#define GC08A8_REG_GAIN_H		0x0204
#define GC08A8_REG_GAIN_L		0x0205
#define GC08A8_REG_TEST_PATTERN		0x008c

struct gc08a8_mode {
	u32 width;
	u32 height;
	const struct q100_regval *regs;
	size_t regs_len;
};

static const struct gc08a8_mode gc08a8_modes[] = {
	{
		.width = 1632,
		.height = 1224,
		.regs = gc08a8_1632x1224_regs,
		.regs_len = ARRAY_SIZE(gc08a8_1632x1224_regs),
	},
	{
		.width = 3264,
		.height = 2448,
		.regs = gc08a8_3264x2448_regs,
		.regs_len = ARRAY_SIZE(gc08a8_3264x2448_regs),
	},
};

struct q100_gc08a8 {
	struct i2c_client *client;
	struct i2c_client *active_client;
	struct i2c_client *alt_client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct clk *mclk;
	struct clk *mclk_src;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_mclk_on;
	struct pinctrl_state *pins_mclk_off;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *pdn_gpio;
	struct regulator *avdd;
	struct regulator *dvdd;
	struct regulator *dovdd;
	struct mutex lock;
	const struct gc08a8_mode *cur_mode;
	u16 detected_id;
	u16 active_addr;
	u32 def_exposure;
	u32 def_gain;		/* 0x0400 = 1x, 0x1000 = 4x, 0x2000 = 8x */
	u32 def_test_pattern;
	bool detected;
	bool powered;
	bool streaming;
};

static inline struct q100_gc08a8 *to_gc08a8(struct v4l2_subdev *sd)
{
	return container_of(sd, struct q100_gc08a8, sd);
}

static int gc_read_reg(struct i2c_client *client, u16 reg, u8 *val)
{
	u8 buf[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 2, .buf = buf },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int ret = i2c_transfer(client->adapter, msgs, 2);

	return (ret == 2) ? 0 : (ret < 0 ? ret : -EIO);
}

static int gc_write_reg(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret = i2c_master_send(client, buf, 3);

	return (ret == 3) ? 0 : (ret < 0 ? ret : -EIO);
}

static int gc_write_table(struct q100_gc08a8 *gc, const struct q100_regval *regs, size_t len)
{
	size_t i;
	int ret;

	for (i = 0; i < len; i++) {
		ret = gc_write_reg(gc->active_client, regs[i].reg, regs[i].val);
		if (ret) {
			dev_err(&gc->client->dev, "i2c write 0x%04x=0x%02x failed (%d) at idx %zu\n",
				regs[i].reg, regs[i].val, ret, i);
			return ret;
		}
	}
	return 0;
}

static int gc_power_on(struct q100_gc08a8 *gc)
{
	int ret;

	if (gc->powered)
		return 0;

	gpiod_set_value_cansleep(gc->reset_gpio, 0);
	gpiod_set_value_cansleep(gc->pdn_gpio, 0);

	if (gc->dovdd) {
		ret = regulator_enable(gc->dovdd);
		if (ret)
			return ret;
	}
	if (gc->dvdd) {
		regulator_set_voltage(gc->dvdd, 1200000, 1200000);
		ret = regulator_enable(gc->dvdd);
		if (ret)
			goto err_dovdd;
	}
	if (gc->avdd) {
		regulator_set_voltage(gc->avdd, 2800000, 2800000);
		ret = regulator_enable(gc->avdd);
		if (ret)
			goto err_dvdd;
	}
	usleep_range(2000, 3000);

	if (gc->pinctrl && gc->pins_mclk_on)
		pinctrl_select_state(gc->pinctrl, gc->pins_mclk_on);
	if (gc->mclk && gc->mclk_src)
		clk_set_parent(gc->mclk, gc->mclk_src);
	if (gc->mclk) {
		ret = clk_prepare_enable(gc->mclk);
		if (ret)
			goto err_avdd;
	}
	usleep_range(2000, 3000);

	gpiod_set_value_cansleep(gc->pdn_gpio, 1);
	gpiod_set_value_cansleep(gc->reset_gpio, 1);
	usleep_range(8000, 10000);

	gc->powered = true;
	return 0;

err_avdd:
	if (gc->avdd)
		regulator_disable(gc->avdd);
err_dvdd:
	if (gc->dvdd)
		regulator_disable(gc->dvdd);
err_dovdd:
	if (gc->dovdd)
		regulator_disable(gc->dovdd);
	return ret;
}

static void gc_power_off(struct q100_gc08a8 *gc)
{
	if (!gc->powered)
		return;

	gpiod_set_value_cansleep(gc->reset_gpio, 0);
	gpiod_set_value_cansleep(gc->pdn_gpio, 0);
	usleep_range(1000, 2000);

	if (gc->mclk)
		clk_disable_unprepare(gc->mclk);
	if (gc->pinctrl && gc->pins_mclk_off)
		pinctrl_select_state(gc->pinctrl, gc->pins_mclk_off);
	if (gc->avdd)
		regulator_disable(gc->avdd);
	if (gc->dvdd)
		regulator_disable(gc->dvdd);
	if (gc->dovdd)
		regulator_disable(gc->dovdd);

	gc->powered = false;
}

static int gc_try_id(struct q100_gc08a8 *gc, struct i2c_client *c)
{
	u8 hi = 0, lo = 0;
	int ret;

	ret = gc_read_reg(c, GC08A8_REG_CHIP_ID_H, &hi);
	if (ret)
		return ret;
	ret = gc_read_reg(c, GC08A8_REG_CHIP_ID_L, &lo);
	if (ret)
		return ret;

	gc->detected_id = ((u16)hi << 8) | lo;
	gc->active_client = c;
	gc->active_addr = c->addr;
	gc->detected = (gc->detected_id == 0x08a8 || gc->detected_id == 0x08a3);
	return 0;
}

static int gc_detect(struct q100_gc08a8 *gc)
{
	static const u16 fallbacks[] = { 0x10, 0x37 };
	int i, ret;

	ret = gc_power_on(gc);
	if (ret)
		return ret;

	ret = gc_try_id(gc, gc->client);
	if (ret || !gc->detected) {
		for (i = 0; i < ARRAY_SIZE(fallbacks); i++) {
			struct i2c_client *tmp;

			if (fallbacks[i] == gc->client->addr)
				continue;
			tmp = i2c_new_dummy_device(gc->client->adapter, fallbacks[i]);
			if (IS_ERR(tmp))
				continue;
			if (gc_try_id(gc, tmp) == 0 && gc->detected) {
				gc->alt_client = tmp;
				ret = 0;
				break;
			}
			i2c_unregister_device(tmp);
		}
	}

	gc_power_off(gc);
	return ret;
}

static int gc_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct q100_gc08a8 *gc = container_of(ctrl->handler, struct q100_gc08a8, ctrl_handler);
	int ret = 0;

	if (!gc->streaming)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_H, (ctrl->val >> 8) & 0xff);
		if (!ret)
			ret = gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_L, ctrl->val & 0xff);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = gc_write_reg(gc->active_client, GC08A8_REG_TEST_PATTERN, ctrl->val ? 0x01 : 0x00);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	return ret;
}

static const struct v4l2_ctrl_ops gc_ctrl_ops = {
	.s_ctrl = gc_set_ctrl,
};

static const char *const gc_test_pattern_menu[] = {
	"Disabled",
	"Color Bars",
};

static int gc_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct q100_gc08a8 *gc = to_gc08a8(sd);
	int ret = 0;

	mutex_lock(&gc->lock);
	if (enable == gc->streaming)
		goto out;

	if (enable) {
		ret = gc_power_on(gc);
		if (ret)
			goto out;

		dev_info(&gc->client->dev, "gc08a8 (@ 0x%02x) stream ON %ux%u\n",
			 gc->active_client->addr, gc->cur_mode->width, gc->cur_mode->height);

		ret = gc_write_table(gc, gc08a8_init_regs, ARRAY_SIZE(gc08a8_init_regs));
		if (!ret)
			ret = gc_write_table(gc, gc->cur_mode->regs, gc->cur_mode->regs_len);
		if (ret) {
			gc_power_off(gc);
			goto out;
		}

		gc->streaming = true;
		__v4l2_ctrl_handler_setup(&gc->ctrl_handler);

		gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_H, (gc->def_exposure >> 8) & 0xff);
		gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_L, gc->def_exposure & 0xff);
		gc_write_reg(gc->active_client, GC08A8_REG_GAIN_H, (gc->def_gain >> 8) & 0xff);
		gc_write_reg(gc->active_client, GC08A8_REG_GAIN_L, gc->def_gain & 0xff);
		gc_write_reg(gc->active_client, GC08A8_REG_TEST_PATTERN, gc->def_test_pattern ? 0x01 : 0x00);

		ret = gc_write_reg(gc->active_client, GC08A8_REG_STREAM, 0x01);
		if (ret) {
			gc->streaming = false;
			gc_power_off(gc);
			goto out;
		}
	} else {
		gc_write_reg(gc->active_client, GC08A8_REG_STREAM, 0x00);
		msleep(20);
		gc_power_off(gc);
		gc->streaming = false;
	}

out:
	mutex_unlock(&gc->lock);
	return ret;
}

static int gc_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state)
{
	struct q100_gc08a8 *gc = to_gc08a8(sd);
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(sd_state, 0);

	fmt->width = gc->cur_mode->width;
	fmt->height = gc->cur_mode->height;
	fmt->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int gc_enum_mbus_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			     struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;
	code->code = MEDIA_BUS_FMT_SRGGB10_1X10;
	return 0;
}

static int gc_enum_frame_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			      struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(gc08a8_modes) || fse->code != MEDIA_BUS_FMT_SRGGB10_1X10)
		return -EINVAL;
	fse->min_width = fse->max_width = gc08a8_modes[fse->index].width;
	fse->min_height = fse->max_height = gc08a8_modes[fse->index].height;
	return 0;
}

static int gc_set_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
		      struct v4l2_subdev_format *fmt)
{
	struct q100_gc08a8 *gc = to_gc08a8(sd);
	struct v4l2_mbus_framefmt *dst = v4l2_subdev_state_get_format(sd_state, 0);
	const struct gc08a8_mode *m;

	m = (fmt->format.width > 2000) ? &gc08a8_modes[1] : &gc08a8_modes[0];
	fmt->format.width = m->width;
	fmt->format.height = m->height;
	fmt->format.code = MEDIA_BUS_FMT_SRGGB10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;
	*dst = fmt->format;
	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE)
		gc->cur_mode = m;
	return 0;
}

static const struct v4l2_subdev_video_ops gc_video_ops = {
	.s_stream = gc_s_stream,
};

static const struct v4l2_subdev_pad_ops gc_pad_ops = {
	.enum_mbus_code = gc_enum_mbus_code,
	.enum_frame_size = gc_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = gc_set_fmt,
};

static const struct v4l2_subdev_ops gc_subdev_ops = {
	.video = &gc_video_ops,
	.pad = &gc_pad_ops,
};

static const struct v4l2_subdev_internal_ops gc_internal_ops = {
	.init_state = gc_init_state,
};

static ssize_t sensor_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct q100_gc08a8 *gc = to_gc08a8(sd);

	return sysfs_emit(buf, "model=gc08a8 detected=%d chip_id=0x%04x addr=0x%02x res=%ux%u exp=%u gain=%u tp=%u\n",
			  gc->detected, gc->detected_id, gc->active_addr,
			  gc->cur_mode->width, gc->cur_mode->height,
			  gc->def_exposure, gc->def_gain, gc->def_test_pattern);
}
static DEVICE_ATTR_RO(sensor_info);

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct q100_gc08a8 *gc = to_gc08a8(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	if (kstrtou32(buf, 0, &val) || val >= ARRAY_SIZE(gc08a8_modes))
		return -EINVAL;
	mutex_lock(&gc->lock);
	gc->cur_mode = &gc08a8_modes[val];
	mutex_unlock(&gc->lock);
	return count;
}
static DEVICE_ATTR_WO(mode);

static ssize_t exposure_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct q100_gc08a8 *gc = to_gc08a8(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	val = clamp_t(u32, val, 4, 2520);
	mutex_lock(&gc->lock);
	if (gc->streaming) {
		ret = gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_H, (val >> 8) & 0xff);
		if (!ret)
			ret = gc_write_reg(gc->active_client, GC08A8_REG_EXPOSURE_L, val & 0xff);
	}
	if (!ret)
		gc->def_exposure = val;
	mutex_unlock(&gc->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(exposure);

static ssize_t gain_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct q100_gc08a8 *gc = to_gc08a8(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	val = clamp_t(u32, val, 0x0400, 0x4000);
	mutex_lock(&gc->lock);
	if (gc->streaming) {
		ret = gc_write_reg(gc->active_client, GC08A8_REG_GAIN_H, (val >> 8) & 0xff);
		if (!ret)
			ret = gc_write_reg(gc->active_client, GC08A8_REG_GAIN_L, val & 0xff);
	}
	if (!ret)
		gc->def_gain = val;
	mutex_unlock(&gc->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(gain);

static ssize_t test_pattern_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct q100_gc08a8 *gc = to_gc08a8(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	mutex_lock(&gc->lock);
	if (gc->streaming)
		ret = gc_write_reg(gc->active_client, GC08A8_REG_TEST_PATTERN, val ? 0x01 : 0x00);
	if (!ret)
		gc->def_test_pattern = val;
	mutex_unlock(&gc->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(test_pattern);

static int q100_gc08a8_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct q100_gc08a8 *gc;
	int ret;

	gc = devm_kzalloc(dev, sizeof(*gc), GFP_KERNEL);
	if (!gc)
		return -ENOMEM;

	gc->client = client;
	gc->active_client = client;
	gc->active_addr = client->addr;
	gc->cur_mode = &gc08a8_modes[1]; /* 3264x2448 primary 4-lane mode */
	gc->def_exposure = 1800;
	gc->def_gain = 0x1000; /* 4x analog gain */
	gc->def_test_pattern = 0;
	mutex_init(&gc->lock);

	gc->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(gc->avdd))
		return dev_err_probe(dev, PTR_ERR(gc->avdd), "failed to get avdd\n");
	gc->dvdd = devm_regulator_get(dev, "dvdd");
	if (IS_ERR(gc->dvdd))
		return dev_err_probe(dev, PTR_ERR(gc->dvdd), "failed to get dvdd\n");
	gc->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(gc->dovdd))
		return dev_err_probe(dev, PTR_ERR(gc->dovdd), "failed to get dovdd\n");

	gc->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(gc->mclk))
		return dev_err_probe(dev, PTR_ERR(gc->mclk), "failed to get mclk\n");
	gc->mclk_src = devm_clk_get_optional(dev, "mclk_src");
	if (IS_ERR(gc->mclk_src))
		gc->mclk_src = NULL;

	gc->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(gc->pinctrl)) {
		gc->pins_mclk_on = pinctrl_lookup_state(gc->pinctrl, "mclk_on");
		if (IS_ERR(gc->pins_mclk_on))
			gc->pins_mclk_on = NULL;
		gc->pins_mclk_off = pinctrl_lookup_state(gc->pinctrl, "mclk_off");
		if (IS_ERR(gc->pins_mclk_off))
			gc->pins_mclk_off = NULL;
	} else {
		gc->pinctrl = NULL;
	}

	gc->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(gc->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(gc->reset_gpio), "failed to get reset gpio\n");
	gc->pdn_gpio = devm_gpiod_get_optional(dev, "powerdown", GPIOD_OUT_LOW);
	if (IS_ERR(gc->pdn_gpio))
		return dev_err_probe(dev, PTR_ERR(gc->pdn_gpio), "failed to get powerdown gpio\n");

	ret = gc_detect(gc);
	if (ret)
		dev_warn(dev, "gc08a8 I2C probe did not ACK yet (%d) — keeping subdev registered for debug\n", ret);
	else
		dev_info(dev, "gc08a8 detected: chip_id=0x%04x i2c=0x%02x\n",
			 gc->detected_id, gc->active_addr);

	v4l2_i2c_subdev_init(&gc->sd, client, &gc_subdev_ops);
	gc->sd.internal_ops = &gc_internal_ops;
	gc->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	gc->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	v4l2_ctrl_handler_init(&gc->ctrl_handler, 2);
	v4l2_ctrl_new_std(&gc->ctrl_handler, &gc_ctrl_ops,
			  V4L2_CID_EXPOSURE, 4, 2400, 1, 800);
	v4l2_ctrl_new_std_menu_items(&gc->ctrl_handler, &gc_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(gc_test_pattern_menu) - 1,
				     0, 0, gc_test_pattern_menu);
	if (gc->ctrl_handler.error) {
		ret = gc->ctrl_handler.error;
		goto err_ctrl;
	}
	gc->sd.ctrl_handler = &gc->ctrl_handler;

	gc->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&gc->sd.entity, 1, &gc->pad);
	if (ret)
		goto err_ctrl;

	ret = v4l2_subdev_init_finalize(&gc->sd);
	if (ret)
		goto err_entity;

	ret = v4l2_async_register_subdev(&gc->sd);
	if (ret)
		goto err_subdev;

	device_create_file(dev, &dev_attr_sensor_info);
	device_create_file(dev, &dev_attr_mode);
	device_create_file(dev, &dev_attr_exposure);
	device_create_file(dev, &dev_attr_gain);
	device_create_file(dev, &dev_attr_test_pattern);
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&gc->sd);
err_entity:
	media_entity_cleanup(&gc->sd.entity);
err_ctrl:
	v4l2_ctrl_handler_free(&gc->ctrl_handler);
	if (gc->alt_client)
		i2c_unregister_device(gc->alt_client);
	return ret;
}

static void q100_gc08a8_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct q100_gc08a8 *gc = to_gc08a8(sd);

	device_remove_file(&client->dev, &dev_attr_test_pattern);
	device_remove_file(&client->dev, &dev_attr_gain);
	device_remove_file(&client->dev, &dev_attr_exposure);
	device_remove_file(&client->dev, &dev_attr_mode);
	device_remove_file(&client->dev, &dev_attr_sensor_info);
	v4l2_async_unregister_subdev(&gc->sd);
	v4l2_subdev_cleanup(&gc->sd);
	media_entity_cleanup(&gc->sd.entity);
	v4l2_ctrl_handler_free(&gc->ctrl_handler);
	gc_power_off(gc);
	if (gc->alt_client)
		i2c_unregister_device(gc->alt_client);
}

static const struct of_device_id q100_gc08a8_of_match[] = {
	{ .compatible = "galaxycore,gc08a8-q100" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_gc08a8_of_match);

static struct i2c_driver q100_gc08a8_driver = {
	.driver = {
		.name = "q100-cam1-gc08a8",
		.of_match_table = q100_gc08a8_of_match,
	},
	.probe = q100_gc08a8_probe,
	.remove = q100_gc08a8_remove,
};
module_i2c_driver(q100_gc08a8_driver);

MODULE_DESCRIPTION("UNIWA Q100 Front Camera Driver (GalaxyCore GC08A8)");
MODULE_LICENSE("GPL");
