// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The umbrella header, compiled against musl with warnings as errors
 *
 * uPCIe is header-only, so a warning from the expansion of a C library's macro
 * in the uPCIe headers occurs in every program that includes the headers.
 * tests/meson.build compiles test_musl_headers.c with zig for x86_64-linux-musl
 * where zig is installed.
 */
#include <upcie/upcie.h>

int
main(void)
{
	return 0;
}
