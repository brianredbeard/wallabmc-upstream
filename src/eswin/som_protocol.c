/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#include "../host.h"
#include "../power.h"
#include "../workq.h"
#include "som_transaction.h"

LOG_MODULE_REGISTER(som_protocol, LOG_LEVEL_INF);

static const struct device *const uart = DEVICE_DT_GET(DT_ALIAS(wallabmc_som_uart));
static atomic_t ready, online;

/* One request on the wire. The spinlock also protects the interrupt-to-thread handoff. */
static K_MUTEX_DEFINE(transaction_lock);
static struct k_spinlock reply_lock;
static K_SEM_DEFINE(reply_ready, 0, 1);
static K_SEM_DEFINE(host_stopped, 0, 1);
static struct hfp_message reply;
static struct som_transaction transaction;

static void receive_frame(const struct hfp_message *msg)
{
	k_spinlock_key_t key = k_spin_lock(&reply_lock);

	switch (som_receive(&transaction, msg)) {
	case SOM_RX_REPLY:
		reply = *msg;
		k_sem_give(&reply_ready);
		break;
	case SOM_RX_STOPPED:
		k_sem_give(&host_stopped);
		break;
	case SOM_RX_IGNORE:
		break;
	}
	k_spin_unlock(&reply_lock, key);
}

/* Only the UART ISR writes this buffer. The interface uses FIFO reads, without DMA. */
static void receive_byte(uint8_t byte)
{
	static struct hfp_message frame;
	static size_t pos;
	const uint8_t header[] = { 0x55, 0xaa, 0x5a, 0xa5 };
	uint8_t *bytes = (uint8_t *)&frame;

	if (pos < sizeof(header) && byte != header[pos]) {
		pos = byte == header[0] ? 1 : 0;
		return;
	}
	bytes[pos++] = byte;
	if (pos == sizeof(frame)) {
		receive_frame(&frame);
		pos = 0;
	}
}

static void uart_rx(const struct device *dev, void *user_data)
{
	uint8_t bytes[32];
	int len;

	ARG_UNUSED(user_data);
	uart_irq_update(dev);
	if (uart_irq_rx_ready(dev) <= 0)
		return;
	do {
		len = uart_fifo_read(dev, bytes, sizeof(bytes));
		for (int i = 0; i < len; i++)
			receive_byte(bytes[i]);
	} while (len == sizeof(bytes));
}

/* Called with transaction_lock held; status replies from old daemons can be empty. */
static int exchange(uint8_t cmd, void *data, size_t capacity, bool wait_for_stop)
{
	struct hfp_message req = {
		.header = HFP_MAGIC_HEADER,
		.msg_type = HFP_MSG_REQUEST,
		.cmd_type = cmd,
		.data_len = cmd == HFP_CMD_PVT_INFO ? sizeof(struct hfp_pvt_info) : 0,
		.tail = HFP_MAGIC_TAIL,
	};
	const uint8_t *bytes = (const uint8_t *)&req;
	k_spinlock_key_t key;
	int ret;

	k_sem_reset(&reply_ready);
	k_sem_reset(&host_stopped);
	key = k_spin_lock(&reply_lock);
	som_begin(&transaction, cmd);
	req.task_id = transaction.task_id;
	k_spin_unlock(&reply_lock, key);

	req.checksum = hfp_checksum(&req);
	for (size_t i = 0; i < sizeof(req); i++)
		uart_poll_out(uart, bytes[i]);

	ret = k_sem_take(&reply_ready, K_MSEC(CONFIG_SOM_PROTOCOL_TX_TIMEOUT_MS));
	/* After the semaphore handoff, som_receive() ignores further replies until som_begin(). */
	if (ret < 0)
		ret = -ETIMEDOUT;
	else if (reply.cmd_result != HFP_RESULT_OK)
		ret = -EIO;
	else if ((data || wait_for_stop) && reply.data_len > capacity)
		ret = -EMSGSIZE;
	else {
		ret = reply.data_len;
		if (data && ret)
			memcpy(data, reply.data, ret);
	}

	if (ret == 0 && wait_for_stop &&
	    k_sem_take(&host_stopped, K_MSEC(CONFIG_GRACEFUL_SHUTDOWN_TIMEOUT_MS)) < 0)
		ret = -ETIMEDOUT;

	key = k_spin_lock(&reply_lock);
	som_end(&transaction);
	k_spin_unlock(&reply_lock, key);
	return ret;
}

static int lock_transaction(void)
{
	if (!atomic_get(&ready))
		return -ENODEV;
	return k_mutex_lock(&transaction_lock, K_MSEC(CONFIG_SOM_PROTOCOL_TX_TIMEOUT_MS));
}

bool host_is_online(void)
{
	return atomic_get(&online) != 0;
}

int host_get_pvt_info(struct host_pvt_info *info)
{
	struct hfp_pvt_info pvt;
	int ret = lock_transaction();

	if (ret < 0)
		return ret;
	ret = exchange(HFP_CMD_PVT_INFO, &pvt, sizeof(pvt), false);
	k_mutex_unlock(&transaction_lock);
	if (ret != (int)sizeof(pvt))
		return ret < 0 ? ret : -EBADMSG;
	info->cpu_temp = pvt.cpu_temp;
	info->npu_temp = pvt.npu_temp;
	info->fan_speed = pvt.fan_speed;
	return 0;
}

int host_wait_for_shutdown(bool restart)
{
	struct hfp_status status;
	int ret = lock_transaction();

	if (ret < 0)
		return ret;
	/* An old somd emits an indistinguishable NOTIFY immediately after system(). */
	ret = exchange(HFP_CMD_BOARD_STATUS, &status, sizeof(status), false);
	if (ret >= 0) {
		if (ret != (int)sizeof(status) ||
		    status.signature != HFP_STATUS_SIGNATURE ||
		    !(status.capabilities & HFP_CAP_OPENSBI_POWER_NOTIFY))
			ret = -ENOTSUP;
		else
			ret = exchange(restart ? HFP_CMD_RESTART : HFP_CMD_POWER_OFF, NULL, 0, true);
	}
	k_mutex_unlock(&transaction_lock);
	return ret;
}

#ifdef CONFIG_SOM_KEEPALIVE
static void keepalive(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(keepalive_work, keepalive);

static void keepalive(struct k_work *work)
{
	static unsigned int failures;
	int ret;

	ARG_UNUSED(work);
	if (host_power_state() != 1) {
		atomic_clear(&online);
		failures = 0;
	} else if (k_mutex_lock(&transaction_lock, K_NO_WAIT) == 0) {
		ret = exchange(HFP_CMD_BOARD_STATUS, NULL, 0, false);
		k_mutex_unlock(&transaction_lock);
		if (ret >= 0) {
			atomic_set(&online, 1);
			failures = 0;
		} else if (++failures >= CONFIG_SOM_KEEPALIVE_FAIL_THRESHOLD) {
			atomic_clear(&online);
		}
	}

	k_work_schedule_for_queue(&blocking_work_q, &keepalive_work,
				  K_MSEC(CONFIG_SOM_KEEPALIVE_INTERVAL_MS));
}
#endif

int host_init(void)
{
	int ret;

	if (!device_is_ready(uart))
		return -ENODEV;
	ret = uart_irq_callback_user_data_set(uart, uart_rx, NULL);
	if (ret < 0)
		return ret;
	uart_irq_rx_enable(uart);
	atomic_set(&ready, 1);
#ifdef CONFIG_SOM_KEEPALIVE
	k_work_schedule_for_queue(&blocking_work_q, &keepalive_work,
				  K_MSEC(CONFIG_SOM_KEEPALIVE_INTERVAL_MS));
#endif
	return 0;
}

static int cmd_som_status(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "SOM daemon: %s", host_is_online() ? "ONLINE" : "OFFLINE");
	return 0;
}

static int cmd_som_pvt(const struct shell *sh, size_t argc, char **argv)
{
	struct host_pvt_info info;
	int ret = host_get_pvt_info(&info);

	if (ret < 0) {
		shell_error(sh, "Host telemetry unavailable (err %d)", ret);
		return ret;
	}
	shell_print(sh, "CPU: %d mC, NPU: %d mC, fan: %d RPM (-1 = unavailable)",
		    info.cpu_temp, info.npu_temp, info.fan_speed);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(som_commands,
	SHELL_CMD(status, NULL, "Show SOM daemon status", cmd_som_status),
	SHELL_CMD(temp, NULL, "Read host temperatures and fan speed", cmd_som_pvt),
	SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(som, &som_commands, "SOM host communication", NULL);
