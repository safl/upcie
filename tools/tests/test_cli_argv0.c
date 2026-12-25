// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

#include <stdio.h>

int
main(int argc, char **argv)
{
	(void)argc;

	return puts(argv[0]) < 0;
}
