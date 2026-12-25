// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Allocations that are larger than a hostmem_heap
 * ===============================================
 *
 * An allocation fails with errno ENOMEM and leaves the freelist unchanged when
 * its size plus its alignment is larger than the heap, also when rounding the
 * size up to the page size, or adding the alignment, gives a sum above
 * SIZE_MAX. The memory of the heap comes from aligned_alloc() instead of
 * hugepages.
 */
#include <upcie/upcie.h>

#define HEAP_SIZE (2UL << 20)

static void *
alloc_size(struct hostmem_heap *heap, size_t size, size_t alignment)
{
	return hostmem_heap_block_alloc_aligned(heap, size, alignment);
}

static void *
alloc_pages(struct hostmem_heap *heap, size_t count, size_t alignment)
{
	return hostmem_heap_block_alloc_array_aligned(heap, count, 4096, alignment);
}

int
main(void)
{
	static const struct {
		const char *what;
		void *(*alloc)(struct hostmem_heap *heap, size_t arg, size_t alignment);
		size_t arg;
		size_t alignment;
	} cases[] = {
		{"SIZE_MAX bytes", alloc_size, SIZE_MAX, 4096},
		{"SIZE_MAX - 4094 bytes", alloc_size, SIZE_MAX - 4094, 4096},
		{"SIZE_MAX - 4095 bytes", alloc_size, SIZE_MAX - 4095, 4096},
		{"SIZE_MAX / 4096 pages", alloc_pages, SIZE_MAX / 4096, 4096},
		{"SIZE_MAX / 4096 - 15 pages, aligned to 128K", alloc_pages, SIZE_MAX / 4096 - 15,
		 128 << 10},
		{"a page, aligned to twice the heap", alloc_pages, 1, 2 * HEAP_SIZE},
		{"the whole heap, without room for the block header", alloc_size, HEAP_SIZE, 4096},
	};
	struct hostmem_config config = {
		.pagesize = 4096, .pagesize_shift = 12, .hugepgsz = HEAP_SIZE, .hugepgsz_shift = 21};
	struct hostmem_heap heap = {.config = &config};
	struct hostmem_heap_block *block;
	void *ptr;

	heap.memory.virt = aligned_alloc(HEAP_SIZE, HEAP_SIZE);
	if (!heap.memory.virt) {
		printf("FAILED: aligned_alloc()\n");
		return EXIT_FAILURE;
	}
	heap.memory.size = HEAP_SIZE;

	block = heap.memory.virt;
	block->size = HEAP_SIZE;
	block->free = 1;
	block->next = NULL;
	heap.freelist = block;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		errno = 0;
		ptr = cases[i].alloc(&heap, cases[i].arg, cases[i].alignment);
		if (ptr || (errno != ENOMEM)) {
			printf("FAILED: %s; ptr(%p) errno(%d)\n", cases[i].what, ptr, errno);
			return EXIT_FAILURE;
		}
		if ((heap.freelist != block) || (block->size != HEAP_SIZE) || !block->free ||
		    block->next) {
			printf("FAILED: %s changed the freelist\n", cases[i].what);
			return EXIT_FAILURE;
		}
	}

	ptr = hostmem_heap_block_alloc(&heap, HEAP_SIZE - 4096);
	if (ptr != (char *)heap.memory.virt + 4096) {
		printf("FAILED: the largest allocation that fits; ptr(%p) errno(%d)\n", ptr, errno);
		return EXIT_FAILURE;
	}
	hostmem_heap_block_free(&heap, ptr);
	free(heap.memory.virt);

	printf("PASSED: an allocation larger than the heap fails, the freelist is unchanged\n");
	return EXIT_SUCCESS;
}
