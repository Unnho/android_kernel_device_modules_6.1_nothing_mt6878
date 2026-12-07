// SPDX-License-Identifier: GPL-2.0
/* User input-power ceiling, independent of source, health and thermal votes. */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

#include "mtk_charger.h"
#include "mtk_charge_power.h"

static u32 power_limit_mw;
static int transition_error;

u32 mtk_charge_power_limit_mw(void)
{
	return READ_ONCE(power_limit_mw);
}
EXPORT_SYMBOL_GPL(mtk_charge_power_limit_mw);

u32 mtk_charge_power_clamp_current(u32 current_ua, int voltage_mv)
{
	u32 limit_mw = mtk_charge_power_limit_mw();
	u32 limit_ua;

	if (!limit_mw)
		return current_ua;
	/* Until VBUS is readable, budget against the charger's maximum 12 V. */
	if (voltage_mv < 4000 || voltage_mv > 21000)
		voltage_mv = 12000;
	/* Reserve 5% for adapter regulation/ADC error; round MT6375 steps down. */
	voltage_mv += voltage_mv / 20;
	limit_ua = div_u64((u64)limit_mw * 1000000, voltage_mv);
	limit_ua -= limit_ua % 25000;
	return min(current_ua, limit_ua);
}
EXPORT_SYMBOL_GPL(mtk_charge_power_clamp_current);

static ssize_t charge_power_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", mtk_charge_power_limit_mw());
}

static ssize_t charge_power_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct mtk_charger *info = dev_get_drvdata(dev);
	u32 value;
	int i, ret, error = 0;

	if (kstrtou32(buf, 10, &value) ||
	    (value && (value < 5000 || value > 33000 || value % 1000)))
		return -EINVAL;
	mutex_lock(&info->charger_lock);
	if (value == power_limit_mw && !transition_error)
		goto out;
	WRITE_ONCE(power_limit_mw, value);
	/* Restart negotiation so a running algorithm cannot retain the previous
	 * budget. Fixed PD and PE5/PPS enforce the new ceiling on their own path.
	 */
	if (info->charge_bypass_ready) {
		for (i = 0; i < MAX_ALG_NO; i++) {
			if (!info->alg[i])
				continue;
			ret = chg_alg_stop_algo(info->alg[i]);
			if (ret < 0 && !error)
				error = ret;
		}
	}
	transition_error = error;
out:
	mutex_unlock(&info->charger_lock);
	_wake_up_charger(info);
	return error ?: count;
}
static DEVICE_ATTR_RW(charge_power_limit);

static ssize_t charge_power_status_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct mtk_charger *info = dev_get_drvdata(dev);
	u32 input_ua = 0;
	int ret = -EAGAIN, voltage_mv = 0, error;
	ssize_t count;

	mutex_lock(&info->charger_lock);
	if (info->charge_bypass_ready && info->chg1_dev) {
		ret = charger_dev_get_input_current(info->chg1_dev, &input_ua);
		voltage_mv = get_vbus(info);
	}
	error = transition_error ?: ret;
	count = sysfs_emit(buf,
		"version=1 limit_mw=%u ready=%u vbus_mv=%d input_ua=%u error=%d\n",
		power_limit_mw, info->charge_bypass_ready, voltage_mv,
		input_ua, error);
	mutex_unlock(&info->charger_lock);
	return count;
}
static DEVICE_ATTR_RO(charge_power_status);

static struct attribute *charge_power_attrs[] = {
	&dev_attr_charge_power_limit.attr,
	&dev_attr_charge_power_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(charge_power);

int mtk_charge_power_init(struct mtk_charger *info)
{
	return devm_device_add_groups(&info->pdev->dev, charge_power_groups);
}
