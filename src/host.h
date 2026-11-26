/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef WALLABMC_HOST_H
#define WALLABMC_HOST_H

#include <stdbool.h>
#include <stdint.h>

/* Temperatures in millidegrees Celsius, fan in RPM; -1 means unavailable. */
struct host_pvt_info {
	int32_t cpu_temp;
	int32_t npu_temp;
	int32_t fan_speed;
};

#ifdef CONFIG_APP_HOST_COMMS
int host_init(void);
bool host_is_online(void);
int host_get_pvt_info(struct host_pvt_info *info);
/* Called with the power lock held. Success means the host has finished. */
int host_wait_for_shutdown(bool restart);
#else
static inline int host_init(void) { return 0; }
#endif

#endif
