// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The umbrella header after a libc header, without _GNU_SOURCE
 *
 * upcie/upcie.h defines _GNU_SOURCE, but in a consumer that includes a libc
 * header first, <features.h> has already set the libc feature macros without
 * _GNU_SOURCE. tests/meson.build builds test_libc_header_first.c with
 * -std=gnu11, as gcc and clang default to a GNU dialect of C.
 */
#include <stdio.h>

#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

int
main(void)
{
	return 0;
}
