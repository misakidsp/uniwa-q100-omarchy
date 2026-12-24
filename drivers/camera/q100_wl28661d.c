// SPDX-License-Identifier: GPL-2.0-only
/*
 * Willsemi WL28661D 4-Channel Camera PMIC Regulator Driver for UNIWA Q100
 *
 * Verified live on UNIWA Q100 (I2C5 @ 0x28, Chip ID 0x00 = 0x08, EN = GPIO 156):
 *   LDO1 (dvdd1): reg 0x03, 0.600V..1.800V (step  6.0 mV), enable bit 0 (0x0e)
 *   LDO2 (dvdd2): reg 0x04, 0.600V..1.800V (step  6.0 mV), enable bit 1 (0x0e)
 *   LDO3 (avdd1): reg 0x05, 1.200V..3.400V (step 12.5 mV), enable bit 2 (0x0e)
 *   LDO4 (avdd2): reg 0x06, 1.200V..3.400V (step 12.5 mV), enable bit 3 (0x0e)
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define WL28661D_REG_CHIP_ID		0x00
#define WL28661D_REG_DISCHARGE		0x02
#define WL28661D_REG_LDO1_VOUT		0x03
#define WL28661D_REG_LDO2_VOUT		0x04
#define WL28661D_REG_LDO3_VOUT		0x05
#define WL28661D_REG_LDO4_VOUT		0x06
#define WL28661D_REG_ENABLE		0x0e
#define WL28661D_REG_MAX		0x0f

enum wl28661d_regulators {
	WL28661D_DVDD1 = 0,
	WL28661D_DVDD2,
	WL28661D_AVDD1,
	WL28661D_AVDD2,
	WL28661D_NUM_REGULATORS,
};

struct wl28661d_priv {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *enable_gpio;
};

static const struct regmap_config wl28661d_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = WL28661D_REG_MAX,
	.cache_type = REGCACHE_NONE,
};

static const struct linear_range wl28661d_dldo_ranges[] = {
	REGULATOR_LINEAR_RANGE(600000, 0x00, 0xc8, 6000),
};

static const struct linear_range wl28661d_aldo_ranges[] = {
	REGULATOR_LINEAR_RANGE(1200000, 0x00, 0xb0, 12500),
};

static const struct regulator_ops wl28661d_regulator_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.list_voltage = regulator_list_voltage_linear_range,
	.map_voltage = regulator_map_voltage_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
};

#define WL28661D_DESC(_id, _name, _ranges, _n_volt, _vsel, _en_bit)	\
	[WL28661D_##_id] = {						\
		.name = _name,						\
		.of_match = of_match_ptr(_name),			\
		.regulators_node = of_match_ptr("regulators"),		\
		.id = WL28661D_##_id,					\
		.type = REGULATOR_VOLTAGE,				\
		.owner = THIS_MODULE,					\
		.ops = &wl28661d_regulator_ops,				\
		.linear_ranges = _ranges,				\
		.n_linear_ranges = ARRAY_SIZE(_ranges),			\
		.n_voltages = _n_volt,					\
		.vsel_reg = _vsel,					\
		.vsel_mask = 0xff,					\
		.enable_reg = WL28661D_REG_ENABLE,			\
		.enable_mask = BIT(_en_bit),				\
		.enable_time = 200,					\
	}

static const struct regulator_desc wl28661d_descs[WL28661D_NUM_REGULATORS] = {
	WL28661D_DESC(DVDD1, "dvdd1", wl28661d_dldo_ranges, 0xc9,
		      WL28661D_REG_LDO1_VOUT, 0),
	WL28661D_DESC(DVDD2, "dvdd2", wl28661d_dldo_ranges, 0xc9,
		      WL28661D_REG_LDO2_VOUT, 1),
	WL28661D_DESC(AVDD1, "avdd1", wl28661d_aldo_ranges, 0xb1,
		      WL28661D_REG_LDO3_VOUT, 2),
	WL28661D_DESC(AVDD2, "avdd2", wl28661d_aldo_ranges, 0xb1,
		      WL28661D_REG_LDO4_VOUT, 3),
};

static int wl28661d_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct wl28661d_priv *priv;
	struct regulator_config cfg = { };
	struct regulator_dev *rdev;
	unsigned int chip_id = 0;
	int i, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	i2c_set_clientdata(client, priv);

	priv->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->enable_gpio),
				     "failed to get enable gpio\n");
	if (priv->enable_gpio)
		usleep_range(2000, 3000);

	priv->regmap = devm_regmap_init_i2c(client, &wl28661d_regmap_config);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap),
				     "failed to init regmap\n");

	ret = regmap_read(priv->regmap, WL28661D_REG_CHIP_ID, &chip_id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read chip id\n");

	/* Safe defaults: active discharge enabled, all LDOs disabled, 1.2V / 2.8V */
	regmap_write(priv->regmap, WL28661D_REG_ENABLE, 0x00);
	regmap_write(priv->regmap, WL28661D_REG_DISCHARGE, 0x0f);
	regmap_write(priv->regmap, WL28661D_REG_LDO1_VOUT, 0x64); /* 1.2V */
	regmap_write(priv->regmap, WL28661D_REG_LDO2_VOUT, 0x64); /* 1.2V */
	regmap_write(priv->regmap, WL28661D_REG_LDO3_VOUT, 0x80); /* 2.8V */
	regmap_write(priv->regmap, WL28661D_REG_LDO4_VOUT, 0x80); /* 2.8V */

	cfg.dev = dev;
	cfg.regmap = priv->regmap;
	cfg.driver_data = priv;

	for (i = 0; i < WL28661D_NUM_REGULATORS; i++) {
		rdev = devm_regulator_register(dev, &wl28661d_descs[i], &cfg);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev),
					     "failed to register %s\n",
					     wl28661d_descs[i].name);
	}

	dev_info(dev, "WL28661D camera PMIC probed (chip_id=0x%02x)\n", chip_id);
	return 0;
}

static const struct of_device_id wl28661d_of_match[] = {
	{ .compatible = "willsemi,wl28661d" },
	{ .compatible = "wl28661d" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl28661d_of_match);

static const struct i2c_device_id wl28661d_id[] = {
	{ "wl28661d", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, wl28661d_id);

static struct i2c_driver wl28661d_driver = {
	.driver = {
		.name = "q100-wl28661d",
		.of_match_table = wl28661d_of_match,
	},
	.probe = wl28661d_probe,
	.id_table = wl28661d_id,
};
module_i2c_driver(wl28661d_driver);

MODULE_DESCRIPTION("Willsemi WL28661D 4-channel Camera PMIC Regulator Driver");
MODULE_LICENSE("GPL");
