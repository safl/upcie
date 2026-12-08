// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * This test includes pci.h alone, without upcie/upcie.h
 *
 * The system headers below are those that a consumer of v0.13.1 includes for
 * pci.h; <string.h> is not among them. When pci.h starts to use a declaration
 * of another system header, a consumer that includes only these headers fails
 * to compile, and so does this test.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <upcie/pci.h>

int
main(void)
{
	struct pci_addr addr = {0};
	char name[32] = "x";

	if (pci_addr_from_text("0000:01:00.0", &addr) || (pci_addr_get_bus(addr.value) != 1)) {
		return 1;
	}

	// No function has this address, so no driver is bound to it
	return pci_func_driver("ffff:ff:1f.7", name, sizeof(name)) || name[0];
}
