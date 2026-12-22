// SPDX-License-Identifier: GPL-2.0
/*
 * Southchip SCV89602D USB battery charger status driver for UNIWA Q100.
 *
 * Reads VBUS presence (reg 0x94 bit 2) and charge state (reg 0x42 bits 7:5)
 * from the SCV89602D at i2c5 0x6b and exposes a "usb" power_supply that
 * supplies "battery" (q25_mt6358_gauge) so userspace/Waybar displays real-time
 * Charging / Full / Not charging / Discharging state.
 */

#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#define SCV89602D_REG_CHG_STAT		0x42
#define SCV89602D_REG_VBUS_STAT		0x94
#define  SCV89602D_VBUS_GD_BIT		BIT(2)

#define SCV89602D_POLL_MS		5000

struct q100_scv89602 {
	struct i2c_client *client;
	struct power_supply *psy;
	struct delayed_work poll_work;
	int online;
	int status;
};

static char *q100_charger_supplied_to[] = {
	"battery",
};

static int scv89602_read_state(struct q100_scv89602 *chg, int *online, int *status)
{
	s32 vbus_reg, chg_reg;
	u8 vbus_stat, chg_stat;

	vbus_reg = i2c_smbus_read_byte_data(chg->client, SCV89602D_REG_VBUS_STAT);
	if (vbus_reg < 0)
		return vbus_reg;

	chg_reg = i2c_smbus_read_byte_data(chg->client, SCV89602D_REG_CHG_STAT);
	if (chg_reg < 0)
		return chg_reg;

	/* VBUS_STAT = bits 7:5 of reg 0x94: 0=none, 1..6=USB/adapter, 7=OTG */
	vbus_stat = (vbus_reg >> 5) & 0x07;
	if (vbus_stat == 0 || vbus_stat == 7) {
		*online = 0;
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		return 0;
	}

	*online = 1;
	chg_stat = (chg_reg >> 5) & 0x07;
	switch (chg_stat) {
	case 0:
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case 1: /* trickle */
	case 2: /* pre-charge */
	case 3: /* fast-charge */
	case 4: /* taper */
		*status = POWER_SUPPLY_STATUS_CHARGING;
		break;
	case 5: /* termination done */
		*status = POWER_SUPPLY_STATUS_FULL;
		break;
	default:
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	}
	return 0;
}

static void scv89602_poll_work(struct work_struct *work)
{
	struct q100_scv89602 *chg = container_of(work, struct q100_scv89602,
						 poll_work.work);
	int online = chg->online, status = chg->status;

	if (scv89602_read_state(chg, &online, &status) == 0) {
		if (online != chg->online || status != chg->status) {
			chg->online = online;
			chg->status = status;
			power_supply_changed(chg->psy);
		}
	}

	schedule_delayed_work(&chg->poll_work, msecs_to_jiffies(SCV89602D_POLL_MS));
}

static irqreturn_t scv89602_irq_handler(int irq, void *dev_id)
{
	struct q100_scv89602 *chg = dev_id;

	mod_delayed_work(system_wq, &chg->poll_work, msecs_to_jiffies(100));
	return IRQ_HANDLED;
}

static enum power_supply_property scv89602_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static int scv89602_get_property(struct power_supply *psy,
				 enum power_supply_property psp,
				 union power_supply_propval *val)
{
	struct q100_scv89602 *chg = power_supply_get_drvdata(psy);
	int online, status;

	if (scv89602_read_state(chg, &online, &status) == 0) {
		chg->online = online;
		chg->status = status;
	}

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = chg->online;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = chg->status;
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = chg->online ? POWER_SUPPLY_USB_TYPE_SDP :
					    POWER_SUPPLY_USB_TYPE_UNKNOWN;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc scv89602_psy_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = scv89602_props,
	.num_properties = ARRAY_SIZE(scv89602_props),
	.get_property = scv89602_get_property,
};

static int scv89602_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct q100_scv89602 *chg;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->client = client;
	i2c_set_clientdata(client, chg);
	INIT_DELAYED_WORK(&chg->poll_work, scv89602_poll_work);

	ret = scv89602_read_state(chg, &chg->online, &chg->status);
	if (ret)
		return dev_err_probe(dev, ret, "SCV89602D not responding at 0x%02x\n",
				     client->addr);

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);
	psy_cfg.supplied_to = q100_charger_supplied_to;
	psy_cfg.num_supplicants = ARRAY_SIZE(q100_charger_supplied_to);

	chg->psy = devm_power_supply_register(dev, &scv89602_psy_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return PTR_ERR(chg->psy);

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						scv89602_irq_handler,
						IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
						"scv89602d", chg);
		if (ret)
			dev_warn(dev, "IRQ %d request failed (%d), using polling\n",
				 client->irq, ret);
	}

	schedule_delayed_work(&chg->poll_work, msecs_to_jiffies(SCV89602D_POLL_MS));
	power_supply_changed(chg->psy);

	dev_info(dev, "SCV89602D charger ready at 0x%02x (online=%d, status=%d)\n",
		 client->addr, chg->online, chg->status);
	return 0;
}

static void scv89602_remove(struct i2c_client *client)
{
	struct q100_scv89602 *chg = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&chg->poll_work);
}

static const struct of_device_id scv89602_of_match[] = {
	{ .compatible = "southchip,scv89602d" },
	{ .compatible = "sc,scv89602d" },
	{ }
};
MODULE_DEVICE_TABLE(of, scv89602_of_match);

static const struct i2c_device_id scv89602_id[] = {
	{ "scv89602d" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, scv89602_id);

static struct i2c_driver scv89602_driver = {
	.driver = {
		.name = "q100-scv89602-charger",
		.of_match_table = scv89602_of_match,
	},
	.probe = scv89602_probe,
	.remove = scv89602_remove,
	.id_table = scv89602_id,
};
module_i2c_driver(scv89602_driver);

MODULE_DESCRIPTION("Southchip SCV89602D USB charger status driver for UNIWA Q100");
MODULE_LICENSE("GPL");
