// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie_heap: offset allocator over a range of bytes
 * ==================================================
 *
 * upcie_heap allocates offsets within a range of `size` bytes. The heap has no
 * memory of its own: the block metadata is a malloc'd freelist, and the caller
 * adds an offset to the base of whatever the range describes. dmamem_heap.h
 * allocates device-addressable memory with it.
 * hostmem_hugepage_vaheap.h uses it for memory that only the CPU accesses.
 * cudamem_heap.h and hipmem_heap.h allocate GPU memory with it.
 *
 * The heap is not thread-safe: a caller sharing the heap between threads
 * serialises alloc and free.
 *
 * @file upcie_heap.h
 * @version 0.13.1
 */

#ifndef __UPCIE_HEAP_H
#define __UPCIE_HEAP_H

struct upcie_heap_block {
	size_t offset;
	size_t size;
	int free;
	struct upcie_heap_block *next;
};

struct upcie_heap {
	struct upcie_heap_block *freelist; ///< Head of the freelist (offset-ordered)
	size_t size;                       ///< Size of the range in bytes
	size_t alignment;                  ///< Default allocation alignment in bytes
};

static inline int
upcie_heap_pp(struct upcie_heap *heap)
{
	int wrtn = 0;

	wrtn += printf("upcie_heap:");

	if (!heap) {
		wrtn += printf(" ~\n");
		return 0;
	}

	wrtn += printf("\n");
	wrtn += printf("  size: %zu\n", heap->size);
	wrtn += printf("  alignment: %zu\n", heap->alignment);
	wrtn += printf("  freelist:\n");
	for (struct upcie_heap_block *b = heap->freelist; b; b = b->next) {
		wrtn += printf("  - {offset: %zu, size: %zu, free: %d}\n", b->offset, b->size,
			       b->free);
	}

	return wrtn;
}

/**
 * Initialise a heap over a range of `size` bytes.
 *
 * @param heap The heap to initialise
 * @param size Size of the range in bytes
 * @param alignment Default allocation alignment in bytes; a power of two
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
upcie_heap_init(struct upcie_heap *heap, size_t size, size_t alignment)
{
	struct upcie_heap_block *block;

	if (!heap || !alignment) {
		return -EINVAL;
	}

	memset(heap, 0, sizeof(*heap));
	heap->size = size;
	heap->alignment = alignment;

	block = calloc(1, sizeof(*block));
	if (!block) {
		return -ENOMEM;
	}
	block->offset = 0;
	block->size = size;
	block->free = 1;
	block->next = NULL;

	heap->freelist = block;

	return 0;
}

/**
 * Release the freelist.
 */
static inline void
upcie_heap_term(struct upcie_heap *heap)
{
	struct upcie_heap_block *b;

	if (!heap) {
		return;
	}

	b = heap->freelist;
	while (b) {
		struct upcie_heap_block *next = b->next;
		free(b);
		b = next;
	}

	memset(heap, 0, sizeof(*heap));
}

/**
 * Whether any single element would cross a granule boundary.
 */
static inline int
upcie_heap_layout_tears(size_t start, size_t elem_count, size_t elem_size, size_t granule)
{
	size_t i;

	if (!granule) {
		return 0;
	}

	/* Fits in one granule, or sits on a grid the granule divides evenly. */
	if ((start & (granule - 1)) + (elem_count * elem_size) <= granule) {
		return 0;
	}
	if (!(granule % elem_size) && !(start % elem_size)) {
		return 0;
	}

	for (i = 0; i < elem_count; ++i) {
		const size_t off = (start + (i * elem_size)) & (granule - 1);

		if (off + elem_size > granule) {
			return 1;
		}
	}

	return 0;
}

/**
 * Allocate elem_count elements of elem_size such that no single element
 * crosses a granule boundary. The array itself may span granules.
 *
 * On success, *offset_out is the offset of the array within the range, aligned
 * up to `alignment` bytes.
 *
 * @param heap An initialised heap
 * @param elem_count Number of elements in the array
 * @param elem_size Size of an element in bytes
 * @param alignment A power of two
 * @param granule A power of two, or 0 when the range has no granules
 * @param offset_out Where the offset of the array is stored
 *
 * @return 0 on success; -ENOMEM if the heap is full or fragmented past the
 * requested size; -EINVAL on input error, or when every layout has an element
 * that crosses a granule boundary, which is an element larger than a granule,
 * or an array spanning granules whose element size does not divide one.
 */
static inline int
upcie_heap_alloc_array_aligned(struct upcie_heap *heap, size_t elem_count, size_t elem_size,
			       size_t alignment, size_t granule, size_t *offset_out)
{
	struct upcie_heap_block *b, *fg = NULL, *tail = NULL;
	size_t size;

	if (!heap || !elem_count || !elem_size || !alignment || !offset_out) {
		return -EINVAL;
	}
	if (elem_count > SIZE_MAX / elem_size) {
		return -EINVAL;
	}

	size = elem_count * elem_size;

	/* Raising the alignment is what enforces the promise: on a grid the
	 * granule divides evenly no element can straddle, and failing that the
	 * whole array has to land inside one granule. */
	if (granule) {
		size_t required = alignment;

		if (elem_size > granule) {
			UPCIE_DEBUG("FAILED: elem_size(%zu) exceeds granule(%zu); no contiguity "
				    "beyond a granule can be promised",
				    elem_size, granule);
			return -EINVAL;
		} else if (!(granule % elem_size)) {
			required = elem_size;
		} else if (size <= granule) {
			required = 1;
			while (required < size) {
				required <<= 1;
			}
		} else {
			UPCIE_DEBUG("FAILED: elem_size(%zu) does not divide granule(%zu); an "
				    "array spanning granules would tear",
				    elem_size, granule);
			return -EINVAL;
		}

		if (required > alignment) {
			alignment = required;
		}
	}

	for (b = heap->freelist; b; b = b->next) {
		size_t aligned_offset, front_gap, remaining;

		if (!b->free) {
			continue;
		}

		aligned_offset = (b->offset + alignment - 1) & ~(alignment - 1);
		front_gap = aligned_offset - b->offset;

		if (front_gap > b->size || size > b->size - front_gap) {
			continue;
		}

		remaining = b->size - front_gap - size;

		/* Allocate both before splitting, so a failure leaves the freelist unchanged. */
		if (front_gap) {
			fg = calloc(1, sizeof(*fg));
			if (!fg) {
				return -ENOMEM;
			}
		}
		if (remaining) {
			tail = calloc(1, sizeof(*tail));
			if (!tail) {
				free(fg);
				return -ENOMEM;
			}
		}

		/* Carve off the front gap if any. */
		if (front_gap) {
			fg->offset = b->offset;
			fg->size = front_gap;
			fg->free = 1;
			fg->next = b;
			/* Rewire predecessor into fg. */
			if (heap->freelist == b) {
				heap->freelist = fg;
			} else {
				struct upcie_heap_block *p = heap->freelist;
				while (p->next != b) {
					p = p->next;
				}
				p->next = fg;
			}
			b->offset = aligned_offset;
			b->size -= front_gap;
		}

		/* Carve off the tail if any. */
		if (remaining) {
			tail->offset = b->offset + size;
			tail->size = remaining;
			tail->free = 1;
			tail->next = b->next;
			b->next = tail;
			b->size = size;
		}

		b->free = 0;
		*offset_out = b->offset;

		assert(!upcie_heap_layout_tears(*offset_out, elem_count, elem_size, granule));

		return 0;
	}

	return -ENOMEM;
}

/**
 * Allocate `size` bytes with an explicit alignment.
 *
 * NOTE: The range is allocated as an array of heap-alignment sized elements,
 * so with a granule it may cross granule boundaries. Allocate a range that
 * must stay inside one granule with upcie_heap_alloc_array_aligned() and one
 * element.
 *
 * @return 0 on success; -ENOMEM if the heap is full or fragmented past the
 * requested size; negative errno on input error.
 */
static inline int
upcie_heap_alloc_aligned(struct upcie_heap *heap, size_t size, size_t alignment, size_t granule,
			 size_t *offset_out)
{
	size_t elem_size, elem_count;

	if (!heap || !size || !heap->alignment) {
		return -EINVAL;
	}

	elem_size = heap->alignment;
	elem_count = (size + elem_size - 1) / elem_size;

	return upcie_heap_alloc_array_aligned(heap, elem_count, elem_size, alignment, granule,
					      offset_out);
}

/**
 * Free a previously-allocated range and coalesce with adjacent free blocks.
 */
static inline void
upcie_heap_free(struct upcie_heap *heap, size_t offset)
{
	struct upcie_heap_block *b, *prev = NULL;

	if (!heap) {
		return;
	}

	for (b = heap->freelist; b; prev = b, b = b->next) {
		if (b->offset == offset) {
			break;
		}
	}
	if (!b) {
		UPCIE_DEBUG("FAILED: no block at offset(%zu)", offset);
		return;
	}

	b->free = 1;

	/* Coalesce with the successor if free and contiguous. */
	if (b->next && b->next->free && b->offset + b->size == b->next->offset) {
		struct upcie_heap_block *n = b->next;
		b->size += n->size;
		b->next = n->next;
		free(n);
	}

	/* Coalesce with the predecessor if free and contiguous. */
	if (prev && prev->free && prev->offset + prev->size == b->offset) {
		prev->size += b->size;
		prev->next = b->next;
		free(b);
	}
}

/**
 * Return the sum of the sizes of the heap's allocations
 *
 * For an allocation requested as a number of bytes, the sum includes that number rounded up to a
 * multiple of the heap's default alignment. For an array, the sum includes elem_count * elem_size.
 * The gap before an aligned allocation is a free block, which the sum does not include.
 */
static inline size_t
upcie_heap_used(const struct upcie_heap *heap)
{
	size_t used = 0;

	for (const struct upcie_heap_block *b = heap ? heap->freelist : NULL; b; b = b->next) {
		used += b->free ? 0 : b->size;
	}

	return used;
}

#endif // __UPCIE_HEAP_H
