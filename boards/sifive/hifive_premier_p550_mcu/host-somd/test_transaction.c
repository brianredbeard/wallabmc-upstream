/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdio.h>

#include "som_transaction.h"

static struct hfp_message frame(uint8_t kind, uint8_t cmd, uint32_t id, uint8_t result)
{
	struct hfp_message msg = {
		.header = HFP_MAGIC_HEADER, .tail = HFP_MAGIC_TAIL,
		.task_id = id, .msg_type = kind, .cmd_type = cmd, .cmd_result = result,
	};

	msg.checksum = hfp_checksum(&msg);
	return msg;
}

static void test_power_handshake(uint8_t cmd)
{
	struct som_transaction transaction = {0};
	struct hfp_message notify = frame(HFP_MSG_NOTIFY, cmd, 0, HFP_RESULT_OK);
	struct hfp_message reply;

	/* Idle, early completion, and a positive response to a different request. */
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);
	som_begin(&transaction, cmd);
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);
	reply = frame(HFP_MSG_REPLY, cmd, transaction.task_id - 1, HFP_RESULT_OK);
	assert(som_receive(&transaction, &reply) == SOM_RX_IGNORE);
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);

	/* A reply wakes the sender so it can report rejection. It never arms power. */
	reply = frame(HFP_MSG_REPLY, cmd, transaction.task_id, HFP_RESULT_ERROR);
	assert(som_receive(&transaction, &reply) == SOM_RX_REPLY);
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);
	som_end(&transaction);

	/* Timing out after OS acceptance closes the untagged completion window. */
	som_begin(&transaction, cmd);
	reply = frame(HFP_MSG_REPLY, cmd, transaction.task_id, HFP_RESULT_OK);
	assert(som_receive(&transaction, &reply) == SOM_RX_REPLY);
	som_end(&transaction);
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);

	/* Only the first matching notification after the correct OK reply counts. */
	som_begin(&transaction, cmd);
	assert(som_receive(&transaction, &reply) == SOM_RX_IGNORE);
	reply.task_id = transaction.task_id;
	assert(som_receive(&transaction, &reply) == SOM_RX_REPLY);
	struct hfp_message other = frame(HFP_MSG_NOTIFY,
		cmd == HFP_CMD_POWER_OFF ? HFP_CMD_RESTART : HFP_CMD_POWER_OFF,
		0, HFP_RESULT_OK);
	assert(som_receive(&transaction, &other) == SOM_RX_IGNORE);
	assert(som_receive(&transaction, &notify) == SOM_RX_STOPPED);
	assert(som_receive(&transaction, &notify) == SOM_RX_IGNORE);
}

int main(void)
{
	test_power_handshake(HFP_CMD_POWER_OFF);
	test_power_handshake(HFP_CMD_RESTART);
	puts("BMC power-off and restart handshakes passed");
	return 0;
}
