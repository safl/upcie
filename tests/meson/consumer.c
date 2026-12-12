// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

// A consumer of uPCIe through dependency('upcie'): the umbrella header compiles, also after a libc
// header and without _GNU_SOURCE
#include <stdio.h>

#include <upcie/upcie.h>

int
main(void)
{
	return 0;
}
