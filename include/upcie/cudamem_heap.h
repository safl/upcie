// SPDX-License-Identifier: BSD-3-Clause

/**
 * Heap-based memory allocator backed by the CUDA driver
 * =====================================================
 *
 * This heap implementation uses the CUDA driver to pre-allocate memory and
 * the dma-buf interface to get the physical addresses.
 *
 * EXPERIMENTAL dependency: the physical addresses come from the out-of-tree
 * dmabuf-import DKMS module, see <upcie/experimental/dmabuf_import.h>.
 *
 * While the heap memory is allocated on the GPU, the freelist is maintained in
 * host memory. This avoids segfaults at the cost of slower alloc/free.
 *
 * Caveat: Hardware requirements
 * -----------------------------
 * This requires a GPU with support for PCIe P2P DMA and a large BAR1 memory
 * region. To find the size of the BAR1 memory run:
 *
 *	nvidia-smi -q -d memory
 *
 * @file cudamem_heap.h
 * @version 0.13.1
 */

#include <upcie/upcie_heap.h>

/**
 * A pre-allocated heap providing memory for a buffer-allocator
 */
struct cudamem_heap {
	uint64_t vaddr;				///< Virtual address of the beginning of the heap (stored as integer to avoid segfaults)
	struct upcie_heap uheap;		///< Allocator of offsets from vaddr
	struct dmabuf dmabuf;			///< Representation of a dma-buf
	struct cudamem_config *config;		///< Device memory configuration (page sizes)
	size_t size;				///< Size of the heap
	size_t nphys;				///< Number of device pages backing 'memory' (size / config->device_pagesize)
	uint64_t *phys_lut;			///< An array of physical addresses; one for each device page in 'memory'
};

/**
 * Print information about the given heap and each block in its freelist
 */
static inline int
cudamem_heap_pp(struct cudamem_heap *heap)
{
	int wrtn = 0;

	wrtn += printf("cudamem_heap:");

	if (!heap) {
		wrtn += printf(" ~\n");
		return 0;
	}

	wrtn += printf("\n");

	wrtn += printf("  size: '%zu'\n", heap->size);
	wrtn += printf("  pagesize: '%d'\n", heap->config->pagesize);
	wrtn += printf("  device_pagesize: '%d'\n", heap->config->device_pagesize);
	wrtn += printf("  nphys: '%zu'\n", heap->nphys);
	wrtn += printf("  phys:\n");
	for (size_t i = 0; i < heap->nphys; ++i) {
		wrtn += printf("  - 0x%" PRIx64 "\n", heap->phys_lut[i]);
	}

	wrtn += upcie_heap_pp(&heap->uheap);

	return wrtn;
}

/**
 * Terminate the given heap, freeing the underlying memory and emptying the freelist
 */
static inline void
cudamem_heap_term(struct cudamem_heap *heap)
{
	if (!heap) {
		return;
	}

	dmabuf_import_detach(&heap->dmabuf);
	upcie_heap_term(&heap->uheap);
	free(heap->phys_lut);
	cuMemFree((CUdeviceptr)heap->vaddr);
}


/**
 * Initialize the given heap
 *
 * - Pre-allocate a va-space of 'size' bytes backend by GPU page(s)
 * - Setup the LUT / physical address for the va-space
 *
 * NOTE: Set up CUDA Driver (cuInit()) and CUDA Context (cuCtxCreate())
 * before calling this function.
 *
 * NOTE: 'config' must remain valid for the lifetime of 'heap'.
 *
 */
static inline int
cudamem_heap_init(struct cudamem_heap *heap, size_t size, struct cudamem_config *config)
{
	CUdeviceptr vaddr;
	int dmabuf_fd = -1, err;

	if (!heap || !config) {
		return -EINVAL;
	}

	memset(heap, 0, sizeof(*heap));
	heap->config = config;

	err = cuMemAlloc(&vaddr, size);
	if (err) {
		UPCIE_DEBUG("FAILED: cuMemAlloc(heap), err: %d", err);
		return err;
	}

	err = cuMemGetHandleForAddressRange(&dmabuf_fd, vaddr, size, CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0);
	if (err) {
		UPCIE_DEBUG("FAILED: cuMemGetHandleForAddressRange(heap), err: %d", err);
		goto error;
	}

	heap->vaddr = (uint64_t) vaddr;
	heap->size = size;

	err = upcie_heap_init(&heap->uheap, size, config->pagesize);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_heap_init(), err: %d", err);
		goto error;
	}

	/* NOTE: EXPERIMENTAL dependency, see <upcie/experimental/dmabuf_import.h> */
	err = dmabuf_import_attach(dmabuf_fd, &heap->dmabuf);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_import_attach(), err: %d", err);
		goto error;
	}

	// Setup the LUT at device page granularity, matching the dma-buf page size
	heap->nphys = heap->size / heap->config->device_pagesize;
	heap->phys_lut = calloc(heap->nphys, sizeof(uint64_t));
	if (!heap->phys_lut) {
		err = -errno;
		UPCIE_DEBUG("FAILED: calloc(phys_lut), errno: %d", err);
		goto error_after_attach;
	}

	err = dmabuf_get_lut(&heap->dmabuf, heap->nphys, heap->phys_lut, heap->config->device_pagesize);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_get_lut(), err: %d", err);
		goto error_after_attach;
	}

	return 0;

error_after_attach:
	dmabuf_import_detach(&heap->dmabuf);
	upcie_heap_term(&heap->uheap);
	free(heap->phys_lut);
	cuMemFree(vaddr);
	return err;
error:
	upcie_heap_term(&heap->uheap);
	free(heap->phys_lut);
	if (dmabuf_fd >= 0) {
		close(dmabuf_fd);
	}
	cuMemFree(vaddr);
	return err;
}

/**
 * Free a block allocated on the given heap
 *
 * @param heap The heap that returned `ptr`
 * @param ptr A pointer that an allocator of this heap returned, or NULL
 */
static inline void
cudamem_heap_block_free(struct cudamem_heap *heap, void *ptr)
{
	if (!ptr) {
		return;
	}

	upcie_heap_free(&heap->uheap, (uint64_t)ptr - heap->vaddr);
}

/**
 * Allocate an array of elements on the given heap with a custom alignment
 *
 * No element crosses a device page boundary; the array may span device pages.
 *
 * @param heap An initialised heap
 * @param elem_count Number of elements in the array
 * @param elem_size Size of an element in bytes, at most config->device_pagesize
 * @param alignment A power of two; the offset of the array from the beginning
 * of the heap is a multiple of it
 *
 * @return On success, a device pointer to the array. On error, NULL is returned
 * and errno set: ENOMEM when no free block has room for the array, EINVAL on
 * input error, which includes an array larger than a device page whose element
 * size does not divide the device page size.
 */
static inline void *
cudamem_heap_block_alloc_array_aligned(struct cudamem_heap *heap, size_t elem_count,
				       size_t elem_size, size_t alignment)
{
	size_t offset;
	int err;

	err = upcie_heap_alloc_array_aligned(&heap->uheap, elem_count, elem_size, alignment,
					     heap->config->device_pagesize, &offset);
	if (err) {
		errno = -err;
		return NULL;
	}

	return (void *)(heap->vaddr + offset);
}

/**
 * Allocate an array of elements on the given heap aligned to the host page size
 *
 * @return As cudamem_heap_block_alloc_array_aligned().
 */
static inline void *
cudamem_heap_block_alloc_array(struct cudamem_heap *heap, size_t elem_count, size_t elem_size)
{
	return cudamem_heap_block_alloc_array_aligned(heap, elem_count, elem_size,
						      heap->config->pagesize);
}

/**
 * Allocate a block on the given heap with a custom alignment
 *
 * The block is `size` rounded up to a multiple of the host page size, and it
 * may span device pages.
 *
 * @return As cudamem_heap_block_alloc_array_aligned().
 */
static inline void *
cudamem_heap_block_alloc_aligned(struct cudamem_heap *heap, size_t size, size_t alignment)
{
	size_t offset;
	int err;

	err = upcie_heap_alloc_aligned(&heap->uheap, size, alignment,
				       heap->config->device_pagesize, &offset);
	if (err) {
		errno = -err;
		return NULL;
	}

	return (void *)(heap->vaddr + offset);
}

/**
 * Allocate a block on the given heap aligned to the host page size (4KB)
 *
 * @return As cudamem_heap_block_alloc_array_aligned().
 */
static inline void *
cudamem_heap_block_alloc(struct cudamem_heap *heap, size_t size)
{
	return cudamem_heap_block_alloc_aligned(heap, size, heap->config->pagesize);
}

/**
 * Test whether a virtual address falls inside the given heap's range.
 *
 * @return 1 if `virt` is inside the heap, 0 otherwise.
 */
static inline int
cudamem_heap_contains(struct cudamem_heap *heap, void *virt)
{
	uint64_t vaddr = (uint64_t)virt;

	return heap && vaddr >= heap->vaddr && vaddr < heap->vaddr + heap->size;
}

/**
 * Calculate the physical address of a block on the given heap
 */
static inline int
cudamem_heap_block_virt_to_phys(struct cudamem_heap *heap, void *virt, uint64_t *phys)
{
	size_t offset, page_idx, in_page_offset;
	uint64_t vaddr = (uint64_t) virt;

	if (!heap || !heap->phys_lut || !virt || !phys) {
		return -EINVAL;
	}

	if (vaddr < heap->vaddr || vaddr >= heap->vaddr + heap->size) {
		return -EINVAL;
	}

	// Compute byte offset from base of heap
	offset = vaddr - heap->vaddr;

	// Determine which page this address falls into
	page_idx = offset / heap->config->device_pagesize;

	if (page_idx >= heap->nphys) {
		return -EINVAL;
	}

	// Offset within that page
	in_page_offset = offset % heap->config->device_pagesize;

	*phys = heap->phys_lut[page_idx] + in_page_offset;

	return 0;
}

/**
 * Calculate the physical address of a block on the given heap
 *
 * Same as cudamem_heap_block_virt_to_phys() but without any error-handling, thus return the phys
 * address instead of error
 */
static inline uint64_t
cudamem_heap_block_vtp(struct cudamem_heap *heap, void *virt)
{
	size_t offset, page_idx, in_page_offset;
	uint64_t vaddr = (uint64_t) virt;

	// Compute byte offset from base of heap
	offset = vaddr - heap->vaddr;

	// Determine which page this address falls into
	page_idx = offset >> heap->config->device_pagesize_shift;
	assert(page_idx < heap->nphys);

	// Offset within that page
	in_page_offset = offset & (heap->config->device_pagesize - 1);

	return heap->phys_lut[page_idx] + in_page_offset;
}
