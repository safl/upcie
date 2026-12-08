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
#include <stdbool.h>
#include <upcie/upcie.h>

#include "upcie_cli.h"

static void
conform_usage(void)
{
	printf("Usage: upcie conform [--timeout-ms <n>] [--check <check>]... "
	       "[--expect-fail <check>]... [--] <socket>\n");
	printf("       upcie conform --list-checks\n");
	printf("\n");
	printf("Check the device server listening at <socket> against the MUSTs of the "
	       "protocol\n");
	printf("a client can observe, one connection per check, and print the outcome in the\n");
	printf("Test Anything Protocol. The checks need no device of the server's, and the\n");
	printf("exit status is 0 when the server passed every check not expected to fail, and\n");
	printf("failed every check expected to; 1 otherwise, or when upcie cannot connect, and\n");
	printf("2 on a usage error.\n");
	printf("\n");
	printf("Options:\n");
	printf("  --timeout-ms <n>       How long a check waits for a reply or a close, 1 to\n");
	printf("                         60000 (default %d)\n", UPCIE_IPC_CONFORM_TIMEOUT_MS);
	printf("  --check <check>        Run only this check; repeat for more checks. They run\n");
	printf("                         in the order --list-checks prints\n");
	printf("  --expect-fail <check>  Mark the check TODO in the output, for a server that\n");
	printf("                         does not yet serve what the check needs; repeat for\n");
	printf("                         more checks\n");
	printf("  --list-checks          Print the name of every check, in the order they run\n");
	printf("  --                     Take the argument after it as <socket>\n");
}

#define CONFORM_EXPECT_MAX 32

struct conform_tally {
	const char *expect[CONFORM_EXPECT_MAX];
	int expect_seen[CONFORM_EXPECT_MAX];
	int nexpect;
	const char *only[CONFORM_EXPECT_MAX];
	int nonly;
	int n;
	int wrong;
};

/**
 * Whether 'name' is expected to fail; marks every --expect-fail naming it as seen
 */
static int
conform_expected(struct conform_tally *tally, const char *name)
{
	int expected = 0;

	for (int i = 0; i < tally->nexpect; ++i) {
		if (!strcmp(tally->expect[i], name)) {
			tally->expect_seen[i] = 1;
			expected = 1;
		}
	}

	return expected;
}

static void
conform_report(void *arg, const char *name, int failed, const char *why)
{
	struct conform_tally *tally = arg;
	int expected = conform_expected(tally, name);

	tally->n += 1;
	tally->wrong += (failed != 0) != expected;
	if (failed) {
		printf("not ok %d - %s # %s%s\n", tally->n, name, expected ? "TODO " : "", why);
	} else {
		printf("ok %d - %s%s\n", tally->n, name, expected ? " # TODO passed" : "");
	}
}

static int
conform_is_check(const char *name)
{
	const struct upcie_ipc_conform_check *checks;
	size_t n;

	checks = upcie_ipc_conform_checks(&n);
	for (size_t i = 0; i < n; ++i) {
		if (!strcmp(checks[i].name, name)) {
			return 1;
		}
	}

	return 0;
}

int
upcie_conform(int argc, char **argv)
{
	struct conform_tally tally = {0};
	const char *path = NULL;
	int timeout_ms = 0, err;
	bool options = true;

	for (int i = 0; i < argc; ++i) {
		const char *arg = argv[i];
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;

		if (options && !strcmp(arg, "--")) {
			options = false;
			continue;
		}
		if (options && (!strcmp(arg, "--help") || !strcmp(arg, "-h"))) {
			conform_usage();
			return 0;
		}
		if (options && !strcmp(arg, "--list-checks")) {
			const struct upcie_ipc_conform_check *checks;
			size_t n;

			checks = upcie_ipc_conform_checks(&n);
			for (size_t c = 0; c < n; ++c) {
				printf("%s\n", checks[c].name);
			}
			return 0;
		}
		if (options &&
		    (!strcmp(arg, "--timeout-ms") || !strcmp(arg, "--expect-fail") ||
		     !strcmp(arg, "--check")) &&
		    !val) {
			fprintf(stderr, "upcie conform: %s needs a value\n", arg);
			return 2;
		}
		if (options && !strcmp(arg, "--timeout-ms")) {
			char *end;
			long num;

			errno = 0;
			num = strtol(val, &end, 10);
			if (errno || end == val || *end || (num < 1) || (num > 60000)) {
				fprintf(stderr,
					"upcie conform: --timeout-ms takes 1 to 60000, not '%s'\n",
					val);
				return 2;
			}
			timeout_ms = (int)num;
			i += 1;
			continue;
		}
		if (options && !strcmp(arg, "--check")) {
			if (!conform_is_check(val)) {
				fprintf(stderr, "upcie conform: no check named '%s'\n", val);
				return 2;
			}
			if (tally.nonly == CONFORM_EXPECT_MAX) {
				fprintf(stderr, "upcie conform: more than %d --check\n",
					CONFORM_EXPECT_MAX);
				return 2;
			}
			tally.only[tally.nonly++] = val;
			i += 1;
			continue;
		}
		if (options && !strcmp(arg, "--expect-fail")) {
			if (tally.nexpect == CONFORM_EXPECT_MAX) {
				fprintf(stderr, "upcie conform: more than %d --expect-fail\n",
					CONFORM_EXPECT_MAX);
				return 2;
			}
			tally.expect[tally.nexpect++] = val;
			i += 1;
			continue;
		}
		if ((options && (arg[0] == '-')) || path) {
			fprintf(stderr,
				"upcie conform: unexpected argument '%s'; see 'upcie conform "
				"--help'\n",
				arg);
			return 2;
		}
		path = arg;
	}
	if (!path) {
		fprintf(stderr, "upcie conform: no socket; see 'upcie conform --help'\n");
		return 2;
	}

	err = upcie_ipc_conform_run_only(path, timeout_ms, tally.nonly ? tally.only : NULL,
					 tally.nonly, conform_report, &tally);
	if (err < 0) {
		printf("Bail out! cannot connect to '%s': %s\n", path, strerror(-err));
		return 1;
	}
	printf("1..%d\n", tally.n);
	for (int i = 0; i < tally.nexpect; ++i) {
		// A check that --check did not select is not missing
		if (!tally.expect_seen[i] && !(tally.nonly && conform_is_check(tally.expect[i]))) {
			fprintf(stderr, "upcie conform: no check named '%s'\n", tally.expect[i]);
			tally.wrong += 1;
		}
	}

	return tally.wrong ? 1 : 0;
}
