// SPDX-License-Identifier: GPL-2.0-only
/*
 * UNIWA Q100 Rear Main Camera Driver (cam0 on I2C8: auto-detects IMX135 / IMX298)
 *
 * Powers up cam0 (WL28661D AVDD1=2.8V + DVDD1=1.2V, GPIO114 VCAMIO=1.8V,
 * MCLK=GPIO128/CMMCLK2 24 MHz, RST=GPIO20, PDN=GPIO19), probes I2C 0x1a and
 * fallback 0x10, auto-identifies IMX135 (0x0135) or IMX298 (0x0298), and
 * exposes a standard V4L2 subdev with RAW10 streaming + exposure/gain/test-pattern.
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

#include "q100_imx135_regs.h"
#include "q100_imx298_regs.h"

#define IMX_REG_MODE_SELECT		0x0100
#define IMX_REG_SW_RESET		0x0103
#define IMX_REG_EXPOSURE_H		0x0202
#define IMX_REG_EXPOSURE_L		0x0203
#define IMX_REG_AGAIN_IMX135		0x0205
#define IMX_REG_AGAIN_IMX298_H		0x0204
#define IMX_REG_AGAIN_IMX298_L		0x0205
#define IMX_REG_TEST_PATTERN		0x0601
#define VCM_I2C_ADDR			0x0c	/* DW9714 / CN3927 10-bit VCM */

enum q100_cam0_model {
	CAM0_MODEL_IMX135 = 0,
	CAM0_MODEL_IMX298,
};

struct q100_cam0_mode {
	const char *name;
	u16 chip_id;
	u32 width;
	u32 height;
	u32 mbus_code;
	const struct q100_regval *init_regs;
	size_t init_len;
	const struct q100_regval *mode_regs;
	size_t mode_len;
};

static const struct q100_cam0_mode cam0_modes[] = {
	[CAM0_MODEL_IMX135] = {
		.name = "imx135",
		.chip_id = 0x0135,
		.width = 2104,
		.height = 1560,
		.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.init_regs = imx135_init_regs,
		.init_len = ARRAY_SIZE(imx135_init_regs),
		.mode_regs = imx135_pre_regs,
		.mode_len = ARRAY_SIZE(imx135_pre_regs),
	},
	[CAM0_MODEL_IMX298] = {
		.name = "imx298",
		.chip_id = 0x0298,
		.width = 2328,
		.height = 1748,
		.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.init_regs = imx298_init_regs,
		.init_len = ARRAY_SIZE(imx298_init_regs),
		.mode_regs = imx298_pre_regs,
		.mode_len = ARRAY_SIZE(imx298_pre_regs),
	},
};

struct q100_cam0 {
	struct i2c_client *client;
	struct i2c_client *active_client;
	struct i2c_client *alt_client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	struct v4l2_ctrl *test_pattern;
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
	struct regulator *vcamaf;
	struct mutex lock;
	enum q100_cam0_model model;
	u16 detected_id;
	u16 active_addr;
	u32 mode_idx;		/* 0 = preview (2328x1748), 1 = full 16MP (4656x3496) */
	u32 def_exposure;
	u32 def_gain;
	u32 def_test_pattern;
	u32 focus_pos;		/* 10-bit VCM position 0 (inf) .. 1023 (macro) */
	bool vcm_present;
	bool detected;
	bool powered;
	bool streaming;
};

static inline struct q100_cam0 *to_cam0(struct v4l2_subdev *sd)
{
	return container_of(sd, struct q100_cam0, sd);
}

static int cam0_read_reg(struct i2c_client *client, u16 reg, u8 *val)
{
	u8 buf[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 2,
			.buf = buf,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val,
		},
	};
	int ret = i2c_transfer(client->adapter, msgs, 2);

	return (ret == 2) ? 0 : (ret < 0 ? ret : -EIO);
}

static int cam0_write_reg(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret = i2c_master_send(client, buf, 3);

	return (ret == 3) ? 0 : (ret < 0 ? ret : -EIO);
}

static int cam0_vcm_write(struct q100_cam0 *cam, u32 pos)
{
	/* DW9714 / CN3927 10-bit DAC with linear slope control (0x05) */
	u8 buf[2];
	struct i2c_msg msg = {
		.addr = VCM_I2C_ADDR,
		.flags = 0,
		.len = 2,
		.buf = buf,
	};
	int ret;

	pos = clamp_t(u32, pos, 0, 1023);
	buf[0] = (pos >> 4) & 0x3f;
	buf[1] = ((pos & 0x0f) << 4) | 0x05;
	ret = i2c_transfer(cam->client->adapter, &msg, 1);
	return (ret == 1) ? 0 : (ret < 0 ? ret : -EIO);
}

static void cam0_vcm_soft_park(struct q100_cam0 *cam)
{
	u32 pos;

	if (!cam->vcm_present || !cam->powered)
		return;
	pos = cam->focus_pos;
	while (pos > 120) {
		pos = (pos > 180) ? (pos - 160) : 0;
		cam0_vcm_write(cam, pos);
		usleep_range(5000, 7000);
	}
	cam0_vcm_write(cam, 0);
	usleep_range(4000, 6000);
}

static int cam0_write_table(struct q100_cam0 *cam, const struct q100_regval *regs, size_t len)
{
	size_t i;
	int ret;

	for (i = 0; i < len; i++) {
		ret = cam0_write_reg(cam->active_client, regs[i].reg, regs[i].val);
		if (ret) {
			dev_err(&cam->client->dev, "i2c write 0x%04x=0x%02x failed (%d) at idx %zu\n",
				regs[i].reg, regs[i].val, ret, i);
			return ret;
		}
	}
	return 0;
}

static int cam0_power_on(struct q100_cam0 *cam)
{
	int ret;

	if (cam->powered)
		return 0;

	gpiod_set_value_cansleep(cam->reset_gpio, 0);
	gpiod_set_value_cansleep(cam->pdn_gpio, 0);

	if (cam->avdd) {
		regulator_set_voltage(cam->avdd, 2800000, 2800000);
		ret = regulator_enable(cam->avdd);
		if (ret)
			return ret;
	}
	if (cam->dovdd) {
		ret = regulator_enable(cam->dovdd);
		if (ret)
			goto err_avdd;
	}
	if (cam->dvdd) {
		regulator_set_voltage(cam->dvdd, 1200000, 1200000);
		ret = regulator_enable(cam->dvdd);
		if (ret)
			goto err_dovdd;
	}
	if (cam->vcamaf) {
		ret = regulator_enable(cam->vcamaf);
		if (ret)
			dev_warn(&cam->client->dev, "vcamaf enable failed (%d)\n", ret);
	}
	usleep_range(2000, 3000);

	if (cam->pinctrl && cam->pins_mclk_on)
		pinctrl_select_state(cam->pinctrl, cam->pins_mclk_on);
	if (cam->mclk && cam->mclk_src)
		clk_set_parent(cam->mclk, cam->mclk_src);
	if (cam->mclk) {
		ret = clk_prepare_enable(cam->mclk);
		if (ret)
			goto err_dvdd;
	}
	usleep_range(2000, 3000);

	gpiod_set_value_cansleep(cam->pdn_gpio, 1);
	gpiod_set_value_cansleep(cam->reset_gpio, 1);
	usleep_range(10000, 12000);

	cam->powered = true;
	return 0;

err_dvdd:
	if (cam->vcamaf)
		regulator_disable(cam->vcamaf);
	if (cam->dvdd)
		regulator_disable(cam->dvdd);
err_dovdd:
	if (cam->dovdd)
		regulator_disable(cam->dovdd);
err_avdd:
	if (cam->avdd)
		regulator_disable(cam->avdd);
	return ret;
}

static void cam0_power_off(struct q100_cam0 *cam)
{
	if (!cam->powered)
		return;

	cam0_vcm_soft_park(cam);
	gpiod_set_value_cansleep(cam->reset_gpio, 0);
	gpiod_set_value_cansleep(cam->pdn_gpio, 0);
	usleep_range(1000, 2000);

	if (cam->mclk)
		clk_disable_unprepare(cam->mclk);
	if (cam->pinctrl && cam->pins_mclk_off)
		pinctrl_select_state(cam->pinctrl, cam->pins_mclk_off);
	if (cam->vcamaf)
		regulator_disable(cam->vcamaf);
	if (cam->dvdd)
		regulator_disable(cam->dvdd);
	if (cam->dovdd)
		regulator_disable(cam->dovdd);
	if (cam->avdd)
		regulator_disable(cam->avdd);

	cam->powered = false;
}

static int cam0_try_identify(struct q100_cam0 *cam, struct i2c_client *c)
{
	u8 hi = 0, lo = 0;
	u16 id;
	int ret;

	/* 1. Try standard Sony IMX135 / IMX ID at 0x0016/0x0017 */
	ret = cam0_read_reg(c, 0x0016, &hi);
	if (ret)
		return ret;
	ret = cam0_read_reg(c, 0x0017, &lo);
	if (ret)
		return ret;
	id = ((u16)hi << 8) | lo;
	if (id == 0x0135) {
		cam->model = CAM0_MODEL_IMX135;
		cam->detected_id = id;
		cam->active_client = c;
		cam->active_addr = c->addr;
		cam->detected = true;
		return 0;
	}
	if (id == 0x0298) {
		cam->model = CAM0_MODEL_IMX298;
		cam->detected_id = id;
		cam->active_client = c;
		cam->active_addr = c->addr;
		cam->detected = true;
		return 0;
	}

	/* 2. Try IMX298 OTP page 0x1f read (0x0a29 / 0x0a2a) */
	if (cam0_write_reg(c, 0x0a02, 0x1f) == 0 &&
	    cam0_write_reg(c, 0x0a00, 0x01) == 0) {
		msleep(10);
		if (cam0_read_reg(c, 0x0a29, &hi) == 0 &&
		    cam0_read_reg(c, 0x0a2a, &lo) == 0) {
			u16 otp_id = ((u16)hi << 4) | (lo >> 4);
			if (otp_id == 0x0298) {
				cam->model = CAM0_MODEL_IMX298;
				cam->detected_id = otp_id;
				cam->active_client = c;
				cam->active_addr = c->addr;
				cam->detected = true;
				return 0;
			}
			dev_info(&cam->client->dev,
				 "addr 0x%02x responded: reg0016=0x%04x otp_id=0x%04x\n",
				 c->addr, id, otp_id);
		}
	}

	/* Device ACKed on I2C even if ID wasn't 0x0135/0x0298 */
	cam->detected_id = id;
	cam->active_client = c;
	cam->active_addr = c->addr;
	return 0;
}

static int cam0_detect_sensor(struct q100_cam0 *cam)
{
	int ret;

	ret = cam0_power_on(cam);
	if (ret)
		return ret;

	ret = cam0_try_identify(cam, cam->client);
	if (ret || !cam->detected) {
		u16 alt_addr = (cam->client->addr == 0x1a) ? 0x10 : 0x1a;

		if (!cam->alt_client) {
			cam->alt_client = i2c_new_dummy_device(cam->client->adapter, alt_addr);
			if (IS_ERR(cam->alt_client))
				cam->alt_client = NULL;
		}
		if (cam->alt_client) {
			int ret2 = cam0_try_identify(cam, cam->alt_client);
			if (ret2 == 0)
				ret = 0;
		}
	}

	/* Probe rear AF VCM actuator at 0x0c (DW9714 / CN3927) while VCAMAF is ON */
	msleep(12);
	{
		u8 rbuf[2] = { 0 };
		struct i2c_msg m = {
			.addr = VCM_I2C_ADDR,
			.flags = I2C_M_RD,
			.len = 2,
			.buf = rbuf,
		};
		if (i2c_transfer(cam->client->adapter, &m, 1) == 1) {
			cam->vcm_present = true;
			dev_info(&cam->client->dev,
				 "cam0 VCM AF detected at i2c 0x%02x (DW9714/CN3927 compatible)\n",
				 VCM_I2C_ADDR);
		}
	}

	cam0_power_off(cam);
	return ret;
}

static int cam0_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct q100_cam0 *cam = container_of(ctrl->handler, struct q100_cam0, ctrl_handler);
	int ret = 0;

	if (!cam->streaming)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_H, (ctrl->val >> 8) & 0xff);
		if (!ret)
			ret = cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_L, ctrl->val & 0xff);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		if (cam->model == CAM0_MODEL_IMX298) {
			ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_H, (ctrl->val >> 8) & 0x03);
			if (!ret)
				ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_L, ctrl->val & 0xff);
		} else {
			ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX135, ctrl->val & 0xff);
		}
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = cam0_write_reg(cam->active_client, IMX_REG_TEST_PATTERN, ctrl->val ? 2 : 0);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	return ret;
}

static const struct v4l2_ctrl_ops cam0_ctrl_ops = {
	.s_ctrl = cam0_set_ctrl,
};

static const char *const cam0_test_pattern_menu[] = {
	"Disabled",
	"Color Bars",
};

static void cam0_get_active_mode(struct q100_cam0 *cam, u32 *w, u32 *h,
				 const struct q100_regval **regs, size_t *len)
{
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];

	if (cam->model == CAM0_MODEL_IMX298 && cam->mode_idx == 1) {
		*w = 4656;
		*h = 3496;
		*regs = imx298_cap_regs;
		*len = ARRAY_SIZE(imx298_cap_regs);
	} else {
		*w = m->width;
		*h = m->height;
		*regs = m->mode_regs;
		*len = m->mode_len;
	}
}

static int cam0_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct q100_cam0 *cam = to_cam0(sd);
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];
	const struct q100_regval *mode_regs;
	size_t mode_len;
	u32 w, h;
	int ret = 0;

	mutex_lock(&cam->lock);
	if (enable == cam->streaming)
		goto out;

	if (enable) {
		ret = cam0_power_on(cam);
		if (ret)
			goto out;

		if (!cam->detected)
			cam0_try_identify(cam, cam->active_client);

		m = &cam0_modes[cam->model];
		cam0_get_active_mode(cam, &w, &h, &mode_regs, &mode_len);
		dev_info(&cam->client->dev, "cam0 (%s @ 0x%02x) stream ON %ux%u (mode=%u)\n",
			 m->name, cam->active_client->addr, w, h, cam->mode_idx);

		ret = cam0_write_table(cam, m->init_regs, m->init_len);
		if (!ret)
			ret = cam0_write_table(cam, mode_regs, mode_len);
		if (ret) {
			cam0_power_off(cam);
			goto out;
		}

		cam->streaming = true;
		__v4l2_ctrl_handler_setup(&cam->ctrl_handler);

		/* Apply exposure, analog gain (Sony IMX298: 512/(512-val)), and test pattern */
		{
			u32 exp = cam->def_exposure;
			if (cam->mode_idx == 1 && exp < 0x0c00)
				exp = exp * 2;
			cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_H, (exp >> 8) & 0xff);
			cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_L, exp & 0xff);
		}
		if (cam->model == CAM0_MODEL_IMX298) {
			cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_H, (cam->def_gain >> 8) & 0x03);
			cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_L, cam->def_gain & 0xff);
		} else {
			cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX135, cam->def_gain & 0xff);
		}
		cam0_write_reg(cam->active_client, 0x0600, 0x00);
		cam0_write_reg(cam->active_client, IMX_REG_TEST_PATTERN, cam->def_test_pattern & 0xff);

		if (cam->vcm_present)
			cam0_vcm_write(cam, cam->focus_pos);

		ret = cam0_write_reg(cam->active_client, IMX_REG_MODE_SELECT, 0x01);
		if (ret) {
			cam->streaming = false;
			cam0_power_off(cam);
			goto out;
		}
	} else {
		cam0_write_reg(cam->active_client, IMX_REG_MODE_SELECT, 0x00);
		msleep(20);
		cam0_power_off(cam);
		cam->streaming = false;
	}

out:
	mutex_unlock(&cam->lock);
	return ret;
}

static int cam0_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state)
{
	struct q100_cam0 *cam = to_cam0(sd);
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(sd_state, 0);

	fmt->width = m->width;
	fmt->height = m->height;
	fmt->code = m->mbus_code;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int cam0_enum_mbus_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			       struct v4l2_subdev_mbus_code_enum *code)
{
	struct q100_cam0 *cam = to_cam0(sd);

	if (code->index > 0)
		return -EINVAL;
	code->code = cam0_modes[cam->model].mbus_code;
	return 0;
}

static int cam0_enum_frame_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_frame_size_enum *fse)
{
	struct q100_cam0 *cam = to_cam0(sd);
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];

	if (fse->index > 0 || fse->code != m->mbus_code)
		return -EINVAL;
	fse->min_width = fse->max_width = m->width;
	fse->min_height = fse->max_height = m->height;
	return 0;
}

static int cam0_set_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			struct v4l2_subdev_format *fmt)
{
	struct q100_cam0 *cam = to_cam0(sd);
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];
	struct v4l2_mbus_framefmt *dst = v4l2_subdev_state_get_format(sd_state, 0);

	fmt->format.width = m->width;
	fmt->format.height = m->height;
	fmt->format.code = m->mbus_code;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;
	*dst = fmt->format;
	return 0;
}

static const struct v4l2_subdev_video_ops cam0_video_ops = {
	.s_stream = cam0_s_stream,
};

static const struct v4l2_subdev_pad_ops cam0_pad_ops = {
	.enum_mbus_code = cam0_enum_mbus_code,
	.enum_frame_size = cam0_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = cam0_set_fmt,
};

static const struct v4l2_subdev_ops cam0_subdev_ops = {
	.video = &cam0_video_ops,
	.pad = &cam0_pad_ops,
};

static const struct v4l2_subdev_internal_ops cam0_internal_ops = {
	.init_state = cam0_init_state,
};

static ssize_t sensor_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct q100_cam0 *cam = to_cam0(sd);
	const struct q100_cam0_mode *m = &cam0_modes[cam->model];
	const struct q100_regval *regs;
	size_t len;
	u32 w, h;

	cam0_get_active_mode(cam, &w, &h, &regs, &len);
	return sysfs_emit(buf, "model=%s detected=%d chip_id=0x%04x addr=0x%02x mode=%u res=%ux%u exp=%u gain=%u tp=%u vcm=%d focus=%u\n",
			  m->name, cam->detected, cam->detected_id,
			  cam->active_addr, cam->mode_idx, w, h,
			  cam->def_exposure, cam->def_gain, cam->def_test_pattern,
			  cam->vcm_present, cam->focus_pos);
}
static DEVICE_ATTR_RO(sensor_info);

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;

	if (kstrtou32(buf, 0, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&cam->lock);
	cam->mode_idx = val;
	mutex_unlock(&cam->lock);
	return count;
}
static DEVICE_ATTR_WO(mode);

static ssize_t exposure_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	val = clamp_t(u32, val, 4, 3580);
	mutex_lock(&cam->lock);
	if (cam->streaming) {
		ret = cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_H, (val >> 8) & 0xff);
		if (!ret)
			ret = cam0_write_reg(cam->active_client, IMX_REG_EXPOSURE_L, val & 0xff);
	}
	if (!ret)
		cam->def_exposure = val;
	mutex_unlock(&cam->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(exposure);

static ssize_t test_pattern_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	mutex_lock(&cam->lock);
	if (cam->streaming)
		ret = cam0_write_reg(cam->active_client, IMX_REG_TEST_PATTERN, val & 0xff);
	if (!ret)
		cam->def_test_pattern = val;
	mutex_unlock(&cam->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(test_pattern);

static ssize_t gain_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	val = clamp_t(u32, val, 0, 480);
	mutex_lock(&cam->lock);
	if (cam->streaming) {
		if (cam->model == CAM0_MODEL_IMX298) {
			ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_H, (val >> 8) & 0x03);
			if (!ret)
				ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX298_L, val & 0xff);
		} else {
			ret = cam0_write_reg(cam->active_client, IMX_REG_AGAIN_IMX135, val & 0xff);
		}
	}
	if (!ret)
		cam->def_gain = val;
	mutex_unlock(&cam->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(gain);

static ssize_t focus_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));

	return sysfs_emit(buf, "%u\n", cam->focus_pos);
}

static ssize_t focus_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct q100_cam0 *cam = to_cam0(i2c_get_clientdata(to_i2c_client(dev)));
	u32 val;
	int ret = 0;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	val = clamp_t(u32, val, 0, 1023);
	mutex_lock(&cam->lock);
	if (!cam->vcm_present) {
		mutex_unlock(&cam->lock);
		return -ENODEV;
	}
	if (cam->powered)
		ret = cam0_vcm_write(cam, val);
	if (!ret)
		cam->focus_pos = val;
	mutex_unlock(&cam->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(focus);

static int q100_cam0_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct q100_cam0 *cam;
	int ret;

	cam = devm_kzalloc(dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;

	cam->client = client;
	cam->active_client = client;
	cam->active_addr = client->addr;
	cam->model = CAM0_MODEL_IMX135;
	cam->def_exposure = 0x06e0; /* ~33ms full frame */
	cam->def_gain = 0x0180;     /* 4x analog gain for indoor scenes */
	cam->def_test_pattern = 0;
	cam->focus_pos = 280;       /* mid-far hyperfocal starting position */
	mutex_init(&cam->lock);

	cam->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(cam->avdd))
		return dev_err_probe(dev, PTR_ERR(cam->avdd), "failed to get avdd\n");
	cam->dvdd = devm_regulator_get(dev, "dvdd");
	if (IS_ERR(cam->dvdd))
		return dev_err_probe(dev, PTR_ERR(cam->dvdd), "failed to get dvdd\n");
	cam->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(cam->dovdd))
		return dev_err_probe(dev, PTR_ERR(cam->dovdd), "failed to get dovdd\n");
	cam->vcamaf = devm_regulator_get_optional(dev, "vcamaf");
	if (IS_ERR(cam->vcamaf))
		cam->vcamaf = NULL;

	cam->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(cam->mclk))
		return dev_err_probe(dev, PTR_ERR(cam->mclk), "failed to get mclk\n");
	cam->mclk_src = devm_clk_get_optional(dev, "mclk_src");
	if (IS_ERR(cam->mclk_src))
		cam->mclk_src = NULL;

	cam->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(cam->pinctrl)) {
		cam->pins_mclk_on = pinctrl_lookup_state(cam->pinctrl, "mclk_on");
		if (IS_ERR(cam->pins_mclk_on))
			cam->pins_mclk_on = NULL;
		cam->pins_mclk_off = pinctrl_lookup_state(cam->pinctrl, "mclk_off");
		if (IS_ERR(cam->pins_mclk_off))
			cam->pins_mclk_off = NULL;
	} else {
		cam->pinctrl = NULL;
	}

	cam->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(cam->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(cam->reset_gpio), "failed to get reset gpio\n");
	cam->pdn_gpio = devm_gpiod_get_optional(dev, "powerdown", GPIOD_OUT_LOW);
	if (IS_ERR(cam->pdn_gpio))
		return dev_err_probe(dev, PTR_ERR(cam->pdn_gpio), "failed to get powerdown gpio\n");

	ret = cam0_detect_sensor(cam);
	if (ret)
		dev_warn(dev, "cam0 I2C probe did not ACK yet (%d) — keeping subdev registered for debug\n", ret);
	else
		dev_info(dev, "cam0 detected: %s (chip_id=0x%04x, i2c=0x%02x, %ux%u)\n",
			 cam0_modes[cam->model].name, cam->detected_id, cam->active_addr,
			 cam0_modes[cam->model].width, cam0_modes[cam->model].height);

	v4l2_i2c_subdev_init(&cam->sd, client, &cam0_subdev_ops);
	cam->sd.internal_ops = &cam0_internal_ops;
	cam->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	cam->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	v4l2_ctrl_handler_init(&cam->ctrl_handler, 3);
	cam->exposure = v4l2_ctrl_new_std(&cam->ctrl_handler, &cam0_ctrl_ops,
					  V4L2_CID_EXPOSURE, 4, 1500, 1, 800);
	cam->gain = v4l2_ctrl_new_std(&cam->ctrl_handler, &cam0_ctrl_ops,
				      V4L2_CID_ANALOGUE_GAIN, 0, 224, 1, 64);
	cam->test_pattern = v4l2_ctrl_new_std_menu_items(&cam->ctrl_handler, &cam0_ctrl_ops,
							 V4L2_CID_TEST_PATTERN,
							 ARRAY_SIZE(cam0_test_pattern_menu) - 1,
							 0, 0, cam0_test_pattern_menu);
	if (cam->ctrl_handler.error) {
		ret = cam->ctrl_handler.error;
		goto err_ctrl;
	}
	cam->sd.ctrl_handler = &cam->ctrl_handler;

	cam->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&cam->sd.entity, 1, &cam->pad);
	if (ret)
		goto err_ctrl;

	ret = v4l2_subdev_init_finalize(&cam->sd);
	if (ret)
		goto err_entity;

	ret = v4l2_async_register_subdev(&cam->sd);
	if (ret)
		goto err_subdev;

	device_create_file(dev, &dev_attr_sensor_info);
	device_create_file(dev, &dev_attr_mode);
	device_create_file(dev, &dev_attr_exposure);
	device_create_file(dev, &dev_attr_test_pattern);
	device_create_file(dev, &dev_attr_gain);
	device_create_file(dev, &dev_attr_focus);
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&cam->sd);
err_entity:
	media_entity_cleanup(&cam->sd.entity);
err_ctrl:
	v4l2_ctrl_handler_free(&cam->ctrl_handler);
	if (cam->alt_client)
		i2c_unregister_device(cam->alt_client);
	return ret;
}

static void q100_cam0_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct q100_cam0 *cam = to_cam0(sd);

	device_remove_file(&client->dev, &dev_attr_focus);
	device_remove_file(&client->dev, &dev_attr_gain);
	device_remove_file(&client->dev, &dev_attr_test_pattern);
	device_remove_file(&client->dev, &dev_attr_exposure);
	device_remove_file(&client->dev, &dev_attr_mode);
	device_remove_file(&client->dev, &dev_attr_sensor_info);
	v4l2_async_unregister_subdev(&cam->sd);
	v4l2_subdev_cleanup(&cam->sd);
	media_entity_cleanup(&cam->sd.entity);
	v4l2_ctrl_handler_free(&cam->ctrl_handler);
	cam0_power_off(cam);
	if (cam->alt_client)
		i2c_unregister_device(cam->alt_client);
}

static const struct of_device_id q100_cam0_of_match[] = {
	{ .compatible = "uniwa,q100-cam0-imx" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_cam0_of_match);

static struct i2c_driver q100_cam0_driver = {
	.driver = {
		.name = "q100-cam0-imx",
		.of_match_table = q100_cam0_of_match,
	},
	.probe = q100_cam0_probe,
	.remove = q100_cam0_remove,
};
module_i2c_driver(q100_cam0_driver);

MODULE_DESCRIPTION("UNIWA Q100 Rear Main Camera Driver (IMX135 / IMX298)");
MODULE_LICENSE("GPL");
