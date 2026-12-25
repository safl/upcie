// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie_cli_yaml_str() quotes a string and replaces its control characters
 * ========================================================================
 *
 * upcie_cli_yaml_str() replaces each C0 control, DEL and C1 control, the last
 * as UTF-8 encodes it, and each byte that is not part of well-formed UTF-8 with
 * one '?', doubles each quote, and copies other UTF-8 unchanged. The test
 * prints "OK" and exits with 0 on success.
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
		{"\xe2\x82\xac \xf0\x9f\x98\x80", "'\xe2\x82\xac \xf0\x9f\x98\x80'"},
		{"raw\x9b"
		 "31m\x85",
		 "'raw?31m?'"},
		{"cut\xe2\x82 x", "'cut?? x'"},
		{"long\xe0\x82\x9b x", "'long??? x'"},
		{"\xc1\x9b \xed\xa0\x80 \xf4\x90\x80\x80 x", "'?? ??? ???? x'"},
		{"\xf0\x8f\xbf\xbf \xf8\x90\x80\x80 x", "'???? ???? x'"},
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
			fprintf(stderr, "FAIL: case %zu wrote %s, not %s\n", i, buf, cases[i].out);
			free(buf);
			return 1;
		}
		free(buf);
	}

	printf("OK\n");
	return 0;
}
