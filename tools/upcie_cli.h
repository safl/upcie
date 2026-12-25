// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Declarations of the built-in commands of the upcie front-end, which each have
 * their own source file, and the helpers that the built-in commands share
 */
#ifndef UPCIE_CLI_H
#define UPCIE_CLI_H

#include <stddef.h>
#include <stdio.h>

/**
 * The length in bytes of the character at 's'
 *
 * Sets 'bad' to 1 when upcie must not print the character: for a C0 control,
 * DEL, a C1 control, and a byte that is not part of well-formed UTF-8, whose
 * length is 1. A terminal that does not decode UTF-8 can still read a byte of
 * another character as a C1 control.
 */
static inline size_t
upcie_cli_chr_len(const char *s, int *bad)
{
	const unsigned char *c = (const unsigned char *)s;
	size_t len = c[0] >= 0xf0 ? 4 : c[0] >= 0xe0 ? 3 : 2;
	unsigned int cp = c[0] & (0x7f >> len);

	*bad = 1;
	if (c[0] < 0x80) {
		*bad = c[0] < 0x20 || c[0] == 0x7f;
		return 1;
	}
	if (c[0] < 0xc2 || c[0] > 0xf4) {
		return 1;
	}
	for (size_t i = 1; i < len; ++i) {
		if ((c[i] & 0xc0) != 0x80) {
			return 1;
		}
		cp = cp << 6 | (c[i] & 0x3f);
	}
	if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10ffff ||
	    (cp >= 0xd800 && cp <= 0xdfff)) {
		return 1;
	}
	*bad = cp < 0xa0;

	return len;
}

/**
 * Writes 's' to 'fp' as a single-quoted YAML scalar, with each character that
 * upcie_cli_chr_len() marks as bad replaced by '?', so that upcie does not
 * print an escape sequence from text that it read from the system
 */
static inline void
upcie_cli_yaml_str(FILE *fp, const char *s)
{
	fputc('\'', fp);
	while (*s) {
		int bad;
		size_t len = upcie_cli_chr_len(s, &bad);

		if (*s == '\'') {
			fputc('\'', fp);
		}
		if (bad) {
			fputc('?', fp);
		} else {
			fwrite(s, 1, len, fp);
		}
		s += len;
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
