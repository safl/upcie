// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_heap: sub-allocator over a dmamem range
 * ==============================================
 *
 * A minimal offset-space allocator over the (base_iova, size) window of a
 * dmamem; the allocator is the one of upcie_heap.h. Block metadata lives
 * out-of-band in host memory (a malloc'd freelist), not embedded in the
 * dmamem range itself, so the same allocator works for backings that are not
 * CPU-mappable (VRAM, MMIO).
 *
 * Convenience accessors return the CPU VA of an allocation when
 * available (memfd backing) and always return the IOVA (all backings).
 *
 * Not thread-safe: a caller sharing the heap between threads serialises alloc
 * and free.
 *
 * @file dmamem_heap.h
 * @version 0.13.1
 */

#include <upcie/upcie_heap.h>

struct dmamem_heap {
	struct dmamem *dmem;     ///< Not owned; caller owns lifetime
	struct upcie_heap uheap; ///< Allocator of offsets into dmem
};

static inline int
dmamem_heap_pp(struct dmamem_heap *heap)
{
	int wrtn = 0;

	wrtn += printf("dmamem_heap:");

	if (!heap) {
		wrtn += printf(" ~\n");
		return 0;
	}

	wrtn += printf("\n");
	wrtn += printf("  alignment: %zu\n", heap->uheap.alignment);
	wrtn += printf("  freelist:\n");
	for (struct upcie_heap_block *b = heap->uheap.freelist; b; b = b->next) {
		wrtn += printf("  - {offset: %zu, size: %zu, free: %d}\n", b->offset, b->size,
			       b->free);
	}

	return wrtn;
}

/**
 * Initialise a heap over the given dmamem.
 *
 * The dmamem must already be constructed and mapped. The heap does not
 * take ownership of dmem; the caller's dmamem_destroy is what releases
 * the memory.
 */
static inline int
dmamem_heap_init(struct dmamem_heap *heap, struct dmamem *dmem, size_t alignment)
{
	if (!heap || !dmem || !alignment) {
		return -EINVAL;
	}

	memset(heap, 0, sizeof(*heap));
	heap->dmem = dmem;

	return upcie_heap_init(&heap->uheap, dmem->size, alignment);
}

/**
 * Release the freelist. The underlying dmamem is not touched.
 */
static inline void
dmamem_heap_term(struct dmamem_heap *heap)
{
	if (!heap) {
		return;
	}

	upcie_heap_term(&heap->uheap);
	memset(heap, 0, sizeof(*heap));
}

/**
 * The default alignment of the heap, as given to dmamem_heap_init(), or 0 for
 * no heap or a terminated one.
 *
 * dmamem_heap_alloc() and dmamem_heap_alloc_array() align to it, and
 * dmamem_heap_alloc() rounds a size up to a multiple of it.
 */
static inline size_t
dmamem_heap_alignment(const struct dmamem_heap *heap)
{
	return heap ? heap->uheap.alignment : 0;
}

/**
 * The span within which the heap can promise contiguous DMA addresses, or 0
 * when the whole dmamem is one contiguous range.
 */
static inline size_t
dmamem_heap_granule(struct dmamem_heap *heap)
{
	if (!heap || !heap->dmem || DMAMEM_XLATE_LUT != heap->dmem->translator) {
		return 0;
	}

	return heap->dmem->registry.gran_mask + 1;
}

/**
 * Whether any single element would cross a granule boundary.
 */
static inline int
dmamem_heap_layout_tears(size_t start, size_t elem_count, size_t elem_size, size_t granule)
{
	return upcie_heap_layout_tears(start, elem_count, elem_size, granule);
}

/**
 * Allocate elem_count elements of elem_size such that no single element
 * crosses a granule boundary. The array itself may span granules.
 *
 * Ask for one element to get a region contiguous in device addresses.
 *
 * @return 0 on success; -ENOMEM if the heap is full or fragmented past the
 * requested size; -EINVAL on input error, or when the promise is impossible,
 * which is an element larger than a granule, or an array spanning granules
 * whose element size does not divide one.
 */
static inline int
dmamem_heap_alloc_array_aligned(struct dmamem_heap *heap, size_t elem_count, size_t elem_size,
				size_t alignment, size_t *offset_out)
{
	if (!heap) {
		return -EINVAL;
	}

	return upcie_heap_alloc_array_aligned(&heap->uheap, elem_count, elem_size, alignment,
					      dmamem_heap_granule(heap), offset_out);
}

/**
 * Allocate an array using the heap's default alignment.
 *
 * @return As dmamem_heap_alloc_array_aligned(), and -EINVAL for no heap.
 */
static inline int
dmamem_heap_alloc_array(struct dmamem_heap *heap, size_t elem_count, size_t elem_size,
			size_t *offset_out)
{
	if (!heap) {
		return -EINVAL;
	}

	return dmamem_heap_alloc_array_aligned(heap, elem_count, elem_size, heap->uheap.alignment,
					       offset_out);
}

/**
 * Allocate a sub-range of the heap with an explicit alignment.
 *
 * On success, *offset_out is the offset of the allocation within the
 * dmamem, aligned up to `alignment` bytes.
 *
 * NOTE: The range is taken as an array of heap-alignment sized elements, so it
 * may cross granule boundaries and is not necessarily contiguous in device
 * addresses. Memory a device walks from a single base must come from
 * dmamem_heap_alloc_array_aligned() instead.
 *
 * @return 0 on success; -ENOMEM if the heap is full or fragmented past
 * the requested size; negative errno on input error.
 */
static inline int
dmamem_heap_alloc_aligned(struct dmamem_heap *heap, size_t size, size_t alignment,
			  size_t *offset_out)
{
	if (!heap) {
		return -EINVAL;
	}

	return upcie_heap_alloc_aligned(&heap->uheap, size, alignment, dmamem_heap_granule(heap),
					offset_out);
}

/**
 * Allocate a sub-range of the heap using the heap's default alignment.
 *
 * @return 0 on success; -ENOMEM if the heap is full or fragmented past
 * the requested size; negative errno on input error, among them -EINVAL for no
 * heap.
 */
static inline int
dmamem_heap_alloc(struct dmamem_heap *heap, size_t size, size_t *offset_out)
{
	if (!heap) {
		return -EINVAL;
	}

	return dmamem_heap_alloc_aligned(heap, size, heap->uheap.alignment, offset_out);
}

/**
 * Free a previously-allocated range and coalesce with adjacent free blocks.
 */
static inline void
dmamem_heap_free(struct dmamem_heap *heap, size_t offset)
{
	if (!heap) {
		return;
	}

	upcie_heap_free(&heap->uheap, offset);
}

/**
 * Return the sum of the sizes of the heap's allocations
 *
 * For an allocation requested as a number of bytes, the sum holds that number rounded up to a
 * multiple of the heap's default alignment. For an array, the sum holds elem_count * elem_size.
 * The gap that an alignment leaves in front of an allocation is a free block and is not counted.
 */
static inline size_t
dmamem_heap_used(const struct dmamem_heap *heap)
{
	return heap ? upcie_heap_used(&heap->uheap) : 0;
}

/**
 * Return the address of an allocation in the space the dmamem describes.
 *
 * A CPU pointer for host-backed dmamems, a device pointer for GPU-backed
 * ones; dereference only when dmem->cpu_va is set.
 */
static inline void *
dmamem_heap_at_va(struct dmamem_heap *heap, size_t offset)
{
	if (!heap || !heap->dmem || !heap->dmem->base_va) {
		return NULL;
	}
	return (char *)heap->dmem->base_va + offset;
}

/**
 * Return the IOVA of an allocation.
 *
 * Delegates to dmamem_offset_to_iova so the LUT translator resolves
 * correctly. In the arithmetic case this remains base_iova + offset.
 *
 * @return The IOVA, or 0 for no heap or a heap without a dmamem, as after
 * dmamem_heap_term().
 */
static inline uint64_t
dmamem_heap_at_iova(struct dmamem_heap *heap, size_t offset)
{
	if (!heap || !heap->dmem) {
		return 0;
	}

	return dmamem_offset_to_iova(heap->dmem, offset);
}
