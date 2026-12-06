// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Include upcie_mem.h on its own, as a program that only reads a description
 * does, then upcie/upcie.h, and describe a device's registers by the address
 * that upcie/pci.h parses
 */
#define _GNU_SOURCE
#include <upcie/upcie_mem.h>

static const struct upcie_mem_info none = {.dmabuf_fd = -1};

#include <upcie/upcie.h>

int
main(void)
{
	struct upcie_mem_info mmio = {
		.kind = UPCIE_MEM_KIND_MMIO,
		.nbytes = 4096,
		.dmabuf_fd = -1,
	};
	struct pci_addr addr = {0};
	int err = 0;

	if (none.kind != UPCIE_MEM_KIND_NONE) {
		printf("# FAILED: a zeroed description describes kind(%u)\n", none.kind);
		err = 1;
	}
	if (pci_addr_from_text("0000:81:00.0", &addr)) {
		printf("# FAILED: pci_addr_from_text()\n");
		err = 1;
	}
	mmio.owner = addr.value;
	if ((pci_addr_get_bus(mmio.owner) != 0x81) || (pci_addr_get_domain(mmio.owner) != 0)) {
		printf("# FAILED: owner(0x%x)\n", mmio.owner);
		err = 1;
	}

	printf("%s 1 - upcie_mem.h alone, then upcie/upcie.h\n1..1\n", err ? "not ok" : "ok");
	return err;
}
