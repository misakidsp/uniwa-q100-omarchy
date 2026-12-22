// SPDX-License-Identifier: GPL-2.0
/*
 * Hynitron CST3530 (cst66xx) touchscreen & CST5336 (cst76xx) keypad touchpad
 * native Linux 7.3+ input driver for UNIWA Q100.
 *
 * Protocol verified from UNIWA Q100 stock hynitron_touch.ko & hyt5336.ko:
 *  - Read header:  4-byte write 0xD0070000, read 9 bytes
 *  - Header:       buf[0..1] = LE16 checksum (0x55 + sum(payload))
 *                  buf[2]    = event mode (0xFF = touch/key data)
 *                  buf[3]    = (key_cnt << 4) | finger_cnt
 *  - Extra points: if (total = finger_cnt + key_cnt) > 1, read (total - 1) * 5 bytes
 *  - ACK / clear:  4-byte write 0xD00002AB
 *  - Point (5 B):  x  = p[0] | ((p[3] & 0x0F) << 8)
 *                  y  = p[1] | ((p[3] & 0xF0) << 4)
 *                  z  = p[2]
 *                  id = p[4] & 0x0F
 *                  ev = p[4] >> 4  (non-zero = contact, 0 = lift)
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>

#define HYN_CMD_READ_DATA	0xD0070000U
#define HYN_CMD_ACK_DATA	0xD00002ABU
#define HYN_CMD_CST76_INIT	0xD00003ABU
#define HYN_MAX_TOTAL_PTS	10
#define HYN_BUF_SIZE		(4 + HYN_MAX_TOTAL_PTS * 5)

struct q100_hyn_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *dvdd_gpio;
	struct touchscreen_properties prop;
	u32 max_touches;
	u32 res_x;
	u32 res_y;
	bool is_touchpad;
	bool is_cst76xx;
	unsigned long active_slots;
};

static int hyn_wr_reg(struct i2c_client *client, u32 reg, u8 *rbuf, u16 rlen)
{
	u8 cmd[4] = {
		(reg >> 24) & 0xff,
		(reg >> 16) & 0xff,
		(reg >> 8) & 0xff,
		reg & 0xff,
	};
	int ret;

	ret = i2c_master_send(client, cmd, sizeof(cmd));
	if (ret != sizeof(cmd))
		return ret < 0 ? ret : -EIO;

	if (rlen > 0) {
		ret = i2c_master_recv(client, rbuf, rlen);
		if (ret != rlen)
			return ret < 0 ? ret : -EIO;
	}

	return 0;
}

static void hyn_hw_reset(struct q100_hyn_ts *ts)
{
	if (ts->dvdd_gpio) {
		gpiod_set_value_cansleep(ts->dvdd_gpio, 1);
		msleep(15);
	}

	if (ts->reset_gpio) {
		/* reset-gpios is GPIO_ACTIVE_LOW: 1 = assert reset (low), 0 = release (high) */
		gpiod_set_value_cansleep(ts->reset_gpio, 1);
		msleep(10);
		gpiod_set_value_cansleep(ts->reset_gpio, 0);
		msleep(50);
	}

	if (ts->is_cst76xx) {
		int ret = hyn_wr_reg(ts->client, HYN_CMD_CST76_INIT, NULL, 0);
		if (ret)
			dev_warn(&ts->client->dev, "cst76xx init cmd failed: %d\n", ret);
	}
}

static irqreturn_t q100_hyn_irq_handler(int irq, void *dev_id)
{
	struct q100_hyn_ts *ts = dev_id;
	struct i2c_client *client = ts->client;
	u8 buf[HYN_BUF_SIZE] = { 0 };
	u16 hdr_sum, calc_sum;
	u8 mode, cnt, key_cnt, total;
	unsigned long cur_slots = 0;
	int ret, i;

	ret = hyn_wr_reg(client, HYN_CMD_READ_DATA, buf, 9);
	if (ret) {
		dev_dbg(&client->dev, "read header failed: %d\n", ret);
		goto out_ack;
	}

	hdr_sum = buf[0] | ((u16)buf[1] << 8);
	mode = buf[2];
	cnt = buf[3] & 0x0f;
	key_cnt = buf[3] >> 4;
	total = cnt + key_cnt;

	if (total > HYN_MAX_TOTAL_PTS)
		goto out_ack;

	if (total > 1) {
		u16 rem = (total - 1) * 5;
		ret = i2c_master_recv(client, &buf[9], rem);
		if (ret != rem)
			goto out_ack;
	}

	calc_sum = 0x55;
	for (i = 0; i < total * 5; i++)
		calc_sum += buf[4 + i];

	/* Always ACK to deassert interrupt line */
	hyn_wr_reg(client, HYN_CMD_ACK_DATA, NULL, 0);

	if (calc_sum != hdr_sum || mode != 0xff)
		return IRQ_HANDLED;

	for (i = 0; i < cnt; i++) {
		const u8 *p = &buf[4 + key_cnt * 5 + i * 5];
		u8 id = p[4] & 0x0f;
		u8 ev = p[4] >> 4;
		u16 x = p[0] | ((u16)(p[3] & 0x0f) << 8);
		u16 y = p[1] | ((u16)(p[3] & 0xf0) << 4);
		u8 z = p[2];

		if (id >= ts->max_touches)
			continue;

		if (ev != 0) {
			__set_bit(id, &cur_slots);
			input_mt_slot(ts->input, id);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, z ? z : 1);
		}
	}

	for (i = 0; i < ts->max_touches; i++) {
		if (test_bit(i, &ts->active_slots) && !test_bit(i, &cur_slots)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}
	ts->active_slots = cur_slots;

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;

out_ack:
	hyn_wr_reg(client, HYN_CMD_ACK_DATA, NULL, 0);
	return IRQ_HANDLED;
}

static int q100_hyn_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct q100_hyn_ts *ts;
	struct input_dev *input;
	unsigned int mt_flags;
	u8 probe_buf[9];
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	i2c_set_clientdata(client, ts);

	ts->is_cst76xx = of_device_is_compatible(dev->of_node, "hyn,cst5336") ||
			 of_device_is_compatible(dev->of_node, "hyn,76xx");
	ts->is_touchpad = device_property_read_bool(dev, "q100,touchpad");

	ts->max_touches = ts->is_touchpad ? 2 : 5;
	device_property_read_u32(dev, "max-touch-number", &ts->max_touches);
	if (ts->max_touches < 1 || ts->max_touches > HYN_MAX_TOTAL_PTS)
		ts->max_touches = 5;

	ts->dvdd_gpio = devm_gpiod_get_optional(dev, "dvdd", GPIOD_OUT_LOW);
	if (IS_ERR(ts->dvdd_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->dvdd_gpio), "failed to get dvdd gpio\n");

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio), "failed to get reset gpio\n");

	hyn_hw_reset(ts);

	/* Quick I2C liveness probe; if cst5336 fails at configured addr, try 0x5b/0x2d */
	ret = hyn_wr_reg(client, HYN_CMD_READ_DATA, probe_buf, sizeof(probe_buf));
	if (ret && ts->is_cst76xx) {
		u16 alt_addr = (client->addr == 0x5b) ? 0x2d : 0x5b;
		dev_info(dev, "addr 0x%02x failed (%d), trying 0x%02x\n",
			 client->addr, ret, alt_addr);
		client->addr = alt_addr;
		ret = hyn_wr_reg(client, HYN_CMD_CST76_INIT, NULL, 0);
		if (!ret)
			ret = hyn_wr_reg(client, HYN_CMD_READ_DATA, probe_buf, sizeof(probe_buf));
	}
	if (ret) {
		dev_err(dev, "Hynitron controller did not respond at 0x%02x (%d)\n",
			client->addr, ret);
		return ret;
	}
	hyn_wr_reg(client, HYN_CMD_ACK_DATA, NULL, 0);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	ts->input = input;
	input->name = ts->is_touchpad ? "q100-keypad-touchpad" : "q100-touchscreen";
	input->id.bustype = BUS_I2C;
	input->dev.parent = dev;

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 719, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 671, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	touchscreen_parse_properties(input, true, &ts->prop);
	if (!ts->prop.max_x)
		ts->prop.max_x = 719;
	if (!ts->prop.max_y)
		ts->prop.max_y = 671;

	if (ts->is_touchpad) {
		/* Set physical resolution (~10 units/mm) so libinput treats as touchpad */
		input_abs_set_res(input, ABS_MT_POSITION_X, 10);
		input_abs_set_res(input, ABS_MT_POSITION_Y, 10);
		input_set_capability(input, EV_KEY, BTN_LEFT);
		mt_flags = INPUT_MT_POINTER | INPUT_MT_DROP_UNUSED;
	} else {
		mt_flags = INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED;
	}

	ret = input_mt_init_slots(input, ts->max_touches, mt_flags);
	if (ret)
		return ret;

	if (ts->is_touchpad) {
		input_abs_set_res(input, ABS_X, 10);
		input_abs_set_res(input, ABS_Y, 10);
	}

	ret = input_register_device(input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, q100_hyn_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					input->name, ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq %d\n", client->irq);

	dev_info(dev, "%s ready at 0x%02x (irq=%d, %ux%u, slots=%u, %s)\n",
		 input->name, client->addr, client->irq,
		 ts->prop.max_x + 1, ts->prop.max_y + 1, ts->max_touches,
		 ts->is_touchpad ? "touchpad" : "touchscreen");
	return 0;
}

static const struct of_device_id q100_hyn_of_match[] = {
	{ .compatible = "hyn,cst3530" },
	{ .compatible = "hyn,cst5336" },
	{ .compatible = "hyn,66xx" },
	{ .compatible = "hyn,76xx" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_hyn_of_match);

static const struct i2c_device_id q100_hyn_id[] = {
	{ "cst3530" },
	{ "cst5336" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, q100_hyn_id);

static struct i2c_driver q100_hyn_driver = {
	.driver = {
		.name = "q100-hynitron-ts",
		.of_match_table = q100_hyn_of_match,
	},
	.probe = q100_hyn_probe,
	.id_table = q100_hyn_id,
};
module_i2c_driver(q100_hyn_driver);

MODULE_DESCRIPTION("Hynitron CST3530/CST5336 touchscreen & keypad touchpad driver for UNIWA Q100");
MODULE_LICENSE("GPL");
