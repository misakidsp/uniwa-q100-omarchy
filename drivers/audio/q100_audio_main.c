// SPDX-License-Identifier: GPL-2.0
/*
 * UNIWA Q100 Audio Module:
 *  - MT6789 AFE (DL1 -> I2S3 stereo + ADDA headphones/earpiece, VUL12 mic)
 *  - MT6366 (MT6358) PMIC codec + ACCDET headset jack detection
 *  - Dual Awinic AW88394 (PID 0x2437) I2S3 stereo smart speaker amplifiers
 *    on i2c6 @ 0x34 (Left, reset=GPIO26) and 0x35 (Right, reset=GPIO159)
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>

extern int q25_register_audio_card(void);
extern void q25_unregister_audio_card(void);
extern int q25_mt6358_accdet_register(void);
extern void q25_mt6358_accdet_unregister(void);

#define AW88394_REG_ID		0x00
#define AW88394_REG_SYSST	0x01
#define AW88394_REG_SYSINT	0x02
#define AW88394_REG_SYSCTRL	0x04
#define AW88394_PID_2437	0x2437

/* SYSCTRL (0x04): base from Q100 aw883xx_acf.bin is 0x4640 */
#define AW88394_SYSCTRL_ON_DSPBY	0x4644 /* PWDN=0, AMPPD=0, DSPBY=1, HMUTE=0 */
#define AW88394_SYSCTRL_OFF		0x4747 /* PWDN=1, AMPPD=1, DSPBY=1, HMUTE=1 */

struct aw_reg_val {
	u8 reg;
	u16 val;
};

/* Factory Music profile registers extracted from Q100 aw883xx_acf.bin */
static const struct aw_reg_val aw88394_common_regs[] = {
	{ 0x03, 0xffff },
	{ 0x08, 0x0060 },
	{ 0x0a, 0x2c01 }, { 0x0b, 0x2590 }, { 0x0c, 0x1c64 }, { 0x0d, 0x001b },
	{ 0x0e, 0x4a07 }, { 0x0f, 0x5080 }, { 0x10, 0xabab }, { 0x11, 0x2f00 },
	{ 0x12, 0x2101 }, { 0x13, 0x900b }, { 0x38, 0x0020 }, { 0x43, 0x0000 },
	{ 0x44, 0x0000 }, { 0x47, 0x00a0 }, { 0x50, 0xff40 }, { 0x51, 0x40e8 },
	{ 0x52, 0x5f08 }, { 0x53, 0x0002 }, { 0x54, 0xb002 }, { 0x55, 0x14d0 },
	{ 0x56, 0x1129 }, { 0x57, 0x1884 }, { 0x58, 0x20ff }, { 0x59, 0x2c39 },
	{ 0x60, 0x0f0d }, { 0x61, 0x6923 }, { 0x62, 0x8850 }, { 0x63, 0x4029 },
	{ 0x64, 0xc78f }, { 0x65, 0x801a }, { 0x66, 0x15ac }, { 0x67, 0x460c },
	{ 0x68, 0xc989 }, { 0x69, 0x3541 }, { 0x6a, 0x4db8 }, { 0x6b, 0xd6f9 },
	{ 0x6c, 0x7ace }, { 0x6d, 0xec7c }, { 0x6e, 0x000c },
};

static const struct aw_reg_val aw88394_left_regs[] = {
	{ 0x05, 0x1806 }, /* SYSCTRL2 (gain/vol) */
	{ 0x06, 0x04e8 }, /* I2SCTRL1: 48kHz, 64fs/32-bit, I2S std, Left ch */
	{ 0x07, 0x0103 },
	{ 0x09, 0x90a0 },
};

static const struct aw_reg_val aw88394_right_regs[] = {
	{ 0x05, 0x1806 }, /* balanced stereo gain */
	{ 0x06, 0x08e8 }, /* I2SCTRL1: 48kHz, 64fs/32-bit, I2S std, Right ch */
	{ 0x07, 0x0107 },
	{ 0x09, 0x4d56 },
};

struct q100_aw88394 {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	u32 channel;
};

static DEFINE_MUTEX(q100_pa_lock);
static struct q100_aw88394 *q100_pas[2];

static int aw_i2c_read16(struct i2c_client *client, u8 reg, u16 *val)
{
	u8 buf[2];
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 2, .buf = buf },
	};
	int ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	*val = ((u16)buf[0] << 8) | buf[1];
	return 0;
}

static int aw_i2c_write16(struct i2c_client *client, u8 reg, u16 val)
{
	u8 buf[3] = { reg, (val >> 8) & 0xff, val & 0xff };
	int ret = i2c_master_send(client, buf, sizeof(buf));
	return (ret == sizeof(buf)) ? 0 : (ret < 0 ? ret : -EIO);
}

static int aw88394_program_regs(struct q100_aw88394 *pa)
{
	const struct aw_reg_val *ch_regs = (pa->channel == 0) ?
					   aw88394_left_regs : aw88394_right_regs;
	size_t ch_len = (pa->channel == 0) ?
			ARRAY_SIZE(aw88394_left_regs) : ARRAY_SIZE(aw88394_right_regs);
	size_t i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(aw88394_common_regs); i++) {
		ret = aw_i2c_write16(pa->client, aw88394_common_regs[i].reg,
				     aw88394_common_regs[i].val);
		if (ret)
			return ret;
	}
	for (i = 0; i < ch_len; i++) {
		ret = aw_i2c_write16(pa->client, ch_regs[i].reg, ch_regs[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

static void aw88394_set_power(struct q100_aw88394 *pa, bool on)
{
	u16 st = 0, dummy = 0;

	if (on) {
		aw88394_program_regs(pa);
		/* Power up chip + amp in DSP-bypass mode, muted first */
		aw_i2c_write16(pa->client, AW88394_REG_SYSCTRL,
			       AW88394_SYSCTRL_ON_DSPBY | BIT(8));
		usleep_range(3000, 4000);
		/* Clear pending interrupts and check PLL/SYSST */
		aw_i2c_read16(pa->client, AW88394_REG_SYSINT, &dummy);
		aw_i2c_read16(pa->client, AW88394_REG_SYSST, &st);
		/* Unmute */
		aw_i2c_write16(pa->client, AW88394_REG_SYSCTRL,
			       AW88394_SYSCTRL_ON_DSPBY);
		dev_info(&pa->client->dev, "AW88394 ch%u ON (SYSST=0x%04x)\n",
			 pa->channel, st);
	} else {
		aw_i2c_write16(pa->client, AW88394_REG_SYSCTRL, AW88394_SYSCTRL_OFF);
	}
}

/* Hooks called by q25_afe_pcm.c on playback prepare/close/route switch */
int oca72xxx_set_profile(int dev_index, char *profile);
int oca72xxx_set_profile(int dev_index, char *profile)
{
	bool on = profile && (strcmp(profile, "Off") != 0);
	int i;

	mutex_lock(&q100_pa_lock);
	for (i = 0; i < ARRAY_SIZE(q100_pas); i++) {
		if (q100_pas[i])
			aw88394_set_power(q100_pas[i], on);
	}
	mutex_unlock(&q100_pa_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(oca72xxx_set_profile);

int oca72xxx_add_codec_controls(void *codec);
int oca72xxx_add_codec_controls(void *codec)
{
	return 0;
}
EXPORT_SYMBOL_GPL(oca72xxx_add_codec_controls);

static int q100_aw88394_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct q100_aw88394 *pa;
	u16 chip_id = 0;
	int ret;

	pa = devm_kzalloc(dev, sizeof(*pa), GFP_KERNEL);
	if (!pa)
		return -ENOMEM;

	pa->client = client;
	i2c_set_clientdata(client, pa);
	device_property_read_u32(dev, "awinic,audio-channel", &pa->channel);
	if (pa->channel > 1)
		pa->channel = (client->addr == 0x35) ? 1 : 0;

	pa->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pa->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(pa->reset_gpio), "reset gpio failed\n");

	if (pa->reset_gpio) {
		gpiod_set_value_cansleep(pa->reset_gpio, 0);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(pa->reset_gpio, 1);
		usleep_range(2000, 3000);
	}

	ret = aw_i2c_read16(client, AW88394_REG_ID, &chip_id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read chip id at 0x%02x\n",
				     client->addr);

	if (chip_id != AW88394_PID_2437) {
		dev_warn(dev, "unexpected chip id 0x%04x at 0x%02x\n",
			 chip_id, client->addr);
	}

	/* Put in clean low-power state until playback starts */
	aw_i2c_write16(client, AW88394_REG_SYSCTRL, AW88394_SYSCTRL_OFF);

	mutex_lock(&q100_pa_lock);
	q100_pas[pa->channel] = pa;
	mutex_unlock(&q100_pa_lock);

	dev_info(dev, "AW88394 speaker PA ch%u ready at 0x%02x (PID=0x%04x)\n",
		 pa->channel, client->addr, chip_id);
	return 0;
}

static void q100_aw88394_remove(struct i2c_client *client)
{
	struct q100_aw88394 *pa = i2c_get_clientdata(client);

	mutex_lock(&q100_pa_lock);
	aw88394_set_power(pa, false);
	if (pa->channel < ARRAY_SIZE(q100_pas) && q100_pas[pa->channel] == pa)
		q100_pas[pa->channel] = NULL;
	mutex_unlock(&q100_pa_lock);
}

static const struct of_device_id q100_aw88394_of_match[] = {
	{ .compatible = "awinic,aw88395" },
	{ .compatible = "awinic,aw88394" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_aw88394_of_match);

static const struct i2c_device_id q100_aw88394_id[] = {
	{ "aw88395" },
	{ "aw88394" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, q100_aw88394_id);

static struct i2c_driver q100_aw88394_driver = {
	.driver = {
		.name = "q100-aw88394-pa",
		.of_match_table = q100_aw88394_of_match,
	},
	.probe = q100_aw88394_probe,
	.remove = q100_aw88394_remove,
	.id_table = q100_aw88394_id,
};

static int __init q100_audio_init(void)
{
	int ret;

	ret = i2c_add_driver(&q100_aw88394_driver);
	if (ret)
		pr_warn("q100-audio: aw88394 i2c driver register failed: %d\n", ret);

	ret = q25_mt6358_accdet_register();
	if (ret)
		pr_warn("q100-audio: accdet register failed (%d), continuing\n", ret);

	ret = q25_register_audio_card();
	if (ret) {
		pr_err("q100-audio: failed to register audio card: %d\n", ret);
		q25_mt6358_accdet_unregister();
		i2c_del_driver(&q100_aw88394_driver);
		return ret;
	}

	return 0;
}

static void __exit q100_audio_exit(void)
{
	q25_unregister_audio_card();
	q25_mt6358_accdet_unregister();
	i2c_del_driver(&q100_aw88394_driver);
}

module_init(q100_audio_init);
module_exit(q100_audio_exit);

MODULE_DESCRIPTION("UNIWA Q100 MT6789 AFE (I2S3 + ADDA) + MT6366 + Dual AW88394 Audio Driver");
MODULE_LICENSE("GPL");
