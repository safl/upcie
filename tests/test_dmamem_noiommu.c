// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_resolve_noiommu() with ioctl results supplied by the test
 * ================================================================
 *
 * A dmamem mapped through iommufd, switched to the physical addresses a device without an IOMMU
 * consumes: every hugepage resolves to the address IOMMU_IOAS_NOIOMMU_GET_PA reported for it, a
 * heap over it keeps each allocation within one hugepage, a second call makes no ioctl,
 * and dmamem_destroy() still removes the mapping from the IOAS.
 *
 * The refusals, each leaving the dmamem arithmetic: a hugepage the kernel reports as not
 * contiguous, the -EOPNOTSUPP the kernel returns while no device without an IOMMU is attached,
 * and a dmamem that records no hugepage size.
 *
 * No device, hugepage or privilege is needed: the memory is anonymous, and an ioctl() of the
 * test's own handles IOMMU_IOAS_NOIOMMU_GET_PA and IOMMU_IOAS_UNMAP. On UAPI headers without the
 * ioctl only the -ENOTSUP of the stub is checked.
 */
#include <stdarg.h>
#include <upcie/upcie.h>

#define HUGEPGSZ (2ULL * 1024 * 1024)
#define NHUGEPAGES 4
#define BASE_IOVA 0x40000000ULL

#define CHECK(cond)                                                                      \
	do {                                                                             \
		if (!(cond)) {                                                           \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return 1;                                                        \
		}                                                                        \
	} while (0)

#ifdef IOMMU_IOAS_NOIOMMU_GET_PA

/// Physical address of each hugepage: not in order and not adjacent, as on a real host
static const uint64_t g_phys[NHUGEPAGES] = {
	0x140000000ULL,
	0x100200000ULL,
	0x1c0000000ULL,
	0x100000000ULL,
};
static uint64_t g_contiguous = HUGEPGSZ; ///< Contiguous bytes reported from the start of each
static int g_get_pa_errno;               ///< When set, IOMMU_IOAS_NOIOMMU_GET_PA fails with it
static int g_get_pa_calls;
static int g_unmap_calls;
static uint64_t g_unmap_iova;
static uint64_t g_unmap_length;

/**
 * Replaces the C library's ioctl() in this program
 *
 * Handles the two requests the code under test sends to an iommufd, for the mapping at
 * BASE_IOVA. Any other request is not expected and fails with ENOTTY.
 */
#ifdef __GLIBC__
int
ioctl(int UPCIE_UNUSED(fd), unsigned long request, ...)
#else
// musl declares the request as an int
int
ioctl(int UPCIE_UNUSED(fd), int request, ...)
#endif
{
	va_list ap;
	void *arg;

	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);

	switch (request) {
	case IOMMU_IOAS_NOIOMMU_GET_PA: {
		struct iommu_ioas_noiommu_get_pa *cmd = arg;
		const uint64_t offset = cmd->iova - BASE_IOVA;
		const uint64_t in_page = offset % HUGEPGSZ;
		uint64_t contiguous;

		g_get_pa_calls++;
		if (g_get_pa_errno) {
			errno = g_get_pa_errno;
			return -1;
		}
		if (cmd->iova < BASE_IOVA || offset >= NHUGEPAGES * HUGEPGSZ ||
		    in_page >= g_contiguous) {
			errno = ENOENT;
			return -1;
		}

		contiguous = g_contiguous - in_page;
		cmd->out_phys = g_phys[offset / HUGEPGSZ] + in_page;
		if (cmd->length > contiguous) {
			cmd->length = contiguous;
		}
		return 0;
	}

	case IOMMU_IOAS_UNMAP: {
		struct iommu_ioas_unmap *cmd = arg;

		g_unmap_calls++;
		g_unmap_iova = cmd->iova;
		g_unmap_length = cmd->length;
		return 0;
	}

	default:
		break;
	}

	errno = ENOTTY;
	return -1;
}

/**
 * A dmamem as dmamem_from_memfd() sets it up, over anonymous memory and without a real IOAS
 */
static int
dmamem_fake(struct dmamem *dmem, struct iommufd *iommufd, void *mem)
{
	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;
	dmem->cpu_va = mem;
	dmem->base_va = mem;
	dmem->size = NHUGEPAGES * HUGEPGSZ;
	dmem->hugepgsz = HUGEPGSZ;
	dmem->base_iova = BASE_IOVA;
	dmem->iommufd = iommufd;
	dmem->backing = DMAMEM_BACKING_MEMFD;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->owned = 0;

	return 0;
}

static int
test_resolve(struct iommufd *iommufd, void *mem)
{
	struct dmamem dmem;
	struct dmamem_heap heap = {0};
	size_t offset = 0;

	dmamem_fake(&dmem, iommufd, mem);
	g_get_pa_calls = 0;
	g_unmap_calls = 0;

	CHECK(dmamem_offset_to_iova(&dmem, 4096) == BASE_IOVA + 4096);
	CHECK(dmamem_resolve_noiommu(&dmem) == 0);
	CHECK(g_get_pa_calls == NHUGEPAGES);
	CHECK(dmem.translator == DMAMEM_XLATE_LUT);

	for (size_t i = 0; i < NHUGEPAGES; ++i) {
		CHECK(dmamem_offset_to_iova(&dmem, i * HUGEPGSZ) == g_phys[i]);
		CHECK(dmamem_offset_to_iova(&dmem, i * HUGEPGSZ + 4096) == g_phys[i] + 4096);
		CHECK(dmamem_va_to_iova(&dmem, (char *)mem + (i + 1) * HUGEPGSZ - 8) ==
		      g_phys[i] + HUGEPGSZ - 8);
	}

	// The same address, however often it is asked for, and no further ioctl
	CHECK(dmamem_resolve_noiommu(&dmem) == 0);
	CHECK(g_get_pa_calls == NHUGEPAGES);

	// A heap over it keeps a queue inside one hugepage, where it is contiguous
	CHECK(dmamem_heap_init(&heap, &dmem, 4096) == 0);
	CHECK(dmamem_heap_granule(&heap) == HUGEPGSZ);
	CHECK(dmamem_heap_alloc_array_aligned(&heap, 1, HUGEPGSZ + 4096, 4096, &offset) ==
	      -EINVAL);
	CHECK(dmamem_heap_alloc_array_aligned(&heap, 1, 65536, 4096, &offset) == 0);
	CHECK(offset / HUGEPGSZ == (offset + 65535) / HUGEPGSZ);
	CHECK(dmamem_heap_at_iova(&heap, offset) ==
	      g_phys[offset / HUGEPGSZ] + (offset % HUGEPGSZ));
	dmamem_heap_free(&heap, offset);
	dmamem_heap_term(&heap);

	// The mapping is what pins the pages, and dmamem_destroy() removes it
	dmamem_destroy(&dmem);
	CHECK(g_unmap_calls == 1);
	CHECK(g_unmap_iova == BASE_IOVA);
	CHECK(g_unmap_length == NHUGEPAGES * HUGEPGSZ);

	return 0;
}

static int
test_refusals(struct iommufd *iommufd, void *mem)
{
	struct dmamem dmem;

	// A hugepage that is not one contiguous range cannot be a granule
	dmamem_fake(&dmem, iommufd, mem);
	g_contiguous = HUGEPGSZ / 2;
	CHECK(dmamem_resolve_noiommu(&dmem) == -EOPNOTSUPP);
	CHECK(dmem.translator == DMAMEM_XLATE_ARITHMETIC);
	CHECK(dmamem_offset_to_iova(&dmem, 4096) == BASE_IOVA + 4096);
	g_contiguous = HUGEPGSZ;

	// What the kernel returns while no device without an IOMMU is attached
	g_get_pa_errno = EOPNOTSUPP;
	CHECK(dmamem_resolve_noiommu(&dmem) == -EOPNOTSUPP);
	CHECK(dmem.translator == DMAMEM_XLATE_ARITHMETIC);
	g_get_pa_errno = 0;

	// Not hugepages, or not known to be
	dmem.hugepgsz = 0;
	g_get_pa_calls = 0;
	CHECK(dmamem_resolve_noiommu(&dmem) == -EINVAL);
	CHECK(g_get_pa_calls == 0);
	dmem.hugepgsz = HUGEPGSZ;

	// Not mapped through iommufd
	dmem.iommufd = NULL;
	CHECK(dmamem_resolve_noiommu(&dmem) == -EINVAL);
	CHECK(dmamem_resolve_noiommu(NULL) == -EINVAL);

	return 0;
}

int
main(void)
{
	struct iommufd iommufd = {.fd = -1, .ioas_id = 1};
	void *raw, *mem;
	int err;

	// Hugepage-aligned like the memory it stands in for, which the LUT is indexed by
	raw = mmap(NULL, (NHUGEPAGES + 1) * HUGEPGSZ, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED) {
		fprintf(stderr, "FAIL: mmap() errno(%d)\n", errno);
		return 1;
	}
	mem = (void *)(((uintptr_t)raw + HUGEPGSZ - 1) & ~(uintptr_t)(HUGEPGSZ - 1));

	err = test_resolve(&iommufd, mem);
	if (!err) {
		err = test_refusals(&iommufd, mem);
	}

	munmap(raw, (NHUGEPAGES + 1) * HUGEPGSZ);
	if (err) {
		return 1;
	}

	printf("OK\n");
	return 0;
}

#else

int
main(void)
{
	struct iommufd iommufd = {.fd = -1, .ioas_id = 1};
	uint64_t length = HUGEPGSZ, phys = 0;

	CHECK(iommufd_ioas_noiommu_get_pa(&iommufd, BASE_IOVA, &length, &phys) == -ENOTSUP);

	printf("OK: the UAPI headers have no IOMMU_IOAS_NOIOMMU_GET_PA; checked the stub only\n");
	return 0;
}

#endif
