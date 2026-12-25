// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * hostmem_hugepage_vaheap: heap of hugepages for memory that no device accesses
 * ======================================================================
 *
 * A heap over hugepages from hostmem_hugepage_alloc(), for buffers that are
 * used by their virtual address only: by the CPU, or by a kernel interface
 * whose arguments are virtual addresses, such as io_uring. The heap has no
 * physical or device addresses, so it works without CAP_SYS_ADMIN, and it is
 * not a dmamem. Memory that a device reads or writes is a dmamem, allocated
 * on other hugepages with dmamem_from_hostmem_registry() and dmamem_heap.h.
 *
 * - hostmem_hugepage_vaheap_init() / hostmem_hugepage_vaheap_term()
 * - hostmem_hugepage_vaheap_alloc() / hostmem_hugepage_vaheap_alloc_aligned() /
 * hostmem_hugepage_vaheap_alloc_array()
 * - hostmem_hugepage_vaheap_free()
 * - hostmem_hugepage_vaheap_used()
 *
 * The allocators return a pointer, or NULL with errno set, as malloc() does.
 * The memory of an allocation is not zeroed, except that the hugepages are
 * zeroed when the heap is initialised. The allocator is the one of
 * upcie_heap.h, so the block metadata is stored outside the hugepages.
 *
 * The heap is not thread-safe: a caller sharing the heap between threads
 * serialises alloc and free.
 *
 * @file hostmem_hugepage_vaheap.h
 * @version 0.13.1
 */

#include <upcie/upcie_heap.h>

struct hostmem_hugepage_vaheap {
	struct hostmem_hugepage memory; ///< Owned; without physical addresses
	struct upcie_heap heap;         ///< Allocator of offsets into memory
};

static inline int
hostmem_hugepage_vaheap_pp(struct hostmem_hugepage_vaheap *vaheap)
{
	int wrtn = 0;

	wrtn += printf("hostmem_hugepage_vaheap:");

	if (!vaheap) {
		wrtn += printf(" ~\n");
		return 0;
	}

	wrtn += printf("\n");
	wrtn += printf("  virt: %p\n", vaheap->memory.virt);
	wrtn += printf("  size: %zu\n", vaheap->memory.size);
	wrtn += upcie_heap_pp(&vaheap->heap);

	return wrtn;
}

/**
 * Release the hugepages of the heap and its freelist.
 *
 * Every pointer the heap returned is invalid afterwards.
 */
static inline void
hostmem_hugepage_vaheap_term(struct hostmem_hugepage_vaheap *vaheap)
{
	if (!vaheap) {
		return;
	}

	upcie_heap_term(&vaheap->heap);
	hostmem_hugepage_free(&vaheap->memory);
	memset(vaheap, 0, sizeof(*vaheap));
}

/**
 * Initialise a heap over `size` bytes of hugepages.
 *
 * The default alignment of an allocation is config->pagesize.
 *
 * @param vaheap The heap to initialise
 * @param size A multiple of config->hugepgsz
 * @param config The hugepage configuration; the heap stores the pointer, so it
 * must stay valid until hostmem_hugepage_vaheap_term()
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
hostmem_hugepage_vaheap_init(struct hostmem_hugepage_vaheap *vaheap, size_t size,
			     struct hostmem_config *config)
{
	int err;

	if (!vaheap || !config) {
		return -EINVAL;
	}

	memset(vaheap, 0, sizeof(*vaheap));

	err = hostmem_hugepage_alloc(size, &vaheap->memory, config);
	if (err) {
		UPCIE_DEBUG("FAILED: hostmem_hugepage_alloc(); err(%d)", err);
		memset(vaheap, 0, sizeof(*vaheap));
		return err;
	}

	// With CAP_SYS_ADMIN, hostmem_hugepage_alloc() looks the physical addresses up
	free(vaheap->memory.phys_lut);
	vaheap->memory.phys_lut = NULL;
	vaheap->memory.nphys = 0;
	vaheap->memory.phys = 0;

	err = upcie_heap_init(&vaheap->heap, size, config->pagesize);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_heap_init(); err(%d)", err);
		hostmem_hugepage_vaheap_term(vaheap);
		return err;
	}

	return 0;
}

/**
 * Allocate `size` bytes at an address that is a multiple of `alignment`.
 *
 * The allocation is `size` rounded up to a multiple of config->pagesize.
 *
 * @param vaheap An initialised heap
 * @param size Number of bytes to allocate
 * @param alignment A power of two, at most config->hugepgsz, which is the
 * alignment of the hugepages themselves
 *
 * @return On success, a pointer to the memory. On error, NULL is returned and
 * errno set: ENOMEM when no free block has room for `size` bytes at the
 * alignment, EINVAL on input error, which includes an alignment above
 * config->hugepgsz and a heap that is not initialised.
 */
static inline void *
hostmem_hugepage_vaheap_alloc_aligned(struct hostmem_hugepage_vaheap *vaheap, size_t size,
				      size_t alignment)
{
	size_t offset;
	int err;

	if (!vaheap || !alignment || (alignment & (alignment - 1))) {
		errno = EINVAL;
		return NULL;
	}
	if (!vaheap->memory.config || (alignment > (size_t)vaheap->memory.config->hugepgsz)) {
		errno = EINVAL;
		return NULL;
	}

	err = upcie_heap_alloc_aligned(&vaheap->heap, size, alignment, 0, &offset);
	if (err) {
		errno = -err;
		return NULL;
	}

	return (char *)vaheap->memory.virt + offset;
}

/**
 * Allocate `size` bytes at the default alignment of the heap.
 *
 * @return As hostmem_hugepage_vaheap_alloc_aligned().
 */
static inline void *
hostmem_hugepage_vaheap_alloc(struct hostmem_hugepage_vaheap *vaheap, size_t size)
{
	if (!vaheap) {
		errno = EINVAL;
		return NULL;
	}

	return hostmem_hugepage_vaheap_alloc_aligned(vaheap, size, vaheap->heap.alignment);
}

/**
 * Allocate an array of `elem_count` elements of `elem_size` bytes at the
 * default alignment of the heap.
 *
 * The memory is not zeroed.
 *
 * @return As hostmem_hugepage_vaheap_alloc_aligned(), with EINVAL when the size
 * of the array overflows.
 */
static inline void *
hostmem_hugepage_vaheap_alloc_array(struct hostmem_hugepage_vaheap *vaheap, size_t elem_count,
				    size_t elem_size)
{
	size_t offset;
	int err;

	if (!vaheap) {
		errno = EINVAL;
		return NULL;
	}

	err = upcie_heap_alloc_array_aligned(&vaheap->heap, elem_count, elem_size,
					     vaheap->heap.alignment, 0, &offset);
	if (err) {
		errno = -err;
		return NULL;
	}

	return (char *)vaheap->memory.virt + offset;
}

/**
 * Free an allocation of the heap.
 *
 * @param vaheap The heap that returned `ptr`
 * @param ptr A pointer that an allocator of this heap returned, or NULL
 */
static inline void
hostmem_hugepage_vaheap_free(struct hostmem_hugepage_vaheap *vaheap, void *ptr)
{
	size_t offset;

	if (!vaheap || !ptr || !vaheap->memory.virt) {
		return;
	}

	offset = (size_t)((char *)ptr - (char *)vaheap->memory.virt);
	if (((char *)ptr < (char *)vaheap->memory.virt) || (offset >= vaheap->memory.size)) {
		UPCIE_DEBUG("FAILED: ptr(%p) is not in the heap", ptr);
		return;
	}

	upcie_heap_free(&vaheap->heap, offset);
}

/**
 * Return the sum of the sizes of the heap's allocations
 *
 * For an allocation requested as a number of bytes, the sum includes that number rounded up to a
 * multiple of the heap's default alignment. For an array, the sum includes elem_count * elem_size.
 * The gap before an aligned allocation is a free block, which the sum does not include.
 */
static inline size_t
hostmem_hugepage_vaheap_used(const struct hostmem_hugepage_vaheap *vaheap)
{
	return vaheap ? upcie_heap_used(&vaheap->heap) : 0;
}
