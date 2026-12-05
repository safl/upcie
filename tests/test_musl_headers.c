// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The umbrella header, compiled against musl with warnings as errors
 *
 * uPCIe is header-only, so a warning that a C library's macros raise in its
 * code is raised in every program that includes it. tests/meson.build
 * compiles this with zig for x86_64-linux-musl where zig is installed.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

int
main(void)
{
	return 0;
}
