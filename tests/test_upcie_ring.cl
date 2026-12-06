// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Compile upcie_ring.h as OpenCL C, as a kernel that includes it on its own
 * does; the header's static asserts check the layout in OpenCL C
 */
#include <upcie/upcie_ring.h>

kernel void
ring_take_one(global struct upcie_ring_prod *prod, global struct upcie_ring_cons *cons,
	      global const ulong *slots, global ulong *out)
{
	ulong tail = prod->tail;

	if (cons->completed < tail) {
		out[0] = slots[cons->completed & 63];
		cons->completed += 1;
	}
}
