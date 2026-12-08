// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie_cli_yaml_str() quotes a string and replaces its control characters
 * ========================================================================
 *
 * C0 controls, DEL and the C1 controls as UTF-8 encodes them each become one
 * '?', a quote is doubled, and other UTF-8 passes unchanged. Prints "OK" and
 * exits 0 on success.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>

#include "upcie_cli.h"

int
main(void)
{
	const struct {
		const char *in;
		const char *out;
	} cases[] = {
		{"plain", "'plain'"},
		{"it's", "'it''s'"},
		{"\x1b[31mred", "'?[31mred'"},
		{"a\x7f"
		 "b",
		 "'a?b'"},
		{"a\xc2\x9b"
		 "31m",
		 "'a?31m'"},
		{"no\xc2\xa0"
		 "break",
		 "'no\xc2\xa0"
		 "break'"},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		char *buf = NULL;
		size_t len = 0;
		FILE *fp = open_memstream(&buf, &len);

		if (!fp) {
			perror("open_memstream");
			return 1;
		}
		upcie_cli_yaml_str(fp, cases[i].in);
		fclose(fp);
		if (strcmp(buf, cases[i].out)) {
			fprintf(stderr, "FAIL: case %zu gave %s, not %s\n", i, buf, cases[i].out);
			free(buf);
			return 1;
		}
		free(buf);
	}

	printf("OK\n");
	return 0;
}
