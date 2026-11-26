/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/eeprom.h>
#include <zephyr/shell/shell.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>
#include <string.h>

#include "board_identity.h"

LOG_MODULE_REGISTER(board_identity, LOG_LEVEL_INF);

#define CBINFO_MAGIC 0x45505EF1
#define CBINFO_BACKUP_OFFSET 0x50

struct carrier_board_info {
	uint32_t magic;
	uint8_t format_version;
	uint16_t product_id;
	uint8_t pcb_revision;
	uint8_t bom_revision;
	uint8_t bom_variant;
	char serial_number[18];
	uint8_t mfg_test_status;
	uint8_t mac_som0[6];
	uint8_t mac_som1[6];
	uint8_t mac_mcu[6];
	uint32_t crc32;
} __packed;
BUILD_ASSERT(sizeof(struct carrier_board_info) == 51);

static const struct device *const eeprom_dev = DEVICE_DT_GET(DT_ALIAS(carrier_eeprom));

static struct carrier_board_info cbinfo;
static char serial[sizeof(cbinfo.serial_number) + 1];
static atomic_t valid;
static K_MUTEX_DEFINE(identity_lock);

const char *board_identity_serial(void)
{
	return atomic_get(&valid) ? serial : "unknown";
}

static int read_record(off_t offset)
{
	uint32_t crc;
	int ret = eeprom_read(eeprom_dev, offset, &cbinfo, sizeof(cbinfo));

	if (ret < 0)
		return ret;

	/* Vendor EEPROM records use the IEEE CRC with a nonstandard seed. */
	crc = crc32_ieee_update(UINT32_MAX, (const uint8_t *)&cbinfo,
				offsetof(struct carrier_board_info, crc32));
	return cbinfo.magic == CBINFO_MAGIC && crc == cbinfo.crc32 ? 0 : -EBADMSG;
}

static int read_identity(void)
{
	int ret;

	if (!device_is_ready(eeprom_dev)) {
		ret = device_init(eeprom_dev);
		if (ret < 0)
			return ret;
	}
	ret = read_record(0);
	if (ret < 0)
		ret = read_record(CBINFO_BACKUP_OFFSET);
	return ret;
}

int board_identity_init(void)
{
	int ret = 0;

	k_mutex_lock(&identity_lock, K_FOREVER);
	if (!atomic_get(&valid)) {
		ret = read_identity();
		if (ret == 0) {
			memcpy(serial, cbinfo.serial_number, sizeof(cbinfo.serial_number));
			atomic_set(&valid, 1);
		}
	}
	k_mutex_unlock(&identity_lock);
	return ret;
}

static int cmd_board_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	int ret = board_identity_init();
	if (ret < 0) {
		shell_error(sh, "Board identity unavailable (err %d)", ret);
		return ret;
	}

	shell_print(sh, "--- Carrier Board Info ---");
	shell_print(sh, "Serial: %s", board_identity_serial());
	shell_print(sh, "Product ID: 0x%04x", cbinfo.product_id);
	shell_print(sh, "PCB rev: %d, BOM rev: %d, BOM variant: %d",
		    cbinfo.pcb_revision, cbinfo.bom_revision,
		    cbinfo.bom_variant);
	shell_print(sh, "MCU MAC: %02x:%02x:%02x:%02x:%02x:%02x",
		    cbinfo.mac_mcu[0], cbinfo.mac_mcu[1], cbinfo.mac_mcu[2],
		    cbinfo.mac_mcu[3], cbinfo.mac_mcu[4], cbinfo.mac_mcu[5]);
	shell_print(sh, "SOM MAC0: %02x:%02x:%02x:%02x:%02x:%02x",
		    cbinfo.mac_som0[0], cbinfo.mac_som0[1], cbinfo.mac_som0[2],
		    cbinfo.mac_som0[3], cbinfo.mac_som0[4], cbinfo.mac_som0[5]);
	shell_print(sh, "SOM MAC1: %02x:%02x:%02x:%02x:%02x:%02x",
		    cbinfo.mac_som1[0], cbinfo.mac_som1[1], cbinfo.mac_som1[2],
		    cbinfo.mac_som1[3], cbinfo.mac_som1[4], cbinfo.mac_som1[5]);

	return 0;
}

SHELL_CMD_REGISTER(board_info, NULL, "Show carrier board identity from EEPROM",
		   cmd_board_info);
