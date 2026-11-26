/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include "main.h"
#include "power.h"
#include "power_monitor.h"

#define INA226_NODE DT_NODELABEL(ina226)
#define PROP(name) DT_PROP(INA226_NODE, name)
#define SAMPLE_TIME_US (PROP(avg_count) * (PROP(vbus_conversion_time_us) + \
					  PROP(vshunt_conversion_time_us)))

static const struct device *const monitor = DEVICE_DT_GET(INA226_NODE);
static K_MUTEX_DEFINE(monitor_lock);

/* INA226 calibration register = 0.00512 / (current LSB in A * shunt in ohms). */
static const struct sensor_value calibration = {
	.val1 = DIV_ROUND_CLOSEST(5120000000ULL,
			(uint64_t)PROP(current_lsb_microamps) * PROP(rshunt_micro_ohms)),
};
static const struct sensor_value configuration = {
	.val1 = (DT_ENUM_IDX(INA226_NODE, avg_count) << 9) |
		(DT_ENUM_IDX(INA226_NODE, vbus_conversion_time_us) << 6) |
		(DT_ENUM_IDX(INA226_NODE, vshunt_conversion_time_us) << 3) |
		DT_ENUM_IDX(INA226_NODE, operating_mode),
};

static int prepare_monitor(void)
{
	struct sensor_value value;
	int state = host_power_state();
	int ret;

	if (state <= 0)
		return state < 0 ? state : -EHOSTDOWN;

	if (!device_is_ready(monitor)) {
		ret = device_init(monitor);
		if (ret < 0)
			return ret;
	} else {
		/* A host power cycle clears the chip's calibration while the BMC
		 * and its Zephyr device stay initialized.
		 */
		ret = sensor_attr_get(monitor, SENSOR_CHAN_ALL, SENSOR_ATTR_CALIBRATION, &value);
		if (ret < 0 || value.val1 == calibration.val1)
			return ret;

		ret = sensor_attr_set(monitor, SENSOR_CHAN_ALL, SENSOR_ATTR_CONFIGURATION,
				      &configuration);
		if (ret < 0)
			return ret;

		ret = sensor_attr_set(monitor, SENSOR_CHAN_ALL, SENSOR_ATTR_CALIBRATION,
				      &calibration);
		if (ret < 0)
			return ret;
	}

	/* Let the first conversion with the programmed calibration finish. */
	k_usleep(SAMPLE_TIME_US);
	return 0;
}

int power_monitor_read(struct power_reading *reading)
{
	struct sensor_value voltage, current, power;
	int ret;

	k_mutex_lock(&monitor_lock, K_FOREVER);
	ret = prepare_monitor();
	if (ret < 0)
		goto out;

	ret = sensor_sample_fetch(monitor);
	if (ret < 0)
		goto out;

	ret = sensor_channel_get(monitor, SENSOR_CHAN_VOLTAGE, &voltage);
	if (ret < 0)
		goto out;
	ret = sensor_channel_get(monitor, SENSOR_CHAN_CURRENT, &current);
	if (ret < 0)
		goto out;
	ret = sensor_channel_get(monitor, SENSOR_CHAN_POWER, &power);
	if (ret < 0)
		goto out;

	reading->voltage_mv = sensor_value_to_milli(&voltage);
	reading->current_ma = sensor_value_to_milli(&current);
	reading->power_mw = sensor_value_to_milli(&power);
out:
	k_mutex_unlock(&monitor_lock);
	return ret;
}

static int cmd_power_info(const struct shell *sh, size_t argc, char **argv)
{
	struct power_reading reading;
	int ret;

	if (!is_boot_finished())
		return -EAGAIN;

	ret = power_monitor_read(&reading);
	if (ret == -EHOSTDOWN)
		shell_error(sh, "12 V rail monitor unavailable while host power is off");
	else if (ret < 0)
		shell_error(sh, "Could not read 12 V rail monitor (%d)", ret);
	else
		shell_print(sh, "12 V rail: %d mV, %d mA, %d mW",
			    reading.voltage_mv, reading.current_ma, reading.power_mw);
	return ret;
}

SHELL_CMD_ARG_REGISTER(power_info, NULL, "Show 12 V rail voltage, current and power.",
		       cmd_power_info, 1, 0);
