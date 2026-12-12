// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  aorus-laptop.c - AORUS laptop WMI driver
 *
 *  Copyright (C) 2023 Albert Tang
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <acpi/battery.h>
#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/version.h>
#include <linux/wmi.h>
#include <linux/string.h>

#define GIGABYTE_LAPTOP_VERSION "0.01"
#define GIGABYTE_LAPTOP_FILE  KBUILD_MODNAME

MODULE_AUTHOR("Albert Tang");
MODULE_DESCRIPTION("Gigabyte laptop WMI driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(GIGABYTE_LAPTOP_VERSION);

/* _SB_.PCI0.AMW0._WDG */
#define WMI_EVENT "ABBC0F72-8EA1-11D1-00A0-C90629100000" // Hopefully, it's used for hotkeys
#define WMI_METHOD_WMBC "ABBC0F6F-8EA1-11D1-00A0-C90629100000" // Seems to only return values
#define WMI_METHOD_WMBD "ABBC0F75-8EA1-11D1-00A0-C90629100000" // Will probably do most of the work.

/* WMI method arguments */
// Not supported by Aero 14 W
#define GPU_QBOOST       0x51
#define FAN_SILENT_MODE  0x57
#define POWER_ON_TIME    0x63
#define CHARGING_MODE    0x64
#define CHARGING_LIMIT   0x65
// Supported by Aero 14 W
#define FAN_PWM          0x50
#define FAN_CUSTOM_MODE  0x67
#define FAN_INDEX_VALUE  0x68
#define FAN_FIXED_MODE   0x6A
#define FAN_CUSTOM_SPEED 0x6B
#define BATT_CYCLE2      0x6D
#define BATT_CYCLE       0x6E
#define FAN_AUTO_MODE    0x70
#define FAN_GAMING_MODE  0x71
#define USB_SLEEP        0x7A
#define USB_HIBERNATE    0x7B
#define WIFI_TOGGLE      0xC2
#define TOUCHPAD_ENABLED 0xCA
#define TEMP_CPU         0xE1
#define TEMP_GPU         0xE2
#define FAN_CPU_RPM      0xE4
#define FAN_GPU_RPM      0xE5
#define FAN_THREE_RPM    0xE8 // 2023 AORUS 17
#define FAN_FOUR_RPM     0xE9 // 2023 AORUS 17X
#define LIGHT_SENSOR     0xF7 // WARNING: Behavior changes in VE models
#define FAN_SILENT_OLD   0xFA // Older Aero and P-series models
#define LIGHT_SENSOR_NEW 0xFC // Added in VE models, returns as buffer

// Adding support (WIP)
#define CPU_FAN_DUTY     0x46 // Aero 15 VB
#define GPU_FAN_DUTY     0x47 // Aero 15 VB

// Fan curves
#define FAN_CURVE_POINTS 15

struct fan_curve_data {
	u8 temperature[FAN_CURVE_POINTS];
	u8 speed[FAN_CURVE_POINTS];
};

struct gigabyte_laptop_wmi {
	struct platform_device *pdev;
	struct device *hwmon_dev;
	struct fan_curve_data fan_curve;

	int fan_mode;
	int fan_custom_speed;
	int charge_mode;
	int charge_limit;
	bool has_charge_readback;
	bool charge_state_unknown;
	int gpu_boost;
	int fan_curve_index;

	u8 fan_silent_method;
	u8 debug_method;
	u8 dual_fan_speed_enabled;
	u8 light_sensor_method;
	u8 has_dgpu_ejector;
	u8 has_three_fans;
	u8 has_four_fans;
	u8 is_aorus_17x_vf;
};

enum fan_ctrl {
	AORUS_FAN_CTRL_AUTO = 1,
	AORUS_FAN_CTRL_MANUAL = 2
};

static struct platform_device *platform_device;

static u8 fan_modes[] = {
	0,
	FAN_SILENT_MODE,
	FAN_GAMING_MODE,
	FAN_CUSTOM_MODE,
	FAN_AUTO_MODE,
	FAN_FIXED_MODE
};

/* WMI methods ********************************************/

/* WMBC method (checks value in EC) */
static int gigabyte_laptop_get_devstate2(u32 method_id, u32 arg2, void *result)
{
	union acpi_object *obj;
	acpi_status status;
	struct acpi_buffer buffer = { ACPI_ALLOCATE_BUFFER, NULL };
	struct acpi_buffer input = { sizeof(arg2), &arg2 };

	status = wmi_evaluate_method(WMI_METHOD_WMBC, 0, method_id, &input, &buffer);
	if (ACPI_FAILURE(status))
		return -1;

	obj = buffer.pointer;
	if (obj && obj->type == ACPI_TYPE_INTEGER)
		*(int *)result = obj->integer.value;
	// TODO: Fix copying data to pointer
	else if (obj && obj->type == ACPI_TYPE_BUFFER) {
		if (obj->buffer.length == 0) {
			kfree(obj);
			return -ENODATA;
		}
		/*pr_info("This works\n");
		pr_info("ACPI buffer length: %u\n", obj->buffer.length);
		pr_info("ACPI buffer contents: \n");

		for (int i = 0; i < obj->buffer.length; i++) {
			pr_info("%02x \n", obj->buffer.pointer[i]);
		}*/
		memcpy(result, obj->buffer.pointer, obj->buffer.length);
	}
	else {
		kfree(obj);
		return -EINVAL;
	}
	kfree(obj);
	return 0;
}

static int gigabyte_laptop_get_devstate(u32 method_id, void *result) {
	return gigabyte_laptop_get_devstate2(method_id, 0, result);
}

/* WMBD method (sets value in EC) */
static int gigabyte_laptop_set_devstate(u32 method_id, u32 arg2, int *result)
{
	union acpi_object *obj;
	acpi_status status;
	struct acpi_buffer buffer = { ACPI_ALLOCATE_BUFFER, NULL };
	struct acpi_buffer input = { sizeof(arg2), &arg2 };

	status = wmi_evaluate_method(WMI_METHOD_WMBD, 0, method_id, &input, &buffer);
	if (ACPI_FAILURE(status))
		return -1;

	obj = buffer.pointer;
	if (obj && obj->type == ACPI_TYPE_INTEGER)
		*result = obj->integer.value;
	else {
		kfree(obj);
		return -EINVAL;
	}
	kfree(obj);
	return 0;
}

/* hwmon **************************************************/

/*
 * Helper method. Reverses byte order of fan RPM.
 * This is needed, since the embedded controller stores the value in big-endian
 * while x86 is little-endian.
 */
static u16 convert_fan_rpm(int val)
{
	u16 fan_rpm = val;
	return rol16(fan_rpm, 8);
}

static umode_t gigabyte_laptop_hwmon_is_visible(const void *data, enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	struct gigabyte_laptop_wmi *gigabyte = platform_get_drvdata(platform_device);
	switch (type) {
		case hwmon_temp:
			switch (attr) {
				case hwmon_temp_input:
					return 0444;
				default:
					break;
			}
			break;
		case hwmon_fan:
			switch (attr) {
				case hwmon_fan_input:
					switch (channel) {
						case 2:
							if (gigabyte->has_three_fans || gigabyte->has_four_fans)
								return 0444;
							else
								return 0;
						case 3:
							if (gigabyte->has_four_fans)
								return 0444;
							else
								return 0;
						default:
							return 0444;
					}
				default:
					break;
			}
			break;
		case hwmon_pwm:
			switch (attr) {
				case hwmon_pwm_input:
					return 0444;
				case hwmon_pwm_enable:
					return 0444;
				default:
					break;
			}
		default:
			break;
	}
	return 0;
}

static int gigabyte_laptop_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
					u32 attr, int channel, long *val)
{
	int ret, output;
	u8 result;
	u8 fan_channels[] = { FAN_CPU_RPM, FAN_GPU_RPM, FAN_THREE_RPM, FAN_FOUR_RPM };
	u8 fan_pwm_channels[] = { FAN_PWM, GPU_FAN_DUTY };

	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	switch (type) {
		case hwmon_temp:
			switch (channel) {
				case 0:
					ret = gigabyte_laptop_get_devstate(TEMP_CPU, &output);
					if (ret)
						break;
					*val = output * 1000;
					break;
				case 1:
					ret = gigabyte_laptop_get_devstate(TEMP_GPU, &output);
					if (ret)
						break;
					*val = output * 1000;
					break;
				case 2:
					// Motherboard temp cannot be read through WMI
					ret = ec_read(0x62, &result);
					if (ret)
						break;
					*val = result * 1000;
					break;
				default:
					*val = 0;
					break;
			}
			break;
		case hwmon_fan:
			ret = gigabyte_laptop_get_devstate(fan_channels[channel], &output);
			if (ret)
				break;
			// Gigabyte Gaming laptops store fan RPM in little-endian
			if (!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY),"GIGABYTE GAMING") ||
				!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY),"GIGABYTE AERO"))
				*val = output;
			else
				*val = convert_fan_rpm(output);
			break;
		case hwmon_pwm:
			switch (attr) {
				case hwmon_pwm_input:
					if (channel == 1 && gigabyte->is_aorus_17x_vf) {
						ret = ec_read(0xB4, &result);
						if (ret)
							break;
						*val = result;
					} else {
						ret = gigabyte_laptop_get_devstate(fan_pwm_channels[channel], &output);
						if (ret)
							break;
						*val = output;
					}
					break;
				case hwmon_pwm_enable:
					if (gigabyte->fan_mode < 3) // normal, gaming, silent
						*val = AORUS_FAN_CTRL_AUTO;
					else // custom mode
						*val = AORUS_FAN_CTRL_MANUAL;
					break;
				default:
					break;
			}
		default:
			break;
	}
	return 0;
}

static const struct hwmon_channel_info *gigabyte_laptop_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
				HWMON_T_INPUT,
				HWMON_T_INPUT,
				HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(fan,
				HWMON_F_INPUT,
				HWMON_F_INPUT,
				HWMON_F_INPUT,
				HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,
				HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
				HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_ops gigabyte_laptop_hwmon_ops = {
	.read = gigabyte_laptop_hwmon_read,
	.is_visible = gigabyte_laptop_hwmon_is_visible,
};

static const struct hwmon_chip_info gigabyte_laptop_chip_info = {
	.ops = &gigabyte_laptop_hwmon_ops,
	.info = gigabyte_laptop_hwmon_info,
};

/* sysfs **************************************************/

/*
 * Fan mode.
 * 0 = normal fan mode
 * 1 = silent fan mode
 * 2 = gaming fan mode
 * 3 = custom fan mode
 * 4 = auto-maximum mode (requires custom mode)
 * 5 = fixed speed mode (requires custom mode)
 */
static int disable_custom_fan_mode(int mode)
{
	int ret, result;

	if (mode == 5) {
		ret = gigabyte_laptop_set_devstate(FAN_FIXED_MODE, 0, &result);
		if (ret)
			return ret;
	} else if (mode == 4) {
		// Auto-maximum mode can only be turned off through gaming or silent mode
		ret = gigabyte_laptop_set_devstate(FAN_GAMING_MODE, 0, &result);
		if (ret)
			return ret;
	}

	ret = gigabyte_laptop_set_devstate(FAN_CUSTOM_MODE, 0, &result);
	if (ret)
		return ret;

	return 0;
}

static int set_fan_mode(struct gigabyte_laptop_wmi *gigabyte, u32 fan_mode)
{
	int ret, result;

	if (fan_mode == FAN_FIXED_MODE || fan_mode == FAN_AUTO_MODE) {
		if (gigabyte->fan_mode < 3) { // If custom mode is off, enable it
			if (gigabyte->fan_mode > 0) {
				ret = gigabyte_laptop_set_devstate(fan_modes[gigabyte->fan_mode], 0, &result);
				if (ret)
					return ret;
			}

			ret = gigabyte_laptop_set_devstate(FAN_CUSTOM_MODE, 1, &result);
			if (ret)
				return ret;
		}

		if (gigabyte->fan_mode > 3) { // Fixed or auto mode active
			if (gigabyte->fan_mode == 4) {
				// Auto-maximum mode can only be turned off through gaming or silent mode
				ret = gigabyte_laptop_set_devstate(FAN_GAMING_MODE, 0, &result);
				if (ret)
					return ret;
			} else {
				ret = gigabyte_laptop_set_devstate(fan_modes[gigabyte->fan_mode], 0, &result);
				if (ret)
					return ret;
			}
		}

		if (fan_mode == FAN_AUTO_MODE) {
			ret = gigabyte_laptop_set_devstate(fan_mode, gigabyte->fan_custom_speed, &result);
			if (ret)
				return ret;
		} else {
			ret = gigabyte_laptop_set_devstate(fan_mode, 1, &result);
			if (ret)
				return ret;
		}
	} else if (fan_mode == FAN_CUSTOM_MODE) {
		if (gigabyte->fan_mode > 3) {
			if (gigabyte->fan_mode == 4) {
				// Auto-maximum mode can only be turned off through gaming or silent mode
				ret = gigabyte_laptop_set_devstate(FAN_GAMING_MODE, 0, &result);
				if (ret)
					return ret;
			} else {
				ret = gigabyte_laptop_set_devstate(fan_modes[gigabyte->fan_mode], 0, &result);
				if (ret)
					return ret;
			}
			// No need to set custom mode, it's already enabled
			return 0;
		} else if (gigabyte->fan_mode > 0) {
			ret = gigabyte_laptop_set_devstate(fan_modes[gigabyte->fan_mode], 0, &result);
			if (ret)
				return ret;
		}

		ret = gigabyte_laptop_set_devstate(FAN_CUSTOM_MODE, 1, &result);
		if (ret)
			return ret;
	} else {
		if (gigabyte->fan_mode >= 3) { // Disable custom mode first. Will revert to normal mode.
			ret = disable_custom_fan_mode(gigabyte->fan_mode);
			if (ret)
				return ret;
		} else if (gigabyte->fan_mode > 0) {
				ret = gigabyte_laptop_set_devstate(fan_modes[gigabyte->fan_mode], 0, &result);
				if (ret)
					return ret;
		}

		if (fan_mode != 0) {
			ret = gigabyte_laptop_set_devstate(fan_mode, 1, &result);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static ssize_t fan_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gigabyte->fan_mode);
}

static ssize_t fan_mode_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;
	unsigned int fan_mode = 0;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtouint(buf, 0, &fan_mode);
	if (ret) {
		pr_err("kstrtouint failed\n");
		return count;
	}

	gigabyte = dev_get_drvdata(dev);

	if (gigabyte->fan_mode == fan_mode) {
		pr_warn("Already set to that fan mode\n");
		return count;
	}

	if (fan_mode > 5) {
		pr_err("Invalid fan mode\n");
		return -EINVAL;
	} else {
		ret = set_fan_mode(gigabyte, fan_modes[fan_mode]);
		if (ret)
			return ret;
	}

	gigabyte->fan_mode = fan_mode;
	return count;
}

static ssize_t fan_custom_speed_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gigabyte->fan_custom_speed);
}

static ssize_t fan_custom_speed_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret, output;
	unsigned int speed;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtouint(buf, 0, &speed);
	if (ret)
		return ret;

	// Max fan speed is 229, anything higher is 0 to the controller.
	if (speed > 229) {
		pr_err("Invalid fan speed\n");
		return -EINVAL;
	}

	ret = gigabyte_laptop_set_devstate(FAN_CUSTOM_SPEED, speed, &output);
	if (ret)
		return ret;

	gigabyte = dev_get_drvdata(dev);
	// On some models, FAN_CUSTOM_SPEED will only set CPU fan speed.
	if (gigabyte->dual_fan_speed_enabled && !gigabyte->is_aorus_17x_vf) {
		ret = gigabyte_laptop_set_devstate(GPU_FAN_DUTY, speed, &output);
		if (ret)
			return ret;
	}
	gigabyte->fan_custom_speed = speed;
	return count;
}

static ssize_t fan_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret, output;

	ret = gigabyte_laptop_get_devstate(FAN_PWM, &output);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%d\n", output);
}

#define MIN_CHARGE_LIMIT 60

/* The native controls and the ACPI battery share the same EC fields. */
static DEFINE_MUTEX(charge_lock);
static struct power_supply *charge_battery;

/* Both XE4 charging methods return the field as an ACPI integer. */
static int xe4_charge_field(const char *guid, u32 method, u32 value)
{
	struct acpi_buffer input = { sizeof(value), &value };
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *obj;
	int ret = -EIO;

	if (ACPI_FAILURE(wmi_evaluate_method(guid, 0, method, &input, &output)))
		return -EIO;
	obj = output.pointer;
	if (obj && obj->type == ACPI_TYPE_INTEGER && obj->integer.value <= INT_MAX)
		ret = obj->integer.value;
	kfree(obj);
	return ret;
}

static int read_charge_state(struct gigabyte_laptop_wmi *laptop, bool probing)
{
	int mode = xe4_charge_field(WMI_METHOD_WMBC, CHARGING_MODE, 0);
	int limit = xe4_charge_field(WMI_METHOD_WMBC, CHARGING_LIMIT, 0);
	bool valid = (mode == 0 || mode == BIT(2)) && limit >= MIN_CHARGE_LIMIT && limit <= 100;

	laptop->charge_state_unknown = true;
	if (mode < 0 || limit < 0)
		return -EIO;
	if (probing)
		laptop->has_charge_readback = valid;
	else if (!valid)
		return -EIO;
	laptop->charge_mode = mode >> 2;
	laptop->charge_limit = limit;
	laptop->charge_state_unknown = false;
	return 0;
}

static int probe_charge_controls(struct gigabyte_laptop_wmi *laptop)
{
	int mode, ret;

	if (dmi_match(DMI_PRODUCT_NAME, "AERO 16 XE4"))
		return read_charge_state(laptop, true);

	ret = gigabyte_laptop_get_devstate(CHARGING_MODE, &mode);
	if (ret)
		return ret;
	laptop->charge_mode = mode >> 2;
	return gigabyte_laptop_get_devstate(CHARGING_LIMIT, &laptop->charge_limit);
}

static int charge_sync(struct gigabyte_laptop_wmi *laptop)
{
	return laptop->charge_state_unknown ? read_charge_state(laptop, false) : 0;
}

/* Caller holds charge_lock. The EC stores Custom mode in bit 2. */
static int charge_write(struct gigabyte_laptop_wmi *laptop, u32 method, int value)
{
	bool mode = method == CHARGING_MODE;
	int raw = mode ? value << 2 : value;
	int *field = mode ? &laptop->charge_mode : &laptop->charge_limit;
	int ret, output;

	if (charge_sync(laptop))
		return -EIO;
	if (!laptop->has_charge_readback) {
		ret = gigabyte_laptop_set_devstate(method, raw, &output);
		if (!ret)
			*field = value;
		return ret;
	}

	output = xe4_charge_field(WMI_METHOD_WMBD, method, raw);
	ret = output == raw ? 0 : -EIO;
	if (ret) {
		/* A failed write may still have changed the EC. */
		read_charge_state(laptop, false);
	} else {
		if (*field == value)
			return 0;
		*field = value;
	}
	if (IS_REACHABLE(CONFIG_POWER_SUPPLY) && charge_battery)
		power_supply_changed(charge_battery);
	return ret;
}

static ssize_t charge_show(struct gigabyte_laptop_wmi *laptop, const int *field, char *buf)
{
	ssize_t ret;

	mutex_lock(&charge_lock);
	ret = charge_sync(laptop);
	if (!ret)
		ret = sysfs_emit(buf, "%d\n", *field);
	mutex_unlock(&charge_lock);
	return ret;
}

/*
 * Charge mode.
 * 0 = default mode
 * 1 = custom mode
 */
static ssize_t charge_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return charge_show(gigabyte, &gigabyte->charge_mode, buf);
}

static ssize_t charge_mode_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;
	unsigned int mode;

	ret = kstrtouint(buf, 0, &mode);
	if (ret)
		return ret;

	if (mode > 1) {
		pr_err("Invalid charge mode\n");
		return -EINVAL;
	}

	mutex_lock(&charge_lock);
	ret = charge_write(dev_get_drvdata(dev), CHARGING_MODE, mode);
	mutex_unlock(&charge_lock);
	return ret ? ret : count;
}

/*
 * Maximum charge limit. Only works if custom charge mode is enabled.
 * Can be set between 60 and 100 percent.
 */
static ssize_t charge_limit_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return charge_show(gigabyte, &gigabyte->charge_limit, buf);
}

static ssize_t charge_limit_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;
	unsigned int limit;

	ret = kstrtouint(buf, 0, &limit);
	if (ret)
		return ret;

	if (limit > 100 || limit < MIN_CHARGE_LIMIT) {
		pr_err("Invalid charge limit\n");
		return -EINVAL;
	}

	mutex_lock(&charge_lock);
	ret = charge_write(dev_get_drvdata(dev), CHARGING_LIMIT, limit);
	mutex_unlock(&charge_lock);
	return ret ? ret : count;
}

/* Linux 6.16 added charge_types to struct power_supply_ext. */
#if IS_REACHABLE(CONFIG_ACPI_BATTERY) && LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
static int charge_get_property(struct power_supply *psy, const struct power_supply_ext *ext,
			       void *data, enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct gigabyte_laptop_wmi *laptop = data;

	guard(mutex)(&charge_lock);
	if (charge_sync(laptop))
		return -EIO;
	if (prop == POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD)
		val->intval = laptop->charge_mode ? laptop->charge_limit : 100;
	else if (prop == POWER_SUPPLY_PROP_CHARGE_TYPES)
		val->intval = laptop->charge_mode ? POWER_SUPPLY_CHARGE_TYPE_CUSTOM :
						    POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	else
		return -EINVAL;
	return 0;
}

static int charge_set_property(struct power_supply *psy, const struct power_supply_ext *ext,
			       void *data, enum power_supply_property prop,
			       const union power_supply_propval *val)
{
	struct gigabyte_laptop_wmi *laptop = data;
	int value = val->intval, previous, ret;

	guard(mutex)(&charge_lock);
	if (psy != charge_battery)
		return -ENODEV;
	if (prop == POWER_SUPPLY_PROP_CHARGE_TYPES) {
		if (value == POWER_SUPPLY_CHARGE_TYPE_STANDARD)
			return charge_write(laptop, CHARGING_MODE, false);
		if (value == POWER_SUPPLY_CHARGE_TYPE_CUSTOM)
			return charge_write(laptop, CHARGING_MODE, true);
		return -EINVAL;
	}
	if (prop != POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD || value < 0 || value > 100)
		return -EINVAL;

	/* Store even 100% so a later Custom selection keeps the requested limit. */
	if (charge_sync(laptop))
		return -EIO;
	previous = laptop->charge_limit;
	ret = charge_write(laptop, CHARGING_LIMIT, max(value, MIN_CHARGE_LIMIT));
	if (ret || laptop->charge_mode)
		return ret;

	ret = charge_write(laptop, CHARGING_MODE, true);
	/* Only roll back when we know Standard is still active. */
	if (ret && !laptop->charge_state_unknown && !laptop->charge_mode &&
	    laptop->charge_limit != previous &&
	    charge_write(laptop, CHARGING_LIMIT, previous))
		dev_warn(&laptop->pdev->dev, "Could not restore stored charge limit\n");
	return ret;
}

static int charge_property_is_writeable(struct power_supply *psy,
					const struct power_supply_ext *ext, void *data,
					enum power_supply_property prop)
{
	return prop == POWER_SUPPLY_PROP_CHARGE_TYPES ||
	       prop == POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD;
}

static const enum power_supply_property charge_properties[] = {
	POWER_SUPPLY_PROP_CHARGE_TYPES,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
};

static const struct power_supply_ext charge_ext = {
	.name = GIGABYTE_LAPTOP_FILE,
	.charge_types = BIT(POWER_SUPPLY_CHARGE_TYPE_STANDARD) |
			BIT(POWER_SUPPLY_CHARGE_TYPE_CUSTOM),
	.properties = charge_properties,
	.num_properties = ARRAY_SIZE(charge_properties),
	.get_property = charge_get_property,
	.set_property = charge_set_property,
	.property_is_writeable = charge_property_is_writeable,
};

static int charge_battery_add(struct power_supply *psy, struct acpi_battery_hook *hook)
{
	struct gigabyte_laptop_wmi *laptop = platform_get_drvdata(platform_device);
	int ret;

	/* WMI cannot address individual packs. A second battery unwinds the hook. */
	scoped_guard(mutex, &charge_lock) {
		if (!laptop || charge_battery)
			return -ENODEV;
		if (read_charge_state(laptop, false))
			return -EIO;
	}

	ret = power_supply_register_extension(psy, &charge_ext, &platform_device->dev, laptop);
	if (!ret) {
		guard(mutex)(&charge_lock);
		charge_battery = psy;
	}
	return ret;
}

static int charge_battery_remove(struct power_supply *psy, struct acpi_battery_hook *hook)
{
	scoped_guard(mutex, &charge_lock) {
		if (charge_battery != psy)
			return 0;
		charge_battery = NULL;
	}
	power_supply_unregister_extension(psy, &charge_ext);
	return 0;
}

static struct acpi_battery_hook charge_hook = {
	.name = "AORUS laptop charging",
	.add_battery = charge_battery_add,
	.remove_battery = charge_battery_remove,
};

static void register_charge_battery(struct gigabyte_laptop_wmi *laptop)
{
	if (laptop->has_charge_readback &&
	    devm_battery_hook_register(&laptop->pdev->dev, &charge_hook))
		dev_warn(&laptop->pdev->dev, "Could not register battery controls\n");
}
#else
static void register_charge_battery(struct gigabyte_laptop_wmi *laptop) {}
#endif

static ssize_t gpu_boost_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gigabyte->gpu_boost);
}

static ssize_t gpu_boost_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret, output;
	unsigned int mode;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtouint(buf, 0, &mode);
	if (ret)
		return ret;

	// TODO: Check for AORUS laptops with 4 modes

	// Disable dGPU ejector mode for now
	gigabyte = dev_get_drvdata(dev);
	if (gigabyte->has_dgpu_ejector) {
		if (mode >= 3) {
			pr_err("dGPU ejecting disabled for now\n");
			return -EINVAL;
		}
	}

	if (mode > 3) {
		pr_err("Invalid boost mode\n");
		return -EINVAL;
	}

	ret = gigabyte_laptop_set_devstate(GPU_QBOOST, mode, &output);
	if (ret)
		return ret;

	gigabyte->gpu_boost = mode;
	return count;
}

static ssize_t fan_curve_index_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gigabyte->fan_curve_index);
}

static ssize_t fan_curve_index_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;
	unsigned int index;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtouint(buf, 0, &index);
	if (ret)
		return ret;

	if (index >= FAN_CURVE_POINTS) {
		pr_err("Invalid fan curve index\n");
		return -EINVAL;
	}

	gigabyte = dev_get_drvdata(dev);
	gigabyte->fan_curve_index = index;
	return count;
}

static ssize_t fan_curve_data_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);
	int index = gigabyte->fan_curve_index;

	return sysfs_emit(buf, "%d %d\n", gigabyte->fan_curve.temperature[index],
		gigabyte->fan_curve.speed[index]);
}

static ssize_t fan_curve_data_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret, output;
	u16 data;
	u32 payload;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtou16(buf, 0, &data);
	if (ret)
		return ret;

	// Check speed before sending payload. Cannot exceed 229.
	if (data >> 8 > 229) {
		pr_err("Invalid fan speed\n");
		return -EINVAL;
	}

	gigabyte = dev_get_drvdata(dev);
	// likely payload: speed, temp, index
	//payload = gigabyte->fan_curve.speed[gigabyte->fan_curve_index] << 16 | gigabyte->fan_curve.temperature[gigabyte->fan_curve_index] << 8 | (u8) gigabyte->fan_curve_index;
	payload = data << 8 | gigabyte->fan_curve_index;

	ret = gigabyte_laptop_set_devstate(FAN_INDEX_VALUE, payload, &output);
	if (ret)
		return ret;

	gigabyte->fan_curve.temperature[gigabyte->fan_curve_index] = data;
	gigabyte->fan_curve.speed[gigabyte->fan_curve_index] = data >> 8;
	return count;
}

static ssize_t battery_cycle_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret, cyc1, cyc2;

	ret = gigabyte_laptop_get_devstate(BATT_CYCLE, &cyc1);
	if (ret)
		return ret;
	ret = gigabyte_laptop_get_devstate(BATT_CYCLE2, &cyc2);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%d\n", max(cyc1, cyc2));
}

static ssize_t light_sensor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret, output_old;
	u8 output[4];
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	if (gigabyte->light_sensor_method == LIGHT_SENSOR_NEW)
		ret = gigabyte_laptop_get_devstate(gigabyte->light_sensor_method, &output);
	else
		ret = gigabyte_laptop_get_devstate(gigabyte->light_sensor_method, &output_old);
	if (ret)
		return ret;
	if (gigabyte->light_sensor_method == LIGHT_SENSOR_NEW)
		return sysfs_emit(buf, "%d %d %d %d\n", output[0], output[1], output[2], output[3]);
	else
		return sysfs_emit(buf, "%d\n", output_old);
}

static ssize_t power_on_time_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret;
	u8 output[5];

	ret = gigabyte_laptop_get_devstate(POWER_ON_TIME, &output);
	if (ret)
		return ret;
	// year, month, day, hour, minute
	return sysfs_emit(buf, "%d %d %d %d %d\n", output[0], output[1], output[2], output[3], output[4]);
}

static ssize_t has_dgpu_ejector_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gigabyte->has_dgpu_ejector);
}

static ssize_t debug_method_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	int ret;
	u8 data;
	struct gigabyte_laptop_wmi *gigabyte;

	ret = kstrtou8(buf, 0, &data);
	if (ret)
		return ret;

	gigabyte = dev_get_drvdata(dev);
	gigabyte->debug_method = data;
	return count;
}

static ssize_t debug_method_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int ret, output;
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	ret = gigabyte_laptop_get_devstate(gigabyte->debug_method, &output);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d, %d\n", gigabyte->debug_method, output);
}

#define TOGGLE_DEVICE(_device, _id) \
static ssize_t _device##_toggle_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	int ret, output; \
	ret = gigabyte_laptop_get_devstate(_id, &output); \
	if (ret) \
		return ret; \
	return sysfs_emit(buf, "%d\n", output); \
} \
static DEVICE_ATTR_RO(_device##_toggle);
TOGGLE_DEVICE(usb_charge_s3, USB_SLEEP);
TOGGLE_DEVICE(usb_charge_s4, USB_HIBERNATE);

static DEVICE_ATTR_RW(fan_mode);
static DEVICE_ATTR_RW(fan_custom_speed);
static DEVICE_ATTR_RO(fan_pwm);
static DEVICE_ATTR_RW(charge_mode);
static DEVICE_ATTR_RW(charge_limit);
static DEVICE_ATTR_RW(gpu_boost);
static DEVICE_ATTR_RW(fan_curve_index);
static DEVICE_ATTR_RW(fan_curve_data);
static DEVICE_ATTR_RO(battery_cycle);
static DEVICE_ATTR_RO(light_sensor);
static DEVICE_ATTR_RO(power_on_time);
static DEVICE_ATTR_RO(has_dgpu_ejector);
static DEVICE_ATTR_RW(debug_method);

static struct attribute *gigabyte_laptop_attributes[] = {
	&dev_attr_fan_mode.attr,
	&dev_attr_fan_custom_speed.attr,
	&dev_attr_fan_pwm.attr,
	&dev_attr_charge_mode.attr,
	&dev_attr_charge_limit.attr,
	&dev_attr_usb_charge_s3_toggle.attr,
	&dev_attr_usb_charge_s4_toggle.attr,
	&dev_attr_gpu_boost.attr,
	&dev_attr_fan_curve_index.attr,
	&dev_attr_fan_curve_data.attr,
	&dev_attr_battery_cycle.attr,
	&dev_attr_light_sensor.attr,
	&dev_attr_power_on_time.attr,
	&dev_attr_has_dgpu_ejector.attr,
	&dev_attr_debug_method.attr,
	NULL
};

static const struct attribute_group gigabyte_laptop_attr_group = {
	//.is_visible = gigabyte_laptop_sysfs_is_visible,
	.attrs = gigabyte_laptop_attributes,
};

#define DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY(name) \
	{ .matches = { \
		DMI_EXACT_MATCH(DMI_BOARD_VENDOR, "GIGABYTE"), \
		DMI_EXACT_MATCH(DMI_PRODUCT_FAMILY, name), \
	}}

#define DMI_EXACT_MATCH_GIGABYTE_LEGACY_DEVICE(name) \
	{ .matches = { \
		DMI_EXACT_MATCH(DMI_BOARD_VENDOR, "GIGABYTE"), \
		DMI_EXACT_MATCH(DMI_PRODUCT_NAME, name), \
	}}

// quirks
#define DMI_MATCH_GIGABYTE_LAPTOP_NAME(name) \
	{ .matches = { \
		DMI_EXACT_MATCH(DMI_BOARD_VENDOR, "GIGABYTE"), \
		DMI_MATCH(DMI_PRODUCT_NAME, name), \
	}}

static const struct dmi_system_id gigabyte_laptop_known_working_platforms[] = {
	DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY("AERO"),
	DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY("AORUS"),
	DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY("GIGABYTE GAMING"),
	DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY("GIGABYTE AERO"), // 16X, why
	// For older Aero models
	DMI_EXACT_MATCH_GIGABYTE_LAPTOP_FAMILY("Intel"),
	DMI_EXACT_MATCH_GIGABYTE_LEGACY_DEVICE("Aero 14"),
	DMI_EXACT_MATCH_GIGABYTE_LEGACY_DEVICE("P64V6"),
	DMI_EXACT_MATCH_GIGABYTE_LEGACY_DEVICE("P64V7"),
	{ }
};

static const struct dmi_system_id gigabyte_laptop_quirks_needed[] = {
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 15"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 16X"), // three fans
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17"),  // three fans
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17X"), // four fans
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS Master 18"), // four fans
	{ }
};

// Final models for AORUS 15/17/17X, only ones with dGPU ejector
static const struct dmi_system_id gigabyte_laptop_dgpu_ejector_needed[] = {
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 15 BKG"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17 BSG"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17 BKG"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17X AZG"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17X AXG"),
	{ }
};

// The AORUS 17X VF models are...special, to say the least.
static const struct dmi_system_id gigabyte_laptop_aorus_vf[] = {
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17X AZF"),
	DMI_MATCH_GIGABYTE_LAPTOP_NAME("AORUS 17X AXF"),
	{ }
};

static int find_str(const char *dmi_name, const char *dmi_sub) {
	char *pos = strstr(dmi_name, dmi_sub);
	if (pos) {
		pr_info("Found %s in %s\n", dmi_sub, dmi_name);
		return 0;
	}
	return -1;
}

static int check_sku(const char *dmi_sku, const char *end) {
	u8 length = strlen(dmi_sku);

	char last_char = dmi_sku[length - 1];
	if (last_char == end[0]) {
		pr_info("Found %s in %s\n", end, dmi_sku);
		return 0;
	}
	return -1;
}

/* Driver init ********************************************/

static int gigabyte_laptop_probe(struct device *dev)
{
	int ret, output;
	u8 result;
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	// Older devices are using a different method ID for silent fan mode.
	// In that case, newer devices won't return anything when using that ID.
	if (!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY),"GIGABYTE GAMING") ||
		!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY),"GIGABYTE AERO") ||
		!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY),"AORUS")) {
		pr_info("Skipping silent fan mode ID check, this only applies to old models\n");
		gigabyte->fan_silent_method = FAN_SILENT_MODE;
		goto obtain_fan_mode;
	}

	ret = gigabyte_laptop_get_devstate(FAN_SILENT_OLD, &output);
	if (output < 0) { // -1 on newer devices
		pr_info("Newer model detected, using new silent fan mode ID\n");
		gigabyte->fan_silent_method = FAN_SILENT_MODE;
	}
	else { // 0 on older devices
		pr_info("Older model detected, using old ID\n");
		gigabyte->fan_silent_method = FAN_SILENT_OLD;
	}

obtain_fan_mode:
	// Set silent fan mode ID.
	fan_modes[1] = gigabyte->fan_silent_method;

	// Get current fan mode.
	ret = gigabyte_laptop_get_devstate(gigabyte->fan_silent_method, &output);
	if (ret)
		return ret;
	else if (output) {
		gigabyte->fan_mode = 1;
		goto obtain_custom_fan_speed;
	}
	ret = gigabyte_laptop_get_devstate(FAN_GAMING_MODE, &output);
	if (ret)
		return ret;
	else if (output) {
		gigabyte->fan_mode = 2;
		goto obtain_custom_fan_speed;
	}
	ret = gigabyte_laptop_get_devstate(FAN_CUSTOM_MODE, &output);
	if (ret)
		return ret;
	else if (output) {
		// Auto-maximum mode can't be read through WMI, so read EC register containing it
		ret = ec_read(0xD, &result);
		if (ret)
			return AE_ERROR;
		output = (result >> 7) & 0x1;
		if (output) {
			gigabyte->fan_mode = 4;
			goto obtain_custom_fan_speed;
		}
		ret = gigabyte_laptop_get_devstate(FAN_FIXED_MODE, &output);
		if (ret)
			return ret;
		else if (output)
			gigabyte->fan_mode = 5;
		else
			gigabyte->fan_mode = 3;
		goto obtain_custom_fan_speed;
	}
	// If all checks return 0, we are most likely in normal fan mode
	gigabyte->fan_mode = 0;

obtain_custom_fan_speed:
	ret = gigabyte_laptop_get_devstate(FAN_CUSTOM_SPEED, &output);
	if (ret)
		return ret;
	else if (output)
		gigabyte->fan_custom_speed = output;

	/*
		Newer models (VB and later) can have their fan speeds changed separately.
		We should check if the model we are using supports this, and if not, we
		will simply fall back to the old way of setting the fan speed.
	*/
	if (dmi_get_bios_year() >= 2020) {
		// Since VA/VB/VC models have 2020 as BIOS year, check SKU
		if (!check_sku(dmi_get_system_info(DMI_PRODUCT_SKU), "B") ||
			!check_sku(dmi_get_system_info(DMI_PRODUCT_SKU), "C")) {
			pr_info("Dual fan speed control required\n");
			gigabyte->dual_fan_speed_enabled = 1;
		}
		else if (dmi_get_bios_year() > 2020) { // VD and later
			pr_info("Dual fan speed control required\n");
			gigabyte->dual_fan_speed_enabled = 1;
		}
	}

	// Get the fan curve. Used by custom mode.
	for (u8 i = 0; i < FAN_CURVE_POINTS; i++) {
		ret = gigabyte_laptop_get_devstate2(FAN_INDEX_VALUE, i, &output);
		if (ret)
			return ret;
		else if (output) {
			gigabyte->fan_curve.temperature[i] = output;
			gigabyte->fan_curve.speed[i] = output >> 8;
		}
	}

	// Test for new light sensor method. Older models don't support it.
	u8 light_sensor_result[4];
	ret = gigabyte_laptop_get_devstate(LIGHT_SENSOR_NEW, &light_sensor_result);
	if (ret)
		return ret;
	if (light_sensor_result[0] == 0xF7) {
		gigabyte->light_sensor_method = LIGHT_SENSOR_NEW;
		pr_info("Using new light sensor method\n");
	}
	else {
		gigabyte->light_sensor_method = LIGHT_SENSOR;
		pr_info("Using old light sensor method\n");
	}

	// AORUS VG, Gaming (2025+) and all Aero X16 models can eject dGPU
	if (!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY), "GIGABYTE AERO") ||
		!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY), "GIGABYTE GAMING")) {
		gigabyte->has_dgpu_ejector = 1;
	}
	else if (!strcmp(dmi_get_system_info(DMI_PRODUCT_FAMILY), "AORUS") &&
		dmi_get_bios_year() >= 2024) {
		// Specifically check if we are on any of the AORUS VG models.
		// This filters out all VF models, as some have BIOS updates released
		// in 2024.
		if (dmi_check_system(gigabyte_laptop_dgpu_ejector_needed)) {
			gigabyte->has_dgpu_ejector = 1;
		}
		// AORUS 16X can eject dGPU
		else if (find_str(dmi_get_system_info(DMI_PRODUCT_NAME), "AORUS 16X") == 0) {
			gigabyte->has_dgpu_ejector = 1;
		}
		// Covers AORUS Elite/Master models
		else if (dmi_get_bios_year() >= 2025) {
			gigabyte->has_dgpu_ejector = 1;
		}
	}

	return 0;
}

static void gigabyte_laptop_hwmon_preinit(struct device *dev)
{
	struct gigabyte_laptop_wmi *gigabyte = dev_get_drvdata(dev);

	// Set these before HWMON is initialized
	if (dmi_check_system(gigabyte_laptop_quirks_needed)) {
		if ((find_str(dmi_get_system_info(DMI_PRODUCT_NAME), "AORUS 17X") == 0 &&
			dmi_get_bios_year() >= 2023) ||
			find_str(dmi_get_system_info(DMI_PRODUCT_NAME), "AORUS Master 18") == 0) {
			gigabyte->has_four_fans = 1;
			if (dmi_check_system(gigabyte_laptop_aorus_vf))
				gigabyte->is_aorus_17x_vf = 1;
		}
		else if (find_str(dmi_get_system_info(DMI_PRODUCT_NAME), "AORUS 16X") == 0 ||
			(find_str(dmi_get_system_info(DMI_PRODUCT_NAME), "AORUS 17") == 0 &&
			dmi_get_bios_year() >= 2023)) {
			gigabyte->has_three_fans = 1;
		}
	}
}

static struct platform_driver platform_driver = {
	.driver = {
		.name = GIGABYTE_LAPTOP_FILE,
		.owner = THIS_MODULE,
	},
};

static void __exit gigabyte_laptop_exit(void)
{
	struct gigabyte_laptop_wmi *gigabyte;

	pr_info("Stopping AORUS WMI kernel driver\n");
	gigabyte = platform_get_drvdata(platform_device);
	hwmon_device_unregister(gigabyte->hwmon_dev);
	sysfs_remove_group(&gigabyte->pdev->dev.kobj, &gigabyte_laptop_attr_group);
	platform_driver_unregister(&platform_driver);
	platform_device_unregister(gigabyte->pdev);
	kfree(gigabyte);
}

static int __init gigabyte_laptop_init(void)
{
	struct gigabyte_laptop_wmi *gigabyte;
	int result;

	if (!wmi_has_guid(WMI_METHOD_WMBC) ||
		!wmi_has_guid(WMI_METHOD_WMBD)) {
		pr_warn("No known WMI GUID found!\n");
		return -ENODEV;
	}

	if (!dmi_check_system(gigabyte_laptop_known_working_platforms)) {
		pr_err("Laptop not supported\n");
		return -ENODEV;
	}

	result = platform_driver_register(&platform_driver);
	if (result) {
		pr_warn("Unable to register platform driver\n");
		return result;
	}

	gigabyte = kzalloc(sizeof(struct gigabyte_laptop_wmi), GFP_KERNEL);
	if (!gigabyte) {
		result = -ENOMEM;
		goto fail_platform_driver;
	}

	platform_device = platform_device_alloc(GIGABYTE_LAPTOP_FILE, -1);
	if (!platform_device) {
		pr_warn("Unable to allocate platform device\n");
		kfree(gigabyte);
		result = -ENOMEM;
		goto fail_platform_driver;
	}

	gigabyte->pdev = platform_device;
	platform_set_drvdata(gigabyte->pdev, gigabyte);

	result = platform_device_add(gigabyte->pdev);
	if (result) {
		pr_warn("Unable to add platform device\n");
		goto fail_platform_device;
	}

	/* Initialize shared state before either interface becomes visible. */
	result = probe_charge_controls(gigabyte);
	if (result)
		goto fail_sysfs;

	result = sysfs_create_group(&gigabyte->pdev->dev.kobj,
					&gigabyte_laptop_attr_group);
	if (result)
		goto fail_sysfs;

	gigabyte_laptop_hwmon_preinit(&gigabyte->pdev->dev);

	gigabyte->hwmon_dev = hwmon_device_register_with_info(&gigabyte->pdev->dev,
			GIGABYTE_LAPTOP_FILE, gigabyte, &gigabyte_laptop_chip_info, NULL);
	if (IS_ERR(gigabyte->hwmon_dev)) {
		result = PTR_ERR(gigabyte->hwmon_dev);
		pr_err("hwmon registration failed with %d\n", result);
		goto fail_hwmon;
	}

	result = gigabyte_laptop_probe(&gigabyte->pdev->dev);
	if (result) {
		pr_err("Probe failed\n");
		goto fail_probe;
	}
	register_charge_battery(gigabyte);
	pr_info("AORUS WMI kernel driver started\n");
	return 0;

fail_probe:
	hwmon_device_unregister(gigabyte->hwmon_dev);
fail_hwmon:
	sysfs_remove_group(&gigabyte->pdev->dev.kobj, &gigabyte_laptop_attr_group);
fail_sysfs:
	platform_device_del(gigabyte->pdev);
fail_platform_device:
	platform_device_put(gigabyte->pdev);
	kfree(gigabyte);
fail_platform_driver:
	platform_driver_unregister(&platform_driver);
	return result;
}

module_init(gigabyte_laptop_init);
module_exit(gigabyte_laptop_exit);
