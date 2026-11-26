/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>

#include "fan.h"
#include "main.h"

LOG_MODULE_REGISTER(wallabmc_fan, CONFIG_LOG_DEFAULT_LEVEL);

static const struct pwm_dt_spec outputs[FAN_COUNT] = {
	PWM_DT_SPEC_GET(DT_NODELABEL(fan0)),
	PWM_DT_SPEC_GET(DT_NODELABEL(fan1)),
};
static atomic_t duty[FAN_COUNT] = { -ENODATA, -ENODATA };
static K_MUTEX_DEFINE(pwm_lock);

int fan_set_duty(int fan, int percent)
{
	int ret;

	if (fan < 0 || fan >= FAN_COUNT || percent < 0 || percent > 100)
		return -EINVAL;

	const struct pwm_dt_spec *pwm = &outputs[fan];

	if (!pwm_is_ready_dt(pwm))
		return -ENODEV;

	/* Shell and network callers share the PWM timer and its cached duty. */
	k_mutex_lock(&pwm_lock, K_FOREVER);
	ret = pwm_set_pulse_dt(pwm, (uint64_t)pwm->period * percent / 100);
	if (!ret)
		atomic_set(&duty[fan], percent);
	k_mutex_unlock(&pwm_lock);
	return ret;
}

int fan_get_duty(int fan)
{
	if (fan < 0 || fan >= FAN_COUNT)
		return -EINVAL;
	return atomic_get(&duty[fan]);
}

#define TACH_POLL_US 1000
#define TACH_MAX_GAP_US 1500
#define TACH_FILTER_US 5
#define TACH_WINDOW_MS 1000
#define TACH_PULSES_PER_REV 2

static const struct gpio_dt_spec inputs[FAN_COUNT] = {
	GPIO_DT_SPEC_GET_OR(DT_NODELABEL(fan0), tach_gpios, {0}),
	GPIO_DT_SPEC_GET_OR(DT_NODELABEL(fan1), tach_gpios, {0}),
};
static struct {
	bool enabled;
	int previous;
	unsigned int pulses;
	uint32_t start;
} tach[FAN_COUNT];
static atomic_t rpm[FAN_COUNT] = { -ENODEV, -ENODEV };

/* The P550's PE6 and PB14 are memory-mapped STM32 inputs. The timer
 * callback reads them directly in interrupt context.
 */
#define ISR_SAFE_TACH(node) COND_CODE_1(DT_NODE_HAS_PROP(node, tach_gpios), \
	(DT_NODE_HAS_COMPAT(DT_GPIO_CTLR(node, tach_gpios), st_stm32_gpio)), (1))
BUILD_ASSERT(ISR_SAFE_TACH(DT_NODELABEL(fan0)) && ISR_SAFE_TACH(DT_NODELABEL(fan1)),
	     "tach sampling requires interrupt-safe STM32 GPIOs");
BUILD_ASSERT(CONFIG_SYS_CLOCK_TICKS_PER_SEC % 1000 == 0,
	     "tach sampling requires an integral tick count per ms");

/* A raw GPIO interrupt also sees spikes from the 25 kHz PWM. Take a
 * majority of three reads spaced 5 us apart, skipping the third when the
 * first two agree. A single narrow spike cannot produce a tach edge.
 */
static int tach_level(const struct gpio_dt_spec *input)
{
	int first = gpio_pin_get_dt(input);

	if (first < 0)
		return first;
	k_busy_wait(TACH_FILTER_US);

	int second = gpio_pin_get_dt(input);

	if (second < 0 || first == second)
		return second;

	k_busy_wait(TACH_FILTER_US);
	return gpio_pin_get_dt(input);
}

static void tach_poll(struct k_timer *timer)
{
	static uint32_t last;
	uint32_t now = k_cycle_get_32();
	uint32_t gap = now - last;
	bool missed = gap > k_us_to_cyc_floor32(TACH_MAX_GAP_US);

	/* Expired kernel timers can catch up back-to-back after a long ISR.
	 * Measure real cycles and discard a window if an edge could be lost.
	 * With a 1.5 ms maximum gap, high and low levels of at least 1.6 ms
	 * are observable (2.5 ms each at 6000 RPM and two pulses per rev).
	 */
	if (gap < k_us_to_cyc_floor32(TACH_POLL_US / 2))
		return;
	last = now;
	for (int i = 0; i < FAN_COUNT; i++) {
		if (!tach[i].enabled)
			continue;

		int level = tach_level(&inputs[i]);
		uint32_t elapsed = k_cyc_to_ms_floor32(now - tach[i].start);

		if (level < 0 || tach[i].previous < 0 || missed) {
			tach[i].pulses = 0;
			tach[i].start = now;
			tach[i].previous = level;
			atomic_set(&rpm[i], level < 0 ? level : -EAGAIN);
			continue;
		}

		if (level && !tach[i].previous)
			tach[i].pulses++;
		tach[i].previous = level;

		if (elapsed >= TACH_WINDOW_MS) {
			unsigned int speed = tach[i].pulses * (60000 / TACH_PULSES_PER_REV);

			atomic_set(&rpm[i], speed / elapsed);
			tach[i].pulses = 0;
			tach[i].start = now;
		}
	}
}

static K_TIMER_DEFINE(tach_timer, tach_poll, NULL);

int fan_get_rpm(int fan)
{
	if (fan < 0 || fan >= FAN_COUNT)
		return -EINVAL;
	return atomic_get(&rpm[fan]);
}

int fan_init(void)
{
	bool poll = false;
	int result = 0;

	for (int i = 0; i < FAN_COUNT; i++) {
		int ret = fan_set_duty(i, CONFIG_APP_FAN_DEFAULT_DUTY_PCT);

		if (ret < 0) {
			LOG_ERR("Fan %d PWM configuration failed (%d)", i, ret);
			result = ret;
		}

		if (!inputs[i].port)
			continue;
		ret = gpio_is_ready_dt(&inputs[i]) ?
			gpio_pin_configure_dt(&inputs[i], GPIO_INPUT) : -ENODEV;
		if (ret < 0) {
			LOG_WRN("Fan %d tachometer unavailable (%d)", i, ret);
			continue;
		}

		tach[i].enabled = true;
		tach[i].previous = -1;
		atomic_set(&rpm[i], -EAGAIN);
		poll = true;
	}
	if (poll)
		k_timer_start(&tach_timer, K_USEC(TACH_POLL_US), K_USEC(TACH_POLL_US));
	return result;
}

static int cmd_fan_get(const struct shell *sh, size_t argc, char **argv)
{
	if (!is_boot_finished())
		return -EAGAIN;

	for (int i = 0; i < FAN_COUNT; i++) {
		int percent = fan_get_duty(i);
		int speed = fan_get_rpm(i);

		if (percent < 0)
			shell_error(sh, "Fan %d PWM unavailable (%d)", i, percent);
		else if (speed < 0)
			shell_print(sh, "Fan %d: %d%% (RPM unavailable)", i, percent);
		else
			shell_print(sh, "Fan %d: %d%% (%d RPM)", i, percent, speed);
	}
	return 0;
}

static int cmd_fan_set(const struct shell *sh, size_t argc, char **argv)
{
	int ret = 0;
	long fan = shell_strtol(argv[1], 10, &ret);
	long percent = shell_strtol(argv[2], 10, &ret);

	if (!is_boot_finished())
		return -EAGAIN;
	if (ret || fan < 0 || fan >= FAN_COUNT || percent < 0 || percent > 100) {
		shell_error(sh, "Usage: fan set <0|1> <0-100>");
		return -EINVAL;
	}

	ret = fan_set_duty(fan, percent);
	if (ret < 0)
		shell_error(sh, "Failed to set fan duty (%d)", ret);
	return ret;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fan_cmds,
	SHELL_CMD_ARG(get, NULL, "Show fan duty and RPM.", cmd_fan_get, 1, 0),
	SHELL_CMD_ARG(set, NULL, "Set fan duty: <0|1> <0-100>.", cmd_fan_set, 3, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(fan, &sub_fan_cmds, "Chassis fan commands", NULL);
