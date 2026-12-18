// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The built-in commands of the upcie front-end, each in its own source file
 */
#ifndef UPCIE_CLI_H
#define UPCIE_CLI_H

#include <stddef.h>
#include <stdio.h>

/**
 * The length of the control character at 's': 1 for a C0 control or DEL, 2 for a C1 control as
 * UTF-8 encodes it, and 0 for any other character
 */
static inline size_t
upcie_cli_ctrl_len(const char *s)
{
	const unsigned char *c = (const unsigned char *)s;

	if (c[0] < 0x20 || c[0] == 0x7f) {
		return 1;
	}
	if (c[0] == 0xc2 && c[1] >= 0x80 && c[1] <= 0x9f) {
		return 2;
	}

	return 0;
}

/**
 * Writes 's' to 'fp' as a single-quoted YAML scalar, each control character replaced by '?', so
 * that text read from the system cannot send an escape sequence to the terminal
 */
static inline void
upcie_cli_yaml_str(FILE *fp, const char *s)
{
	fputc('\'', fp);
	while (*s) {
		size_t len = upcie_cli_ctrl_len(s);

		if (len) {
			fputc('?', fp);
			s += len;
			continue;
		}
		if (*s == '\'') {
			fputc('\'', fp);
		}
		fputc(*s, fp);
		++s;
	}
	fputc('\'', fp);
}

/**
 * Runs 'upcie perf'
 *
 * @param argc The number of arguments after 'perf'
 * @param argv The arguments after 'perf'
 *
 * @return The exit status of the command
 */
int
upcie_perf(int argc, char **argv);

/**
 * Runs 'upcie env'
 *
 * @param argc The number of arguments after 'env'
 * @param argv The arguments after 'env'
 *
 * @return The exit status of the command
 */
int
upcie_env(int argc, char **argv);

#endif
