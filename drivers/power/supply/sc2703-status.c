// SPDX-License-Identifier: GPL-2.0
/*
 * Status of the Unisoc SC2703 charger, read only. Whatever ran before Linux
 * configured charging; nothing here changes it. Fields and current codes from
 * the vendor include/linux/mfd/sc2703_regs.h and sc2703-charger.c.
 */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/power_supply.h>

#define STATUS_A	0x00
#define ADP_DET		BIT(0)
#define STATUS_D	0x03
#define CHG_STAT	GENMASK(2, 0)
#define DCDC_CTRL_D	0x20
#define IIN_LIM0	GENMASK(2, 0)

static const int limit_ua[] = {
	100000, 150000, 500000, 900000, 1500000, 2000000, 2500000, 3000000,
};

static const enum power_supply_property sc2703_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static int sc2703_get(struct power_supply *psy, enum power_supply_property prop,
		      union power_supply_propval *val)
{
	struct i2c_client *client = power_supply_get_drvdata(psy);
	int reg;

	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		reg = i2c_smbus_read_byte_data(client, DCDC_CTRL_D);
		if (reg < 0)
			return reg;
		val->intval = limit_ua[reg & IIN_LIM0];
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_STATUS:
		reg = i2c_smbus_read_byte_data(client, STATUS_A);
		if (reg < 0)
			return reg;
		if (prop == POWER_SUPPLY_PROP_ONLINE) {
			val->intval = !!(reg & ADP_DET);
			return 0;
		}
		if (!(reg & ADP_DET)) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
		reg = i2c_smbus_read_byte_data(client, STATUS_D);
		if (reg < 0)
			return reg;
		switch (reg & CHG_STAT) {
		case 1 ... 4: /* precharge, CC, CV, top-off */
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 5:
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		default: /* DC/DC off or fault */
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc sc2703_desc = {
	.name = "sc2703_charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sc2703_props,
	.num_properties = ARRAY_SIZE(sc2703_props),
	.get_property = sc2703_get,
};

static int sc2703_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = {
		.drv_data = client, .fwnode = dev_fwnode(&client->dev),
	};
	struct power_supply *psy;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_READ_BYTE_DATA))
		return -EOPNOTSUPP;
	psy = devm_power_supply_register(&client->dev, &sc2703_desc, &cfg);
	return PTR_ERR_OR_ZERO(psy);
}

static const struct of_device_id sc2703_match[] = {
	{ .compatible = "sprd,sc2703" }, {}
};
MODULE_DEVICE_TABLE(of, sc2703_match);

static struct i2c_driver sc2703_driver = {
	.probe = sc2703_probe,
	.driver = { .name = "sc2703-status", .of_match_table = sc2703_match },
};
module_i2c_driver(sc2703_driver);
MODULE_LICENSE("GPL");
