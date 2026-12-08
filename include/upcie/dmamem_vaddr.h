// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem constructors: caller memory, and IOVAs that other code mapped
 * ====================================================================
 *
 * dmamem_vaddr.h has two constructors that wrap memory whose backing the
 * caller manages.
 *
 * dmamem_from_vaddr() maps a range of the caller's address space, any memory
 * the kernel can pin (anonymous, a file mapping, a heap allocation), into an
 * iommufd IOAS with IOMMU_IOAS_MAP. The caller owns the memory; destroying
 * the dmamem only removes the IOAS mapping, and the memory must stay mapped in
 * the process until dmamem_destroy() has removed it.
 *
 * dmamem_adopt_iova() describes a range of an IOAS that other code mapped,
 * such as another process that shares the iommufd, mapped its own memory and
 * passed the IOVA on. The dmamem has no CPU view of the range, so base_va and
 * cpu_va stay NULL and only dmamem_offset_to_iova() translates. Destroying the
 * dmamem unmaps the range from the IOAS, after which the device can no longer
 * access the range; the process that mapped the memory still owns it.
 *
 * @file dmamem_vaddr.h
 * @version 0.13.1
 */

/**
 * Map caller memory into the handle's IOAS as a dmamem.
 *
 * @param dmem     Pre-allocated dmamem descriptor to fill.
 * @param iommufd  Open iommufd handle with an allocated IOAS (caller-owned).
 * @param vaddr    Start of the memory; the kernel requires a fixed IOVA to
 *                 share its offset within a page.
 * @param size     Size in bytes.
 * @param flags    Bitmask of IOMMU_IOAS_MAP_* flags. With
 *                 IOMMU_IOAS_MAP_FIXED_IOVA the range is mapped at `iova`;
 *                 without it the kernel allocates the IOVA.
 * @param iova     Where to map under IOMMU_IOAS_MAP_FIXED_IOVA; ignored
 *                 otherwise.
 *
 * @return 0 on success, -EINVAL for a NULL dmem, iommufd or vaddr, an iommufd
 *         that is not open, or a size of 0; otherwise the negative errno of
 *         IOMMU_IOAS_MAP, with dmem zeroed and its fd -1.
 */
static inline int
dmamem_from_vaddr(struct dmamem *dmem, struct iommufd *iommufd, void *vaddr, size_t size,
		  uint32_t flags, uint64_t iova)
{
	int err;

	if (!dmem || !iommufd || iommufd->fd < 0 || !vaddr || !size) {
		return -EINVAL;
	}

	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;

	err = iommufd_ioas_map(iommufd, (uint64_t)(uintptr_t)vaddr, size, flags, &iova);
	if (err) {
		UPCIE_DEBUG("FAILED: iommufd_ioas_map(); err(%d)", err);
		return err;
	}

	dmem->base_va = vaddr;
	dmem->cpu_va = vaddr;
	dmem->size = size;
	dmem->base_iova = iova;
	dmem->iommufd = iommufd;
	dmem->backing = DMAMEM_BACKING_VADDR;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->owned = 0;

	return 0;
}

/**
 * Describe a range that other code mapped into the handle's IOAS as a dmamem.
 *
 * dmamem_adopt_iova() maps nothing and does not check that the range is
 * mapped; the range must already be mapped at `iova` for `size` bytes in the
 * IOAS of `iommufd`. dmamem_destroy() unmaps the range.
 *
 * @param dmem     Pre-allocated dmamem descriptor to fill.
 * @param iommufd  Open iommufd handle in whose IOAS the range is mapped
 *                 (caller-owned).
 * @param iova     Start of the range in the IOAS.
 * @param size     Size in bytes.
 *
 * @return 0 on success, -EINVAL for a NULL dmem or iommufd, an iommufd that is
 *         not open, or a size of 0.
 */
static inline int
dmamem_adopt_iova(struct dmamem *dmem, struct iommufd *iommufd, uint64_t iova, size_t size)
{
	if (!dmem || !iommufd || iommufd->fd < 0 || !size) {
		return -EINVAL;
	}

	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;
	dmem->size = size;
	dmem->base_iova = iova;
	dmem->iommufd = iommufd;
	dmem->backing = DMAMEM_BACKING_IOVA;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->owned = 0;

	return 0;
}
