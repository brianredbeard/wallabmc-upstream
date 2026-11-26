/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef WALLABMC_SOM_TRANSACTION_H
#define WALLABMC_SOM_TRANSACTION_H

#include "hfp_protocol.h"

/* The caller serializes all access, including start and timeout/cancel. */
struct som_transaction {
	uint32_t task_id;
	uint8_t command;
	enum {
		SOM_IDLE,
		SOM_WAIT_REPLY,
		SOM_WAIT_STOP,
	} state;
};

enum som_rx_event {
	SOM_RX_IGNORE,
	SOM_RX_REPLY,
	SOM_RX_STOPPED,
};

static inline void som_begin(struct som_transaction *transaction, uint8_t command)
{
	transaction->task_id++;
	transaction->command = command;
	transaction->state = SOM_WAIT_REPLY;
}

static inline void som_end(struct som_transaction *transaction)
{
	transaction->state = SOM_IDLE;
}

static inline enum som_rx_event som_receive(struct som_transaction *transaction,
					    const struct hfp_message *msg)
{
	if (transaction->state == SOM_IDLE || msg->cmd_type != transaction->command ||
	    msg->header != HFP_MAGIC_HEADER || msg->tail != HFP_MAGIC_TAIL ||
	    msg->data_len > HFP_DATA_MAX || msg->checksum != hfp_checksum(msg))
		return SOM_RX_IGNORE;

	if (msg->msg_type == HFP_MSG_REPLY && transaction->state == SOM_WAIT_REPLY &&
	    msg->task_id == transaction->task_id) {
		if ((msg->cmd_type == HFP_CMD_POWER_OFF || msg->cmd_type == HFP_CMD_RESTART) &&
		    msg->cmd_result == HFP_RESULT_OK && msg->data_len == 0)
			transaction->state = SOM_WAIT_STOP;
		else
			transaction->state = SOM_IDLE;
		return SOM_RX_REPLY;
	}
	if (msg->msg_type == HFP_MSG_NOTIFY && transaction->state == SOM_WAIT_STOP &&
	    msg->task_id == 0 && msg->cmd_result == HFP_RESULT_OK && msg->data_len == 0) {
		transaction->state = SOM_IDLE;
		return SOM_RX_STOPPED;
	}
	return SOM_RX_IGNORE;
}

#endif
