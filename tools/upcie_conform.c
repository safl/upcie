// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie conform: check a device server against the protocol of upcie_ipc.h
 * ==========================================================================
 *
 * Runs the checks of upcie_ipc_conform.h against the server listening at a socket path, and
 * prints one line per check in the Test Anything Protocol.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>

#include "upcie_cli.h"

static void
conform_usage(void)
{
	printf("Usage: upcie conform <socket> [--timeout-ms <n>]\n");
	printf("\n");
	printf("Check the device server listening at <socket> against the MUSTs of the "
	       "protocol\n");
	printf("a client can observe, one connection per check, and print the outcome in the\n");
	printf("Test Anything Protocol. The checks need no device of the server's, and the\n");
	printf("exit status is 0 when the server passed every check.\n");
	printf("\n");
	printf("Options:\n");
	printf("  --timeout-ms <n>  How long a check waits for a reply or a close, 1 to 60000\n");
	printf("                    (default %d)\n", UPCIE_IPC_CONFORM_TIMEOUT_MS);
}

struct conform_tally {
	int n;
};

static void
conform_report(void *arg, const char *name, int failed, const char *why)
{
	struct conform_tally *tally = arg;

	tally->n += 1;
	if (failed) {
		printf("not ok %d - %s # %s\n", tally->n, name, why);
	} else {
		printf("ok %d - %s\n", tally->n, name);
	}
}

int
upcie_conform(int argc, char **argv)
{
	struct conform_tally tally = {0};
	const char *path = NULL;
	int timeout_ms = 0, failed;

	for (int i = 0; i < argc; ++i) {
		const char *arg = argv[i];
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;

		if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
			conform_usage();
			return 0;
		}
		if (!strcmp(arg, "--timeout-ms") && val) {
			char *end;

			timeout_ms = (int)strtol(val, &end, 10);
			if (*end || (timeout_ms < 1) || (timeout_ms > 60000)) {
				fprintf(stderr,
					"upcie conform: --timeout-ms takes 1 to 60000, not '%s'\n",
					val);
				return 1;
			}
			i += 1;
			continue;
		}
		if ((arg[0] == '-') || path) {
			fprintf(stderr,
				"upcie conform: unexpected argument '%s'; see 'upcie conform "
				"--help'\n",
				arg);
			return 1;
		}
		path = arg;
	}
	if (!path) {
		fprintf(stderr, "upcie conform: no socket; see 'upcie conform --help'\n");
		return 1;
	}

	failed = upcie_ipc_conform_run(path, timeout_ms, conform_report, &tally);
	if (failed < 0) {
		fprintf(stderr, "upcie conform: cannot connect to '%s'; err(%d)\n", path, failed);
		return 1;
	}
	printf("1..%d\n", tally.n);

	return failed ? 1 : 0;
}
