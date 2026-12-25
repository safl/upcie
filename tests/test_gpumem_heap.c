// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The allocators of cudamem_heap.h and hipmem_heap.h without a GPU
 * ================================================================
 *
 * The test defines the types and functions of the GPU runtime and of
 * dmabuf_import that the heap uses. The heap never dereferences its device
 * addresses, so they need not exist. Built with TEST_HIPMEM, the test uses
 * hipmem_heap.h, and otherwise cudamem_heap.h.
 */
#include <upcie/upcie.h>

#define FAKE_VADDR 0x7f0000000000ULL
#define HEAP_SIZE (2UL << 20)
#define PAGE 4096UL
/* Differs from PAGE for both heaps. With equal sizes, no check could detect a
 * heap that uses config->pagesize in place of config->device_pagesize. */
#define DEVICE_PAGE 65536UL

#define FAKE_PHYS(page) (0x100000000ULL + 2 * (page) * DEVICE_PAGE)

static int g_nallocs;
static int g_nattached;
static int g_nexports;
static int g_ncloses;
static int g_fd = -1;
static int g_attach_err;
static int g_lut_err;

static int
fake_alloc(uint64_t *vaddr)
{
	*vaddr = FAKE_VADDR;
	g_nallocs++;

	return 0;
}

static int
fake_free(uint64_t vaddr)
{
	g_nallocs -= (vaddr == FAKE_VADDR);

	return 0;
}

static int
fake_export(int *fd)
{
	g_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	*fd = g_fd;
	g_nexports++;

	return g_fd < 0;
}

static int
fake_close(int fd)
{
	g_ncloses += (fd == g_fd);

	return close(fd);
}

static int
fake_attach(int fd, struct dmabuf *dmabuf)
{
	if (g_attach_err) {
		return g_attach_err;
	}
	dmabuf->fd = fd;
	dmabuf->pages = (void *)dmabuf;
	g_nattached++;

	return 0;
}

static int
fake_detach(struct dmabuf *dmabuf)
{
	if (!dmabuf->pages) {
		return 0;
	}
	dmabuf->pages = NULL;
	g_nattached--;

	return fake_close(dmabuf->fd);
}

static int
fake_get_lut(size_t nphys, uint64_t *phys_lut, size_t pagesize)
{
	if (pagesize != DEVICE_PAGE) {
		return -EINVAL;
	}
	for (size_t i = 0; i < nphys; ++i) {
		phys_lut[i] = FAKE_PHYS(i);
	}

	return g_lut_err;
}

#define close(fd) fake_close(fd)
#define dmabuf_import_attach(fd, dmabuf) fake_attach(fd, dmabuf)
#define dmabuf_import_detach(dmabuf) fake_detach(dmabuf)
#define dmabuf_get_lut(dmabuf, nphys, phys_lut, pagesize) fake_get_lut(nphys, phys_lut, pagesize)

#ifdef TEST_HIPMEM
#define GPU(name) hipmem_##name

typedef void *hipDeviceptr_t;
#define hipMalloc(vaddr, size) fake_alloc((uint64_t *)(vaddr))
#define hipFree(vaddr) fake_free((uint64_t)(vaddr))
#define hipMemGetHandleForAddressRange(fd, vaddr, size, type, flags) fake_export(fd)

struct hipmem_config {
	int pagesize;
	int device_pagesize;
	int device_pagesize_shift;
};

#include <upcie/hipmem_heap.h>
#else
#define GPU(name) cudamem_##name

typedef uint64_t CUdeviceptr;
#define cuMemAlloc(vaddr, size) fake_alloc(vaddr)
#define cuMemFree(vaddr) fake_free(vaddr)
#define cuMemGetHandleForAddressRange(fd, vaddr, size, type, flags) fake_export(fd)

struct cudamem_config {
	int pagesize;
	int device_pagesize;
	int device_pagesize_shift;
};

#include <upcie/cudamem_heap.h>
#endif

#define CHECK(cond)                                                               \
	do {                                                                      \
		if (!(cond)) {                                                    \
			printf("FAILED: %s:%d: %s\n", __func__, __LINE__, #cond); \
			return 1;                                                 \
		}                                                                 \
	} while (0)

static struct GPU(config) g_config = {
	.pagesize = PAGE,
	.device_pagesize = DEVICE_PAGE,
	.device_pagesize_shift = __builtin_ctzl(DEVICE_PAGE),
};

/**
 * Return 1 when the freelist is one free block of the size of the heap
 */
static int
is_unused(struct GPU(heap) * heap)
{
	struct upcie_heap_block *block = heap->uheap.freelist;

	return block && block->free && !block->offset && (block->size == HEAP_SIZE) &&
	       !block->next;
}

static size_t
offset_of(void *ptr)
{
	return (uint64_t)ptr - FAKE_VADDR;
}

/**
 * Return 1 when the heap has released its memory and its dma-buf, and closed each descriptor once
 */
static int
is_released(void)
{
	return !g_nallocs && !g_nattached && g_nexports && (g_ncloses == g_nexports);
}

static int
test_init_and_term(void)
{
	struct GPU(heap) heap;
	uint64_t phys = 0;
	void *ptr;

	CHECK(!GPU(heap_init)(&heap, HEAP_SIZE, &g_config));
	CHECK(is_unused(&heap));
	CHECK((heap.uheap.size == HEAP_SIZE) && (heap.uheap.alignment == PAGE));
	CHECK(heap.nphys == HEAP_SIZE / DEVICE_PAGE);

	CHECK(GPU(heap_block_alloc)(&heap, DEVICE_PAGE));
	ptr = GPU(heap_block_alloc)(&heap, 1);
	CHECK(ptr && (offset_of(ptr) == DEVICE_PAGE));
	CHECK(!GPU(heap_block_virt_to_phys)(&heap, (char *)ptr + PAGE + 5, &phys));
	CHECK(phys == FAKE_PHYS(1) + PAGE + 5);
	CHECK(GPU(heap_block_vtp)(&heap, (char *)ptr + PAGE + 5) == phys);

	GPU(heap_term)(&heap);
	CHECK(is_released());

	return 0;
}

static int
test_alloc_and_free(void)
{
	struct GPU(heap) heap;
	void *a, *b, *c;

	CHECK(!GPU(heap_init)(&heap, HEAP_SIZE, &g_config));

	a = GPU(heap_block_alloc)(&heap, 1);
	b = GPU(heap_block_alloc)(&heap, PAGE + 1);
	c = GPU(heap_block_alloc)(&heap, PAGE);
	CHECK(a && !offset_of(a));
	CHECK(b && (offset_of(b) == PAGE));
	CHECK(c && (offset_of(c) == 3 * PAGE));

	GPU(heap_block_free)(&heap, b);
	CHECK(GPU(heap_block_alloc)(&heap, 2 * PAGE) == b);

	GPU(heap_block_free)(&heap, NULL);
	GPU(heap_block_free)(&heap, a);
	GPU(heap_block_free)(&heap, c);
	GPU(heap_block_free)(&heap, b);
	CHECK(is_unused(&heap));

	a = GPU(heap_block_alloc)(&heap, HEAP_SIZE);
	CHECK(a && !offset_of(a));
	GPU(heap_block_free)(&heap, a);

	GPU(heap_term)(&heap);

	return 0;
}

static int
test_alignment(void)
{
	struct GPU(heap) heap;
	void *ptr;

	CHECK(!GPU(heap_init)(&heap, HEAP_SIZE, &g_config));
	CHECK(GPU(heap_block_alloc)(&heap, 1));

	ptr = GPU(heap_block_alloc_aligned)(&heap, PAGE, 128 << 10);
	CHECK(ptr && (offset_of(ptr) == 128 << 10));

	ptr = GPU(heap_block_alloc_array_aligned)(&heap, 2, 64, 256 << 10);
	CHECK(ptr && (offset_of(ptr) == 256 << 10));

	ptr = GPU(heap_block_alloc_array)(&heap, 1, 64);
	CHECK(ptr && (offset_of(ptr) == PAGE));

	/* An array occupies its own bytes only, so the next one can share its page */
	ptr = GPU(heap_block_alloc_array_aligned)(&heap, 1, 64, 64);
	CHECK(ptr && (offset_of(ptr) == PAGE + 64));

	ptr = GPU(heap_block_alloc_array)(&heap, 1, 64);
	CHECK(ptr && (offset_of(ptr) == 2 * PAGE));

	/* A block consists of host pages, none of which crosses a device page boundary */
	ptr = GPU(heap_block_alloc_aligned)(&heap, PAGE, 64);
	CHECK(ptr && (offset_of(ptr) == 3 * PAGE));

	GPU(heap_term)(&heap);

	return 0;
}

static int
test_elements_stay_in_a_device_page(void)
{
	const size_t elem_size = DEVICE_PAGE / 4 + 1;
	struct GPU(heap) heap;
	size_t first, last;
	void *ptr;

	CHECK(!GPU(heap_init)(&heap, HEAP_SIZE, &g_config));
	CHECK(GPU(heap_block_alloc_array_aligned)(&heap, 1, DEVICE_PAGE / 2, 64));

	ptr = GPU(heap_block_alloc_array_aligned)(&heap, 3, elem_size, 64);
	CHECK(ptr);
	for (size_t i = 0; i < 3; ++i) {
		first = offset_of(ptr) + i * elem_size;
		last = first + elem_size - 1;
		CHECK(first / DEVICE_PAGE == last / DEVICE_PAGE);
	}

	GPU(heap_term)(&heap);

	return 0;
}

static int
test_failed_alloc_leaves_the_heap_unused(void)
{
	struct GPU(heap) heap;

	CHECK(!GPU(heap_init)(&heap, HEAP_SIZE, &g_config));

	errno = 0;
	CHECK(!GPU(heap_block_alloc)(&heap, SIZE_MAX) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc)(&heap, 0) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc)(&heap, HEAP_SIZE + 1) && errno == ENOMEM);
	errno = 0;
	CHECK(!GPU(heap_block_alloc_array)(&heap, SIZE_MAX, 2) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc_array)(&heap, 1, DEVICE_PAGE + 1) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc_array)(&heap, DEVICE_PAGE, 3) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc_aligned)(&heap, PAGE, 0) && errno == EINVAL);
	errno = 0;
	CHECK(!GPU(heap_block_alloc_array_aligned)(&heap, SIZE_MAX / PAGE, PAGE, 2 * PAGE) &&
	      errno == ENOMEM);
	CHECK(is_unused(&heap));

	GPU(heap_term)(&heap);

	return 0;
}

static int
test_failed_init_releases_the_memory(void)
{
	struct GPU(heap) heap;

	g_attach_err = -ENOTSUP;
	CHECK(GPU(heap_init)(&heap, HEAP_SIZE, &g_config) == -ENOTSUP);
	CHECK(is_released());
	CHECK(!heap.uheap.freelist);
	g_attach_err = 0;

	g_lut_err = -EIO;
	CHECK(GPU(heap_init)(&heap, HEAP_SIZE, &g_config) == -EIO);
	CHECK(is_released());
	CHECK(!heap.uheap.freelist);
	g_lut_err = 0;

	return 0;
}

int
main(void)
{
	if (test_init_and_term() || test_alloc_and_free() || test_alignment() ||
	    test_elements_stay_in_a_device_page() || test_failed_alloc_leaves_the_heap_unused() ||
	    test_failed_init_releases_the_memory()) {
		return EXIT_FAILURE;
	}

	printf("PASSED: init, term and the allocators of the heap\n");
	return EXIT_SUCCESS;
}
