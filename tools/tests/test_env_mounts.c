// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * env_next_hugetlbfs() finds the hugetlbfs mounts in /proc/self/mounts
 * ====================================================================
 *
 * The test includes upcie_env.c and reads mounts from a string, in which the
 * first line is longer than a page, the device of one mount is empty, and the
 * path of another has the escapes that the kernel writes. The test prints "OK"
 * and exits with 0 on success.
 */
#include "upcie_env.c"

int
main(void)
{
	const struct {
		const char *dir;
		const char *opts;
	} want[] = {
		{"/dev/hugepages", "rw,pagesize=2M"},
		{"/mnt/huge pages\t\n\\\\09", "rw"},
	};
	const char *mounts = " /dev/hugepages hugetlbfs rw,pagesize=2M 0 0\n"
			     "none /tmp tmpfs rw 0 0\n"
			     "short line\n"
			     "none /mnt/huge\\040pages\\011\\012\\134\\09 hugetlbfs rw 0 0\n";
	char *line = NULL, *text = NULL, *dir, *opts;
	size_t cap = 0, len = 0, n = 0;
	FILE *fp = open_memstream(&text, &len);

	if (!fp) {
		perror("open_memstream");
		return 1;
	}
	fprintf(fp, "overlay /merged overlay rw,lowerdir=%0100000d 0 0\n%s", 0, mounts);
	fclose(fp);

	fp = fmemopen(text, len, "r");
	if (!fp) {
		perror("fmemopen");
		return 1;
	}
	while (env_next_hugetlbfs(fp, &line, &cap, &dir, &opts)) {
		if (n == sizeof(want) / sizeof(want[0]) || strcmp(dir, want[n].dir) ||
		    strcmp(opts, want[n].opts)) {
			fprintf(stderr, "FAIL: mount %zu is '%s' with '%s'\n", n, dir, opts);
			return 1;
		}
		++n;
	}
	free(line);
	fclose(fp);
	free(text);
	if (n != sizeof(want) / sizeof(want[0])) {
		fprintf(stderr, "FAIL: found %zu mounts\n", n);
		return 1;
	}

	printf("OK\n");
	return 0;
}
