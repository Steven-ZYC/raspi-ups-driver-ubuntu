// SPDX-License-Identifier: GPL-2.0-only
/*
 * UPS HAT E Battery Driver
 *
 * I2C power_supply driver for the UPS HAT E add-on board.
 * Exposes battery status, capacity, voltage, current, cell voltages
 * and VBUS (Type-C) telemetry via the Linux power_supply subsystem
 * so Ubuntu 24, UPower, and GNOME recognize it as a system battery.
 *
 * I2C device at 0x2d on Raspberry Pi 5.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/param.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <asm/unaligned.h>

#define DRIVER_NAME "ups_hat_battery"

/* I2C registers */
#define REG_STATUS    0x02
#define REG_VBUS      0x10  /* 6 bytes: V, I, P (u16 LE, mV/mA/mW) */
#define REG_BATTERY   0x20  /* 12 bytes: V, I, %, cap, tte, ttf */
#define REG_CELLV     0x30  /* 8 bytes: cell V1..V4 (u16 LE, mV) */
#define REG_SHUTDOWN  0x01  /* write 0x55 to cut power */

/* Status bits in REG_STATUS */
#define STATUS_FAST_CHG  BIT(6)
#define STATUS_CHARGING  BIT(7)
#define STATUS_DISCHARGE BIT(5)

/* Power supply properties exposed to sysfs / UPower */
static enum power_supply_property ups_hat_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

struct ups_hat_data {
	struct i2c_client *client;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;

	/* Cached battery values (all in kernel units) */
	int status;              /* POWER_SUPPLY_STATUS_* */
	int capacity;            /* 0..100 % */
	int voltage_now;         /* µV */
	int current_now;         /* µA, negative = discharge */
	int charge_now;          /* µAh */
	int time_to_empty;       /* minutes */
	int time_to_full;        /* minutes */

	/* Additional telemetry exposed as device attributes */
	int cell_voltage[4];     /* mV */
	int vbus_voltage;        /* mV */
	int vbus_current;        /* mA */
	int vbus_power;          /* mW */
};

/* ------------------------------------------------------------------ */
/* I2C helpers                                                        */
/* ------------------------------------------------------------------ */

static int read_reg16(const struct i2c_client *client, u8 reg, u8 *buf, int count)
{
	int ret = i2c_smbus_read_i2c_block_data(client, reg, count, buf);
	if (ret < 0) {
		dev_err(&client->dev, "I2C read reg 0x%02x failed: %d\n", reg, ret);
		return ret;
	}
	if (ret != count) {
		dev_err(&client->dev, "I2C read reg 0x%02x short: got %d expect %d\n",
			reg, ret, count);
		return -EIO;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Data refresh (workqueue callback, every 2s)                        */
/* ------------------------------------------------------------------ */

static void ups_hat_refresh(struct work_struct *work)
{
	struct ups_hat_data *data = container_of(work, struct ups_hat_data, work.work);
	struct i2c_client *client = data->client;
	u8 buf[12];
	s32 val;
	int ret;

	mutex_lock(&data->lock);

	/* --- Status register --- */
	val = i2c_smbus_read_byte_data(client, REG_STATUS);
	if (val < 0)
		goto out;
	if (val & STATUS_FAST_CHG)
		data->status = POWER_SUPPLY_STATUS_CHARGING;
	else if (val & STATUS_CHARGING)
		data->status = POWER_SUPPLY_STATUS_CHARGING;
	else if (val & STATUS_DISCHARGE)
		data->status = POWER_SUPPLY_STATUS_DISCHARGING;
	else
		data->status = POWER_SUPPLY_STATUS_NOT_CHARGING;

	/* --- VBUS telemetry (6 bytes) --- */
	ret = read_reg16(client, REG_VBUS, buf, 6);
	if (ret)
		goto out;
	data->vbus_voltage = get_unaligned_le16(&buf[0]); /* mV */
	data->vbus_current = get_unaligned_le16(&buf[2]); /* mA */
	data->vbus_power   = get_unaligned_le16(&buf[4]); /* mW */

	/* --- Battery data (12 bytes) --- */
	ret = read_reg16(client, REG_BATTERY, buf, 12);
	if (ret)
		goto out;

	{
		u16 v_mv   = get_unaligned_le16(&buf[0]);
		s16 i_ma   = (s16)get_unaligned_le16(&buf[2]);
		u16 cap_pct = get_unaligned_le16(&buf[4]);
		u16 remain  = get_unaligned_le16(&buf[6]);
		u16 tte     = get_unaligned_le16(&buf[8]);
		u16 ttf     = get_unaligned_le16(&buf[10]);

		data->voltage_now    = v_mv * 1000;      /* mV -> µV */
		data->current_now    = i_ma * 1000;      /* mA -> µA */
		data->capacity       = cap_pct;
		data->charge_now     = remain * 1000;    /* mAh -> µAh */

		if (data->status == POWER_SUPPLY_STATUS_DISCHARGING)
			data->time_to_empty = tte;  /* minutes */
		else
			data->time_to_empty = 0;

		if (data->status == POWER_SUPPLY_STATUS_CHARGING)
			data->time_to_full = ttf;    /* minutes */
		else
			data->time_to_full = 0;
	}

	/* --- Cell voltages (8 bytes, 4× u16 mV) --- */
	{
		u8 cv[8];
		ret = read_reg16(client, REG_CELLV, cv, 8);
		if (ret == 0) {
			data->cell_voltage[0] = get_unaligned_le16(&cv[0]);
			data->cell_voltage[1] = get_unaligned_le16(&cv[2]);
			data->cell_voltage[2] = get_unaligned_le16(&cv[4]);
			data->cell_voltage[3] = get_unaligned_le16(&cv[6]);
		}
	}

out:
	mutex_unlock(&data->lock);
	power_supply_changed(data->psy);

	/* Re-schedule in 2 seconds */
	schedule_delayed_work(&data->work, msecs_to_jiffies(2000));
}

/* ------------------------------------------------------------------ */
/* power_supply get_property callback                                 */
/* ------------------------------------------------------------------ */

static int ups_hat_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct ups_hat_data *data = power_supply_get_drvdata(psy);

	mutex_lock(&data->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = data->status;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = data->capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = data->voltage_now;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = data->current_now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		val->intval = data->charge_now;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW:
		val->intval = data->time_to_empty;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		val->intval = data->time_to_full;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 6300000; /* 2× 3150mV -> µV, approximate */
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = 16800000; /* 4× 4200mV -> µV, approximate */
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "UPS HAT";
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "UPS HAT E";
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	default:
		mutex_unlock(&data->lock);
		return -EINVAL;
	}

	mutex_unlock(&data->lock);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Custom sysfs device attributes (cell voltages, VBUS)               */
/* ------------------------------------------------------------------ */

static ssize_t cell_voltage_1_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->cell_voltage[0]);
}
static DEVICE_ATTR(cell_voltage_1, 0444, cell_voltage_1_show, NULL);

static ssize_t cell_voltage_2_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->cell_voltage[1]);
}
static DEVICE_ATTR(cell_voltage_2, 0444, cell_voltage_2_show, NULL);

static ssize_t cell_voltage_3_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->cell_voltage[2]);
}
static DEVICE_ATTR(cell_voltage_3, 0444, cell_voltage_3_show, NULL);

static ssize_t cell_voltage_4_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->cell_voltage[3]);
}
static DEVICE_ATTR(cell_voltage_4, 0444, cell_voltage_4_show, NULL);

static ssize_t vbus_voltage_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->vbus_voltage);
}
static DEVICE_ATTR(vbus_voltage, 0444, vbus_voltage_show, NULL);

static ssize_t vbus_current_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->vbus_current);
}
static DEVICE_ATTR(vbus_current, 0444, vbus_current_show, NULL);

static ssize_t vbus_power_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = container_of(dev, struct power_supply, dev);
	struct ups_hat_data *data = power_supply_get_drvdata(psy);
	return sysfs_emit(buf, "%d\n", data->vbus_power);
}
static DEVICE_ATTR(vbus_power, 0444, vbus_power_show, NULL);

static struct attribute *ups_hat_custom_attrs[] = {
	&dev_attr_cell_voltage_1.attr,
	&dev_attr_cell_voltage_2.attr,
	&dev_attr_cell_voltage_3.attr,
	&dev_attr_cell_voltage_4.attr,
	&dev_attr_vbus_voltage.attr,
	&dev_attr_vbus_current.attr,
	&dev_attr_vbus_power.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ups_hat_custom);

/* ------------------------------------------------------------------ */
/* Power supply descriptor                                            */
/* ------------------------------------------------------------------ */

static const struct power_supply_desc ups_hat_psy_desc = {
	.name           = "ups_battery",
	.type           = POWER_SUPPLY_TYPE_BATTERY,
	.properties     = ups_hat_battery_props,
	.num_properties = ARRAY_SIZE(ups_hat_battery_props),
	.get_property   = ups_hat_get_property,
};

/* ------------------------------------------------------------------ */
/* I2C driver probe / remove                                          */
/* ------------------------------------------------------------------ */

static int ups_hat_probe(struct i2c_client *client)
{
	struct ups_hat_data *data;
	struct power_supply_config psy_cfg = {};
	int ret;

	/* Verify the device responds */
	ret = i2c_smbus_read_byte_data(client, REG_STATUS);
	if (ret < 0) {
		dev_err(&client->dev, "Device not responding at 0x%02x: %d\n",
			client->addr, ret);
		return -ENODEV;
	}

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	mutex_init(&data->lock);
	INIT_DELAYED_WORK(&data->work, ups_hat_refresh);

	i2c_set_clientdata(client, data);

	psy_cfg.drv_data = data;
	psy_cfg.attr_grp = ups_hat_custom_groups;

	data->psy = devm_power_supply_register(&client->dev, &ups_hat_psy_desc, &psy_cfg);
	if (IS_ERR(data->psy)) {
		ret = PTR_ERR(data->psy);
		dev_err(&client->dev, "Failed to register power_supply: %d\n", ret);
		mutex_destroy(&data->lock);
		return ret;
	}

	/* Kick off the periodic refresh */
	schedule_delayed_work(&data->work, msecs_to_jiffies(2000));

	dev_info(&client->dev, "UPS HAT E battery driver registered at 0x%02x\n",
		 client->addr);
	return 0;
}

static void ups_hat_remove(struct i2c_client *client)
{
	struct ups_hat_data *data = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&data->work);
	mutex_destroy(&data->lock);

	dev_info(&client->dev, "UPS HAT E battery driver removed\n");
}

/* ------------------------------------------------------------------ */
/* Device tree match table                                            */
/* ------------------------------------------------------------------ */

static const struct of_device_id ups_hat_of_match[] = {
	{ .compatible = "ups-hat,battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, ups_hat_of_match);

static const struct i2c_device_id ups_hat_id[] = {
	{ "ups-hat,battery", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ups_hat_id);

static struct i2c_driver ups_hat_driver = {
	.driver = {
		.name           = DRIVER_NAME,
		.of_match_table = ups_hat_of_match,
	},
	.probe    = ups_hat_probe,
	.remove   = ups_hat_remove,
	.id_table = ups_hat_id,
};

module_i2c_driver(ups_hat_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("UPS HAT E Project");
MODULE_DESCRIPTION("UPS HAT E Battery Power Supply Driver");
MODULE_VERSION("1.0");
