// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The argument checks of pci_bar_resize() and its helpers
 * =======================================================
 *
 * pci_bar_resize() and its helpers return -EINVAL for a size that is not a
 * power of two from 1 MiB, or for a missing argument, before they read sysfs,
 * and -ENOENT for a function that does not exist. The test needs no device,
 * and prints "OK" and exits 0 on success.
 */
#include <upcie/upcie.h>

#define ABSENT_BDF "0000:ff:1f.7"

int
main(void)
{
	uint64_t sizes = 0;
	size_t size = 0;
	const struct {
		const char *what;
		int err, want;
	} cases[] = {
		{"a size that is not a power of two",
		 pci_bar_resize(ABSENT_BDF, 0, (1ULL << 20) + 1), -EINVAL},
		{"a size below 1 MiB", pci_bar_resize(ABSENT_BDF, 0, 1ULL << 19), -EINVAL},
		{"no BDF to resize", pci_bar_resize(NULL, 0, 1ULL << 20), -EINVAL},
		{"no BDF to list", pci_bar_resize_sizes(NULL, 0, &sizes), -EINVAL},
		{"no sizes to fill", pci_bar_resize_sizes(ABSENT_BDF, 0, NULL), -EINVAL},
		{"the sizes of an absent function", pci_bar_resize_sizes(ABSENT_BDF, 0, &sizes),
		 -ENOENT},
		{"resizing an absent function", pci_bar_resize(ABSENT_BDF, 0, 1ULL << 20),
		 -ENOENT},
		{"the largest size of an absent function",
		 pci_bar_resize_largest(ABSENT_BDF, 0, &size), -ENOENT},
	};
	int failed = 0;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		if (cases[i].err != cases[i].want) {
			fprintf(stderr, "FAIL: %s; err(%d), want(%d)\n", cases[i].what,
				cases[i].err, cases[i].want);
			failed = 1;
		}
	}
	if (failed) {
		return 1;
	}

	printf("OK\n");
	return 0;
}
