/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef __BOOTSEL_H__
#define __BOOTSEL_H__

#include <stdint.h>
#include <stdbool.h>

int bootsel_init(void);
int bootsel_set_sw_mode(uint8_t value);
int bootsel_set_hw_mode(void);
const char *bootsel_boot_source(uint8_t sel);

#endif
