/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef WALLABMC_POWER_MONITOR_H
#define WALLABMC_POWER_MONITOR_H

#include <stdint.h>

struct power_reading {
	int32_t voltage_mv;
	int32_t current_ma;
	int32_t power_mw;
};

/* On success, all three channels come from the same sample fetch. */
int power_monitor_read(struct power_reading *reading);

#endif
