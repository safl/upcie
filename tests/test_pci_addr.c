// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * PCI addresses to and from text
 * ==============================
 *
 * tests/meson.build compiles test_pci_addr.c at -O0 with -Werror=format-truncation, as a
 * consumer's debug build does. gcc 12 to 14 then fail the build when
 * pci_addr_to_text() ignores the return value of snprintf().
 */
#include <upcie/upcie.h>

static int
round_trip(const char *bdf)
{
	struct pci_addr addr = {0};
	char text[PCI_BDF_LEN + 1] = {0};
	int err;

	err = pci_addr_from_text(bdf, &addr);
	if (err) {
		printf("FAILED: pci_addr_from_text(%s); err(%d)\n", bdf, err);
		return 1;
	}

	err = pci_addr_to_text(&addr, text);
	if (err || strcmp(text, bdf)) {
		printf("FAILED: pci_addr_to_text() for %s returned err(%d) and text(%s)\n", bdf,
		       err, text);
		return 1;
	}

	printf("PASSED: %s\n", bdf);
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += round_trip("0000:00:00.0");
	failed += round_trip("0000:05:00.0");
	failed += round_trip("ffff:ff:1f.7");

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
