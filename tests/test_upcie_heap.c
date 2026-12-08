// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The offset allocator of upcie_heap.h
 * ====================================
 *
 * The heap allocates offsets and has no memory, so the test checks offsets and
 * the freelist only: allocation order, alignment, coalescing on free, the
 * granule rule and exhaustion.
 */
#include <upcie/upcie.h>

#define PAGE 4096UL
#define GRANULE (4 * PAGE)
#define NBYTES (16 * PAGE)

#define CHECK(cond)                                                               \
	do {                                                                      \
		if (!(cond)) {                                                    \
			printf("FAILED: %s:%d: %s\n", __func__, __LINE__, #cond); \
			return 1;                                                 \
		}                                                                 \
	} while (0)

static size_t
nblocks(struct upcie_heap *heap)
{
	size_t count = 0;

	for (struct upcie_heap_block *b = heap->freelist; b; b = b->next) {
		count++;
	}

	return count;
}

/**
 * Return 1 when the freelist is ordered by offset and covers the range without gap or overlap
 */
static int
covers(struct upcie_heap *heap)
{
	size_t offset = 0;

	for (struct upcie_heap_block *b = heap->freelist; b; b = b->next) {
		if (b->offset != offset) {
			return 0;
		}
		offset += b->size;
	}

	return offset == heap->size;
}

static int
test_init(void)
{
	struct upcie_heap heap;
	size_t off;

	CHECK(upcie_heap_init(NULL, NBYTES, PAGE) == -EINVAL);
	CHECK(upcie_heap_init(&heap, NBYTES, 0) == -EINVAL);

	CHECK(!upcie_heap_init(&heap, NBYTES, PAGE));
	CHECK(heap.size == NBYTES && heap.alignment == PAGE);
	CHECK(nblocks(&heap) == 1 && covers(&heap) && heap.freelist->free);
	CHECK(!upcie_heap_used(&heap) && !upcie_heap_used(NULL));

	CHECK(upcie_heap_alloc_array_aligned(NULL, 1, PAGE, PAGE, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 0, PAGE, PAGE, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 1, 0, PAGE, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 1, PAGE, 0, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 1, PAGE, PAGE, 0, NULL) == -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, SIZE_MAX, 2, PAGE, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_aligned(NULL, PAGE, PAGE, 0, &off) == -EINVAL);
	CHECK(upcie_heap_alloc_aligned(&heap, 0, PAGE, 0, &off) == -EINVAL);
	CHECK(nblocks(&heap) == 1 && heap.freelist->free);

	upcie_heap_term(&heap);
	CHECK(!heap.freelist && !heap.size && !heap.alignment);
	CHECK(upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &off) == -EINVAL);
	upcie_heap_term(NULL);

	printf("PASSED: init, term and invalid arguments\n");
	return 0;
}

static int
test_alloc(void)
{
	struct upcie_heap heap;
	size_t a, b, c;

	CHECK(!upcie_heap_init(&heap, NBYTES, PAGE));

	// A size is rounded up to elements of the default alignment
	CHECK(!upcie_heap_alloc_aligned(&heap, 1, PAGE, 0, &a));
	CHECK(!upcie_heap_alloc_aligned(&heap, PAGE + 1, PAGE, 0, &b));
	CHECK(!upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &c));
	CHECK(a == 0 && b == PAGE && c == 3 * PAGE);
	CHECK(nblocks(&heap) == 4 && covers(&heap));
	CHECK(upcie_heap_used(&heap) == 4 * PAGE);

	// An array is not rounded
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 3, 100, 4, 0, &a));
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, 1, 4, 0, &b));
	CHECK(a == 4 * PAGE && b == 4 * PAGE + 300);
	CHECK(covers(&heap));
	CHECK(upcie_heap_used(&heap) == 4 * PAGE + 301);

	// upcie_heap_used() does not count a free block between allocations
	upcie_heap_free(&heap, c);
	CHECK(upcie_heap_used(&heap) == 3 * PAGE + 301);

	upcie_heap_term(&heap);

	printf("PASSED: allocations are placed first-fit in offset order\n");
	return 0;
}

static int
test_alignment(void)
{
	struct upcie_heap heap;
	size_t a, b, c;

	CHECK(!upcie_heap_init(&heap, NBYTES, 64));

	CHECK(!upcie_heap_alloc_aligned(&heap, 64, 64, 0, &a));
	CHECK(!upcie_heap_alloc_aligned(&heap, 64, 2 * PAGE, 0, &b));
	CHECK(a == 0 && b == 2 * PAGE);
	CHECK(covers(&heap));

	// The gap in front of the aligned allocation stays allocatable
	CHECK(!upcie_heap_alloc_aligned(&heap, 64, 64, 0, &c));
	CHECK(c == 64);
	CHECK(!upcie_heap_alloc_aligned(&heap, 64, 1024, 0, &c));
	CHECK(c == 1024);
	CHECK(covers(&heap));

	// Freeing the aligned allocation and its neighbours coalesces them into one block
	upcie_heap_free(&heap, b);
	upcie_heap_free(&heap, c);
	upcie_heap_free(&heap, 64);
	upcie_heap_free(&heap, a);
	CHECK(nblocks(&heap) == 1 && covers(&heap) && heap.freelist->free);

	upcie_heap_term(&heap);

	printf("PASSED: an allocation is aligned, and the gap in front of it is reused\n");
	return 0;
}

static int
test_coalescing(void)
{
	struct upcie_heap heap;
	size_t off[4], whole;

	CHECK(!upcie_heap_init(&heap, 4 * PAGE, PAGE));
	for (int i = 0; i < 4; ++i) {
		CHECK(!upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &off[i]));
		CHECK(off[i] == i * PAGE);
	}
	CHECK(nblocks(&heap) == 4);

	// A freed block coalesces with its free predecessor
	upcie_heap_free(&heap, off[0]);
	upcie_heap_free(&heap, off[1]);
	CHECK(nblocks(&heap) == 3 && covers(&heap));
	CHECK(heap.freelist->free && heap.freelist->size == 2 * PAGE);

	// A freed block coalesces with its free successor
	upcie_heap_free(&heap, off[3]);
	CHECK(nblocks(&heap) == 3 && covers(&heap));
	upcie_heap_free(&heap, off[2]);
	CHECK(nblocks(&heap) == 1 && covers(&heap));
	CHECK(heap.freelist->free && heap.freelist->size == 4 * PAGE);

	CHECK(!upcie_heap_alloc_aligned(&heap, 4 * PAGE, PAGE, 0, &whole));
	CHECK(whole == 0);

	// A freed block coalesces with both free neighbours at once
	upcie_heap_free(&heap, whole);
	for (int i = 0; i < 4; ++i) {
		CHECK(!upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &off[i]));
	}
	upcie_heap_free(&heap, off[0]);
	upcie_heap_free(&heap, off[2]);
	CHECK(nblocks(&heap) == 4);
	upcie_heap_free(&heap, off[1]);
	CHECK(nblocks(&heap) == 2 && covers(&heap));
	CHECK(heap.freelist->free && heap.freelist->size == 3 * PAGE);

	// An offset that is not the start of a block frees nothing
	upcie_heap_free(&heap, off[3] + 8);
	upcie_heap_free(NULL, 0);
	CHECK(nblocks(&heap) == 2 && !heap.freelist->next->free);

	upcie_heap_term(&heap);

	printf("PASSED: free coalesces with the predecessor and with the successor\n");
	return 0;
}

static int
straddles(size_t offset, size_t nbytes)
{
	return ((offset & (GRANULE - 1)) + nbytes) > GRANULE;
}

static int
test_granule(void)
{
	struct upcie_heap heap;
	size_t off, pad;

	CHECK(!upcie_heap_init(&heap, NBYTES, PAGE));

	// An element larger than a granule fails, and so does an array that spans granules while
	// its element size does not divide one
	CHECK(upcie_heap_alloc_array_aligned(&heap, 1, GRANULE + PAGE, PAGE, GRANULE, &off) ==
	      -EINVAL);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 2, 3 * PAGE, PAGE, GRANULE, &off) == -EINVAL);
	CHECK(nblocks(&heap) == 1);

	// An element of one granule fits, and an element may end on a granule boundary
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, GRANULE, PAGE, GRANULE, &off));
	CHECK(!(off % GRANULE));
	upcie_heap_free(&heap, off);
	CHECK(!upcie_heap_layout_tears(PAGE, 2, 3 * PAGE, GRANULE));

	// One element of 3 pages after 2 allocated pages would cross a granule at page alignment
	CHECK(!upcie_heap_alloc_aligned(&heap, 2 * PAGE, PAGE, GRANULE, &pad));
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, 3 * PAGE, PAGE, GRANULE, &off));
	CHECK(off == GRANULE && !straddles(off, 3 * PAGE));
	upcie_heap_free(&heap, off);

	// Without a granule the same request is placed at its page alignment
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, 3 * PAGE, PAGE, 0, &off));
	CHECK(off == 2 * PAGE && straddles(off, 3 * PAGE));
	upcie_heap_free(&heap, off);

	// An array may span granules when its element size divides one; the heap raises the
	// alignment to the element size, so that no element crosses a granule boundary
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, 64, 64, GRANULE, &pad));
	CHECK(pad == 2 * PAGE);
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 6, 2 * PAGE, 64, GRANULE, &off));
	CHECK(off == GRANULE);
	for (size_t i = 0; i < 6; ++i) {
		CHECK(!straddles(off + i * 2 * PAGE, 2 * PAGE));
	}
	CHECK(!upcie_heap_layout_tears(off, 6, 2 * PAGE, GRANULE));
	CHECK(upcie_heap_layout_tears(off + PAGE, 6, 2 * PAGE, GRANULE));
	CHECK(!upcie_heap_layout_tears(off + PAGE, 6, 2 * PAGE, 0));
	CHECK(covers(&heap));

	// An element as large as the range, which only a heap without granules allocates
	upcie_heap_term(&heap);
	CHECK(!upcie_heap_init(&heap, NBYTES, PAGE));
	CHECK(!upcie_heap_alloc_array_aligned(&heap, 1, NBYTES, PAGE, 0, &off));
	CHECK(off == 0);

	upcie_heap_term(&heap);

	printf("PASSED: no element crosses a granule, and with granule 0 an element may cross\n");
	return 0;
}

static int
test_exhaustion(void)
{
	struct upcie_heap heap;
	size_t off[NBYTES / PAGE], extra;

	CHECK(!upcie_heap_init(&heap, NBYTES, PAGE));

	CHECK(upcie_heap_alloc_aligned(&heap, NBYTES + 1, PAGE, 0, &extra) == -ENOMEM);
	for (size_t i = 0; i < NBYTES / PAGE; ++i) {
		CHECK(!upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &off[i]));
		CHECK(off[i] == i * PAGE);
	}
	CHECK(upcie_heap_alloc_aligned(&heap, 1, PAGE, 0, &extra) == -ENOMEM);
	CHECK(upcie_heap_alloc_array_aligned(&heap, 1, 1, 1, 0, &extra) == -ENOMEM);

	// An allocation of two pages does not fit in two free pages that are not adjacent
	upcie_heap_free(&heap, off[3]);
	upcie_heap_free(&heap, off[5]);
	CHECK(upcie_heap_alloc_aligned(&heap, 2 * PAGE, PAGE, 0, &extra) == -ENOMEM);
	CHECK(!upcie_heap_alloc_aligned(&heap, PAGE, PAGE, 0, &extra));
	CHECK(extra == off[3]);

	// The free page at 5 pages is not aligned to 8 pages, so the allocation fails
	CHECK(upcie_heap_alloc_aligned(&heap, PAGE, 8 * PAGE, 0, &extra) == -ENOMEM);
	CHECK(covers(&heap));

	upcie_heap_term(&heap);

	printf("PASSED: a full or fragmented heap returns -ENOMEM\n");
	return 0;
}

int
main(void)
{
	if (test_init() || test_alloc() || test_alignment() || test_coalescing() ||
	    test_granule() || test_exhaustion()) {
		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}
