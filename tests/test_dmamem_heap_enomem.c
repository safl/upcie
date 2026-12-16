// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_heap_alloc_array_aligned() when an allocation fails
 * ==========================================================
 *
 * An allocation that splits a free block into a front gap, the allocation and a tail needs two
 * calloc() calls. When either fails, dmamem_heap_alloc_array_aligned() must return -ENOMEM and
 * leave the freelist as it was, so that freeing every allocation leaves one free block that
 * covers the dmamem, and must free the block that the first calloc() returned. The test defines
 * calloc and free as macros after the libc headers and before the uPCIe headers, so that only the
 * uPCIe headers call counting_calloc() and counting_free(). The test needs no device.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int calloc_fails_in = -1; ///< calloc() calls that succeed before one fails; -1: none fails
static int nlive;                 ///< blocks from counting_calloc() not passed to counting_free()

static void *
counting_calloc(size_t nmemb, size_t size)
{
	if ((calloc_fails_in >= 0) && (calloc_fails_in-- == 0)) {
		errno = ENOMEM;
		return NULL;
	}

	void *ptr = calloc(nmemb, size);

	nlive += (ptr != NULL);
	return ptr;
}

static void
counting_free(void *ptr)
{
	nlive -= (ptr != NULL);
	free(ptr);
}

#define calloc counting_calloc
#define free counting_free
#include <upcie/upcie.h>
#undef calloc
#undef free

#define DMEM_SIZE (1024UL * 1024)

/**
 * Fail the given calloc() of an allocation with a front gap and a tail, then check that the
 * failed allocation left the heap as it was
 */
static int
alloc_fails_at(int nth, const char *which)
{
	struct dmamem_heap heap;
	struct dmamem dmem;
	size_t first, off = 0;
	int err;

	memset(&dmem, 0, sizeof(dmem));
	dmem.size = DMEM_SIZE;
	dmem.translator = DMAMEM_XLATE_ARITHMETIC;
	if (dmamem_heap_init(&heap, &dmem, 4096) ||
	    dmamem_heap_alloc_array_aligned(&heap, 1, 100, 1, &first)) {
		printf("FAILED: setting up the heap\n");
		return 1;
	}

	// The free block starts at 100, so an alignment of 4096 leaves a front gap and a tail
	calloc_fails_in = nth;
	err = dmamem_heap_alloc_array_aligned(&heap, 1, 4096, 4096, &off);
	calloc_fails_in = -1;
	if (err != -ENOMEM) {
		printf("FAILED: calloc() of the %s failed; err(%d)\n", which, err);
		dmamem_heap_term(&heap);
		return 1;
	}

	dmamem_heap_free(&heap, first);
	err = dmamem_heap_alloc_array_aligned(&heap, 1, DMEM_SIZE, 1, &off);
	dmamem_heap_term(&heap);
	if (err || off) {
		printf("FAILED: after calloc() of the %s failed and all blocks were freed, an "
		       "allocation of the whole dmamem returned err(%d) offset(%zu)\n",
		       which, err, off);
		return 1;
	}
	if (nlive) {
		printf("FAILED: after calloc() of the %s failed and dmamem_heap_term(), the "
		       "number of blocks from calloc() not freed is %d\n",
		       which, nlive);
		return 1;
	}

	printf("PASSED: calloc() of the %s failing leaves the freelist as it was\n", which);
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += alloc_fails_at(0, "front gap");
	failed += alloc_fails_at(1, "tail");

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
