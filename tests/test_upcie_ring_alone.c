// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Include upcie_ring.h on its own, as a program that uses only the ring does,
 * and then upcie/upcie.h, whose definitions it must agree with
 */
#define _GNU_SOURCE
#include <upcie/upcie_ring.h>
#include <stdio.h>

static int
ring_alone(void)
{
	struct upcie_ring ring = {0};

	return (upcie_ring_room(ring.prod.tail, ring.cons.completed, 8) == 8) ? 0 : 1;
}

#include <upcie/upcie.h>

int
main(void)
{
	int err = ring_alone();

	printf("%s 1 - upcie_ring.h alone, then upcie/upcie.h\n1..1\n", err ? "not ok" : "ok");
	return err;
}
