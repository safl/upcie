// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem constructor: memfd
 * =========================
 *
 * The constructors create a memfd, backed by hugepages
 * (memfd_create(MFD_HUGETLB | ...)) or by plain 4 KiB pages, mmap it for CPU
 * access, and map the range into an iommufd IOAS with one IOMMU_IOAS_MAP_FILE
 * call. The result is a dmamem whose cpu_va is the mmap base and whose
 * base_iova is the IOVA that the kernel allocated, the one the caller fixed
 * with dmamem_from_memfd_at(), or, from dmamem_from_memfd_at_va(), the mmap
 * base itself.
 *
 * Without an iommufd handle the memfd is mapped for CPU access only: it is
 * mapped in no IOAS, and its pages are neither locked nor zeroed. The dmamem
 * owns the memfd and its CPU mapping, for a device that accesses memory without
 * an IOMMU, such as a device emulated in software that maps the memfd, and
 * base_iova is 0, so dmamem_offset_to_iova() returns the offset. The memfd is
 * sealed with F_SEAL_SHRINK, F_SEAL_GROW and F_SEAL_SEAL in both cases, so
 * that a dma-buf can be made of it (dmamem_export_udmabuf() in
 * dmamem_udmabuf.h) and a server can pass it to its clients as its heap.
 * dmamem_from_memfd_fd() makes a dmamem that owns a memfd passed from another
 * process, without a CPU mapping, and dmamem_map_at() maps a range of either
 * memfd at an address that the caller passes.
 *
 * Caveat: for hugepages the pool must be reserved out-of-band (see the
 * `hugepages` CLI or `echo N > /proc/sys/vm/nr_hugepages`). With an iommufd
 * the process needs CAP_IPC_LOCK or an RLIMIT_MEMLOCK that covers `size`.
 *
 * @file dmamem_memfd.h
 * @version 0.13.1
 */

#include <sys/stat.h>

#ifndef MFD_HUGE_2MB
#define MFD_HUGE_2MB (21 << 26)
#endif
#ifndef MFD_HUGE_1GB
#define MFD_HUGE_1GB (30 << 26)
#endif
// glibc declares these only under _GNU_SOURCE; the values are those of <linux/fcntl.h>
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif

static inline int
dmamem_from_memfd_impl(struct dmamem *dmem, struct iommufd *iommufd, size_t size, size_t pgsz,
		       uint32_t flags, uint64_t iova, int at_va)
{
	unsigned int memfd_flags;
	int err;

	if (!dmem) {
		return -EINVAL;
	}
	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;

	if ((iommufd && iommufd->fd < 0) || !size || (at_va && !iommufd)) {
		return -EINVAL;
	}

	if (pgsz == 4096) {
		memfd_flags = 0;
	} else if (pgsz == 2ULL * 1024 * 1024) {
		memfd_flags = MFD_HUGETLB | MFD_HUGE_2MB;
	} else if (pgsz == 1024ULL * 1024 * 1024) {
		memfd_flags = MFD_HUGETLB | MFD_HUGE_1GB;
	} else {
		UPCIE_DEBUG("FAILED: unsupported pgsz(%zu)", pgsz);
		return -EINVAL;
	}

	if (size % pgsz) {
		UPCIE_DEBUG("FAILED: size(%zu) not a multiple of pgsz(%zu)", size, pgsz);
		return -EINVAL;
	}

	dmem->iommufd = iommufd;
	dmem->size = size;
	dmem->backing = DMAMEM_BACKING_MEMFD;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->owned = 1;

	dmem->fd =
		syscall(SYS_memfd_create, "dmamem", memfd_flags | MFD_ALLOW_SEALING | MFD_CLOEXEC);
	if (dmem->fd < 0) {
		err = -errno;
		UPCIE_DEBUG("FAILED: memfd_create(); errno(%d)", errno);
		memset(dmem, 0, sizeof(*dmem));
		dmem->fd = -1;
		return err;
	}

	if (ftruncate(dmem->fd, size) != 0) {
		err = -errno;
		UPCIE_DEBUG("FAILED: ftruncate(); errno(%d)", errno);
		goto err_close;
	}

	/* UDMABUF_CREATE and dmamem_from_memfd_fd() require F_SEAL_SHRINK, and
	 * F_SEAL_SEAL prevents a process that receives the memfd from adding
	 * seals */
	if (fcntl(dmem->fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
		err = -errno;
		UPCIE_DEBUG("FAILED: fcntl(F_ADD_SEALS); errno(%d)", errno);
		goto err_close;
	}

	dmem->cpu_va = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dmem->fd, 0);
	if (dmem->cpu_va == MAP_FAILED) {
		err = -errno;
		dmem->cpu_va = NULL;
		UPCIE_DEBUG("FAILED: mmap(); errno(%d)", errno);
		goto err_close;
	}

	if (!iommufd) {
		dmem->base_va = dmem->cpu_va;
		return 0;
	}

	if (mlock(dmem->cpu_va, size) != 0) {
		err = -errno;
		UPCIE_DEBUG("FAILED: mlock(); errno(%d)", errno);
		goto err_munmap;
	}

	/*
	 * Zero the range to fault in and pin every backing page before the
	 * IOAS map. Otherwise IOMMU_IOAS_MAP_FILE may pin a partial or
	 * still-being-materialised range.
	 */
	memset(dmem->cpu_va, 0, size);

	/*
	 * Without IOMMU_IOAS_MAP_FIXED_IOVA the kernel allocates the IOVA;
	 * base_iova is an OUT parameter, which iommufd_ioas_map_file() sets to
	 * the IOVA of the mapping that IOMMU_IOAS_MAP_FILE created.
	 */
	if (at_va) {
		flags |= IOMMU_IOAS_MAP_FIXED_IOVA;
		iova = (uint64_t)dmem->cpu_va;
	}
	dmem->base_iova = iova;
	err = iommufd_ioas_map_file(iommufd, dmem->fd, 0, size, flags, &dmem->base_iova);
	if (err) {
		UPCIE_DEBUG("FAILED: iommufd_ioas_map_file(); err(%d)", err);
		goto err_munmap;
	}
	dmem->base_va = dmem->cpu_va;

	return 0;

err_munmap:
	munmap(dmem->cpu_va, size);
	dmem->cpu_va = NULL;
err_close:
	close(dmem->fd);
	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;
	return err;
}

/**
 * Allocate a memfd and map it into the handle's IOAS, at `iova` or at an IOVA
 * that the kernel allocates; without a handle, map the memfd in no IOAS.
 *
 * @param dmem     Pre-allocated dmamem descriptor to fill.
 * @param iommufd  Open iommufd handle with an allocated IOAS (caller-owned),
 *                 or NULL for a memfd sealed against resizing and mapped in no
 *                 IOAS, its pages neither locked nor zeroed; flags and iova
 *                 are then ignored.
 * @param size     Size in bytes; must be a multiple of pgsz.
 * @param pgsz     Page size in bytes: 4 KiB for a plain memfd, 2 MiB or 1 GiB
 *                 for hugepages.
 * @param flags    Bitmask of IOMMU_IOAS_MAP_* flags. With
 *                 IOMMU_IOAS_MAP_FIXED_IOVA the range is mapped at `iova`;
 *                 without it the kernel allocates the IOVA.
 * @param iova     Where to map under IOMMU_IOAS_MAP_FIXED_IOVA; ignored
 *                 otherwise.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
dmamem_from_memfd_at(struct dmamem *dmem, struct iommufd *iommufd, size_t size, size_t pgsz,
		     uint32_t flags, uint64_t iova)
{
	return dmamem_from_memfd_impl(dmem, iommufd, size, pgsz, flags, iova, 0);
}

/**
 * Allocate a memfd and map it into the handle's IOAS at an IOVA that the
 * kernel allocates.
 *
 * @param dmem     Pre-allocated dmamem descriptor to fill.
 * @param iommufd  Open iommufd handle with an allocated IOAS (caller-owned), or
 *                 NULL to map the memfd in no IOAS.
 * @param size     Size in bytes; must be a multiple of pgsz.
 * @param pgsz     Page size in bytes: 4 KiB for a plain memfd, 2 MiB or 1 GiB
 *                 for hugepages.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
dmamem_from_memfd(struct dmamem *dmem, struct iommufd *iommufd, size_t size, size_t pgsz)
{
	return dmamem_from_memfd_at(dmem, iommufd, size, pgsz,
				    IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE, 0);
}

/**
 * As dmamem_from_memfd(), but mapped at an IOVA equal to its CPU address
 *
 * Translation stays arithmetic, and any other memory of the process mapped at
 * its own address translates by the same rule, so the IOAS holds one address
 * space rather than one per region. Fails where the IOAS cannot hold the
 * mapping's address, e.g. above an IOMMU's aperture or across a reserved range.
 * dmamem_from_memfd_at_va() returns -EINVAL when `iommufd` is NULL, as there is
 * then no IOAS to map in.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
dmamem_from_memfd_at_va(struct dmamem *dmem, struct iommufd *iommufd, size_t size, size_t pgsz)
{
	return dmamem_from_memfd_impl(dmem, iommufd, size, pgsz,
				      IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE, 0, 1);
}

/**
 * Make a dmamem of a memfd that another process created and that this process
 * received over a socket or inherited, without a CPU mapping or an IOAS
 * mapping, for dmamem_map_at() to map ranges of. The dmamem owns the fd and
 * closes it in dmamem_destroy().
 *
 * @param dmem  Pre-allocated dmamem descriptor to fill.
 * @param fd    An open memfd of at least `size` bytes, sealed with F_SEAL_SHRINK.
 * @param size  Size in bytes.
 *
 * @return 0 on success, negative errno on error, in which case the caller
 *         still owns the fd; -EINVAL for a memfd smaller than `size` or one
 *         without F_SEAL_SHRINK.
 */
static inline int
dmamem_from_memfd_fd(struct dmamem *dmem, int fd, size_t size)
{
	struct stat st;
	int seals;

	if (!dmem || fd < 0 || !size) {
		return -EINVAL;
	}
	if (fstat(fd, &st) != 0) {
		return -errno;
	}
	if ((size_t)st.st_size < size) {
		UPCIE_DEBUG("FAILED: memfd of %lld bytes, smaller than size(%zu)",
			    (long long)st.st_size, size);
		return -EINVAL;
	}
	seals = fcntl(fd, F_GET_SEALS);
	if (seals < 0) {
		return -errno;
	}
	if (!(seals & F_SEAL_SHRINK)) {
		UPCIE_DEBUG("FAILED: memfd without F_SEAL_SHRINK; seals(0x%x)", seals);
		return -EINVAL;
	}

	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = fd;
	dmem->size = size;
	dmem->backing = DMAMEM_BACKING_MEMFD;
	dmem->translator = DMAMEM_XLATE_ARITHMETIC;
	dmem->owned = 1;

	return 0;
}
