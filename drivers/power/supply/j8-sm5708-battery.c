// SPDX-License-Identifier: GPL-2.0-only
/* Read-only battery and wired charging telemetry for the Galaxy J8. */

#include <linux/bitops.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#define SM5708_DEVICE_ID		0x00
#define SM5708_SOC		0x05
#define SM5708_VOLTAGE		0x07
#define SM5708_CURRENT		0x08
#define SM5708_OP_STATUS	0x10
#define SM5708_GAUGE_READY	BIT(4)
#define SM5708_J8_REVISION	0x0b
#define SM5708_POLL_SECONDS	30
#define SM5708_CHARGER_POLL_SECONDS	3

/* Charger registers at the separate SM5708 I2C address. */
#define SM5708_CHG_STATUS1	0x08
#define SM5708_CHG_STATUS2	0x09
#define SM5708_VBUS_OK		BIT(0)
#define SM5708_CHG_ON		BIT(3)
#define SM5708_CHG_DONE		BIT(6)

/* Samsung health HAL cable types for the battery's online property. */
enum j8_battery_cable {
	J8_BATTERY_CABLE_UNKNOWN = 0,
	J8_BATTERY_CABLE_NONE = 1,
	J8_BATTERY_CABLE_USB = 4,
};

struct j8_sm5708 {
	struct i2c_client *client;
	struct i2c_client *charger;
	struct power_supply *battery;
	struct power_supply *usb;
	struct delayed_work poll;
	int capacity;
	int usb_online;
	int status;
};

static int sm5708_read(struct i2c_client *client, u8 reg)
{
	u8 word[2];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(client, reg, sizeof(word), word);
	if (ret < 0)
		return ret;
	if (ret != sizeof(word))
		return -EIO;

	return word[0] | (word[1] << 8);
}

static int sm5708_capacity(struct i2c_client *client)
{
	int raw = sm5708_read(client, SM5708_OP_STATUS);

	if (raw < 0)
		return raw;
	if (!(raw & SM5708_GAUGE_READY))
		return -ENODATA;

	raw = sm5708_read(client, SM5708_SOC);
	if (raw < 0)
		return raw;
	/* The J8's stock gauge configuration allows up to 7% over range. */
	if (raw > (107 << 8))
		return -ENODATA;

	/* SOC uses an 8-bit fractional part, in units of percent. */
	return min(raw >> 8, 100);
}

static int sm5708_voltage(struct i2c_client *client)
{
	int raw = sm5708_read(client, SM5708_VOLTAGE);

	if (raw < 0)
		return raw;

	return (raw & GENMASK(13, 0)) * 1000000LL / 2048;
}

static int sm5708_get_property(struct power_supply *psy,
			      enum power_supply_property prop,
			      union power_supply_propval *val)
{
	struct j8_sm5708 *gauge = power_supply_get_drvdata(psy);
	struct i2c_client *client = gauge->client;
	int raw;

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = READ_ONCE(gauge->status);
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		raw = READ_ONCE(gauge->usb_online);
		if (raw < 0)
			val->intval = J8_BATTERY_CABLE_UNKNOWN;
		else if (raw)
			val->intval = J8_BATTERY_CABLE_USB;
		else
			val->intval = J8_BATTERY_CABLE_NONE;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		raw = sm5708_voltage(client);
		val->intval = raw > 0 && raw <= 5000000 &&
			      sm5708_capacity(client) >= 0;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		raw = sm5708_capacity(client);
		if (raw < 0)
			return raw;
		val->intval = raw;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		raw = sm5708_voltage(client);
		if (raw <= 0 || raw > 5000000)
			return raw < 0 ? raw : -ENODATA;
		val->intval = raw;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		raw = sm5708_read(client, SM5708_CURRENT);
		if (raw < 0)
			return raw;
		/* Current is sign-magnitude, with a scale of 2048 steps/A. */
		val->intval = (raw & GENMASK(12, 0)) * 1000000LL / 2048;
		if (raw & BIT(15))
			val->intval = -val->intval;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property sm5708_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
};

static const struct power_supply_desc sm5708_battery = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sm5708_properties,
	.num_properties = ARRAY_SIZE(sm5708_properties),
	.get_property = sm5708_get_property,
};

static int sm5708_get_usb_property(struct power_supply *psy,
				  enum power_supply_property prop,
				  union power_supply_propval *val)
{
	struct j8_sm5708 *gauge = power_supply_get_drvdata(psy);
	int online = READ_ONCE(gauge->usb_online);

	if (prop != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	if (online < 0)
		return -ENODATA;
	val->intval = online;
	return 0;
}

static enum power_supply_property sm5708_usb_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc sm5708_usb = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sm5708_usb_properties,
	.num_properties = ARRAY_SIZE(sm5708_usb_properties),
	.get_property = sm5708_get_usb_property,
};

static void sm5708_read_charger(struct j8_sm5708 *gauge, int *online,
			       int *status)
{
	int reg;

	*online = -ENODATA;
	*status = POWER_SUPPLY_STATUS_UNKNOWN;
	if (!gauge->charger)
		return;

	reg = i2c_smbus_read_byte_data(gauge->charger, SM5708_CHG_STATUS1);
	if (reg < 0)
		return;

	*online = !!(reg & SM5708_VBUS_OK);
	if (!*online) {
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		return;
	}

	reg = i2c_smbus_read_byte_data(gauge->charger, SM5708_CHG_STATUS2);
	if (reg < 0)
		return;

	if (reg & SM5708_CHG_DONE)
		*status = POWER_SUPPLY_STATUS_FULL;
	else if (reg & SM5708_CHG_ON)
		*status = POWER_SUPPLY_STATUS_CHARGING;
	else
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static void sm5708_poll(struct work_struct *work)
{
	struct j8_sm5708 *gauge = container_of(to_delayed_work(work),
					     struct j8_sm5708, poll);
	unsigned int seconds = gauge->charger ? SM5708_CHARGER_POLL_SECONDS :
					       SM5708_POLL_SECONDS;
	int capacity = sm5708_capacity(gauge->client);
	int online, status;
	bool online_changed, status_changed;

	sm5708_read_charger(gauge, &online, &status);
	online_changed = online != READ_ONCE(gauge->usb_online);
	status_changed = status != READ_ONCE(gauge->status);
	WRITE_ONCE(gauge->usb_online, online);
	WRITE_ONCE(gauge->status, status);

	if (online_changed || status_changed)
		dev_info(&gauge->client->dev, "wired input %d, battery status %d\n",
			 online, status);
	if (online_changed && gauge->usb)
		power_supply_changed(gauge->usb);
	if (capacity != gauge->capacity || status_changed || online_changed) {
		gauge->capacity = capacity;
		power_supply_changed(gauge->battery);
	}
	queue_delayed_work(system_freezable_wq, &gauge->poll,
			   seconds * HZ);
}

static void sm5708_stop_poll(void *data)
{
	struct j8_sm5708 *gauge = data;

	cancel_delayed_work_sync(&gauge->poll);
	if (gauge->usb)
		power_supply_unregister(gauge->usb);
}

static void sm5708_put_charger(void *data)
{
	struct i2c_client *charger = data;

	put_device(&charger->dev);
}

static int sm5708_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = {};
	struct j8_sm5708 *gauge;
	struct device_node *charger_node;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_READ_I2C_BLOCK))
		return -EOPNOTSUPP;

	ret = sm5708_read(client, SM5708_DEVICE_ID);
	if (ret < 0)
		return ret;
	if (ret != SM5708_J8_REVISION) {
		dev_err(&client->dev, "Unexpected gauge ID %#x\n", ret);
		return -ENODEV;
	}

	gauge = devm_kzalloc(&client->dev, sizeof(*gauge), GFP_KERNEL);
	if (!gauge)
		return -ENOMEM;

	gauge->client = client;
	charger_node = of_parse_phandle(client->dev.of_node, "samsung,charger", 0);
	if (charger_node) {
		gauge->charger = of_find_i2c_device_by_node(charger_node);
		of_node_put(charger_node);
		if (!gauge->charger)
			return -EPROBE_DEFER;
		ret = devm_add_action_or_reset(&client->dev, sm5708_put_charger,
					      gauge->charger);
		if (ret)
			return ret;
	}

	gauge->capacity = sm5708_capacity(client);
	sm5708_read_charger(gauge, &gauge->usb_online, &gauge->status);
	cfg.drv_data = gauge;
	cfg.of_node = client->dev.of_node;
	gauge->battery = devm_power_supply_register(&client->dev,
						    &sm5708_battery, &cfg);
	if (IS_ERR(gauge->battery))
		return PTR_ERR(gauge->battery);

	if (gauge->charger) {
		/*
		 * Keep the status-only input with the battery telemetry so the
		 * Android health HAL can read both under its existing label.
		 */
		cfg.of_node = NULL;
		gauge->usb = power_supply_register_no_ws(&gauge->battery->dev,
							&sm5708_usb, &cfg);
		if (IS_ERR(gauge->usb)) {
			dev_warn(&client->dev, "USB supply registration failed: %ld\n",
				 PTR_ERR(gauge->usb));
			gauge->usb = NULL;
		}
		dev_info(&client->dev, "wired input %d, battery status %d\n",
			 gauge->usb_online, gauge->status);
	}

	INIT_DELAYED_WORK(&gauge->poll, sm5708_poll);
	ret = devm_add_action_or_reset(&client->dev, sm5708_stop_poll, gauge);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &gauge->poll,
			   (gauge->charger ? SM5708_CHARGER_POLL_SECONDS :
					     SM5708_POLL_SECONDS) * HZ);
	dev_info(&client->dev, "SM5708 battery telemetry registered\n");
	return 0;
}

static const struct of_device_id sm5708_of_match[] = {
	{ .compatible = "samsung,j8-sm5708-fuel-gauge" },
	{}
};
MODULE_DEVICE_TABLE(of, sm5708_of_match);

static struct i2c_driver sm5708_driver = {
	.driver = {
		.name = "j8-sm5708-battery",
		.of_match_table = sm5708_of_match,
	},
	.probe_new = sm5708_probe,
};
module_i2c_driver(sm5708_driver);

MODULE_DESCRIPTION("Samsung Galaxy J8 SM5708 battery telemetry");
MODULE_LICENSE("GPL");
