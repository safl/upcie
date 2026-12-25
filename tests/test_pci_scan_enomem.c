// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * pci_scan() when an allocation fails
 * ===================================
 *
 * pci_scan() must return -ENOMEM and close its directory stream of /sys/bus/pci/devices when
 * calloc() fails. The test defines calloc as a macro after the libc headers and before pci.h,
 * so that only pci.h calls failing_calloc(). The test is skipped where /sys/bus/pci/devices has
 * no entry, as pci_scan() then does not call calloc().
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

static void *
failing_calloc(size_t nmemb, size_t size)
{
	(void)nmemb;
	(void)size;
	errno = ENOMEM;
	return NULL;
}

#define calloc failing_calloc
#include <upcie/pci.h>
#undef calloc

static int
count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *entry;
	int count = 0;

	if (!dir) {
		return -1;
	}
	while ((entry = readdir(dir))) {
		count += entry->d_name[0] != '.';
	}
	closedir(dir);

	return count;
}

static int
any_function(void)
{
	DIR *dir = opendir("/sys/bus/pci/devices");
	struct dirent *entry;
	int found = 0;

	if (!dir) {
		return 0;
	}
	while (!found && (entry = readdir(dir))) {
		found = entry->d_name[0] != '.';
	}
	closedir(dir);

	return found;
}

static int
release_func(struct pci_func *func, void *arg)
{
	(void)func;
	(void)arg;

	return PCI_SCAN_ACTION_RELEASE_FUNC;
}

int
main(void)
{
	int before, after, err;

	if (!any_function()) {
		printf("SKIPPED: /sys/bus/pci/devices lists no PCI function\n");
		return 77;
	}

	before = count_fds();
	err = pci_scan(release_func, NULL);
	after = count_fds();
	if ((err != -ENOMEM) || (before < 0) || (after != before)) {
		printf("FAILED: pci_scan(); err(%d) fds before(%d) after(%d)\n", err, before,
		       after);
		return EXIT_FAILURE;
	}

	printf("PASSED: pci_scan() returns -ENOMEM and closes its directory when calloc() "
	       "fails\n");

	return EXIT_SUCCESS;
}
