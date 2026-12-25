// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * pci_scan() when a function fails to open
 * ========================================
 *
 * pci_scan() skips a function that pci_func_open() cannot open, and must return 0 whether or not
 * that function is the last entry of /sys/bus/pci/devices. The test defines readdir as a macro
 * after the libc headers and before pci.h, so that pci_scan() reads one more entry after the real
 * entries: "10000:00:00.0", a name with a five-digit domain, as the kernel creates for functions
 * behind Intel VMD, for which pci_func_open() returns -EINVAL. The test is skipped where
 * /sys/bus/pci/devices does not exist.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_appended;

static struct dirent *
readdir_and_one_more(DIR *dir)
{
	static struct dirent extra;
	struct dirent *entry = readdir(dir);

	if (entry || g_appended) {
		return entry;
	}
	g_appended = 1;
	memset(&extra, 0, sizeof(extra));
	snprintf(extra.d_name, sizeof(extra.d_name), "%s", "10000:00:00.0");

	return &extra;
}

#define readdir readdir_and_one_more
#include <upcie/pci.h>
#undef readdir

static int
release(struct pci_func *func, void *arg)
{
	(void)func;
	*(int *)arg += 1;

	return PCI_SCAN_ACTION_RELEASE_FUNC;
}

int
main(void)
{
	int nfuncs = 0;
	int err;

	if (access("/sys/bus/pci/devices", R_OK)) {
		printf("SKIPPED: /sys/bus/pci/devices does not exist\n");
		return 77;
	}

	err = pci_scan(release, &nfuncs);
	if (err || !g_appended) {
		printf("FAILED: pci_scan(); err(%d) appended(%d) functions(%d)\n", err, g_appended,
		       nfuncs);
		return EXIT_FAILURE;
	}

	printf("PASSED: pci_scan() returns 0 after %d functions and one that pci_func_open() "
	       "cannot open\n",
	       nfuncs);

	return EXIT_SUCCESS;
}
