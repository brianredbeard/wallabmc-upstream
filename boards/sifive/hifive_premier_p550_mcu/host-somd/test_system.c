/*
 * SPDX-FileCopyrightText: © 2026 Red Hat, LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <signal.h>
#include <stdlib.h>
#include <string.h>

/* The test binary must never execute a real host power command. */
int __wrap_system(const char *command)
{
	const char *expected = getenv("SOMD_TEST_COMMAND");

	if (!expected || strcmp(expected, command))
		abort();

	if (atoi(getenv("SOMD_TEST_TERMINATE")))
		raise(SIGTERM);

	return atoi(getenv("SOMD_TEST_STATUS"));
}
