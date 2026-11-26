/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef WALLABMC_FAN_H
#define WALLABMC_FAN_H

#ifdef CONFIG_APP_FAN_CONTROL
#define FAN_COUNT 2

int fan_init(void);
int fan_set_duty(int fan, int percent);
int fan_get_duty(int fan);
int fan_get_rpm(int fan);
#else
static inline int fan_init(void) { return 0; }
#endif

#endif
