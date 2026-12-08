// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The address space in which devices access memory
 *
 * struct upcie_aspace is one of three kinds of address space: the IOAS of an
 * iommufd, a vfio type1 container, or none, in which devices access memory at
 * its physical address. A driver opens an address space with
 * upcie_aspace_open(), which can allocate hugepage memory for the devices,
 * then opens each device in the address space with upcie_aspace_device_open(),
 * and initializes a dmamem_heap on mem.dmem. The driver makes the same calls
 * for every kind.
 *
 * The IOMMU isolates groups of devices, not single devices, and the kernel
 * allows one owner per group: every device of an IOMMU group must be opened in
 * the same address space. Through type1, the address space opens each group
 * once, for all the devices of the group. Through iommufd, binding or
 * attaching a device fails when its group is bound to another iommufd or
 * attached to another IOAS.
 *
 * In both IOMMU kinds, memory is mapped at an IOVA equal to its address, unless
 * upcie_aspace_open() maps the memory of the open at an IOVA base, for
 * addresses that the IOMMU cannot map or for a range of IOVAs that the driver
 * reserves for other memory. VFIO_IOMMU_MAP_DMA succeeds on a type1 container only
 * while a group is in the container, so for type1 the memory of the open is
 * mapped when the first device is opened and unmapped when the last device is
 * closed; mem.dmem is valid while a device is open. Without an IOMMU, a device
 * can access any physical address, and the address space consists of the
 * memory that the driver allocates or maps in it.
 *
 * Besides the memory of the open, an address space can contain hugepage memory
 * that upcie_aspace_mem_alloc() allocates and dma-bufs that
 * upcie_aspace_dmabuf_map() maps, such as the memory of a peer device.
 *
 * @file upcie_aspace.h
 * @version 0.13.1
 */

#ifndef __UPCIE_ASPACE_H
#define __UPCIE_ASPACE_H

/**
 * The kind of an address space
 */
enum upcie_aspace_kind {
	/** No IOMMU; devices access memory at its physical address */
	UPCIE_ASPACE_KIND_NONE = 1,
	/** An IOAS of an iommufd */
	UPCIE_ASPACE_KIND_IOMMUFD = 2,
	/** A vfio type1 container */
	UPCIE_ASPACE_KIND_TYPE1 = 3,
};

#define UPCIE_ASPACE_GROUPS_MAX 32

struct upcie_aspace_group {
	struct vfio_group group; ///< Open while refs is above 0
	int id;                  ///< The IOMMU group's number
	int refs;                ///< The number of devices opened through the group
};

/**
 * Memory of an address space, for DMA by its devices
 *
 * hp and dmem contain pointers into this struct, and dmem contains a pointer
 * into its struct upcie_aspace, so a filled struct upcie_aspace_mem must not be
 * copied or moved.
 */
struct upcie_aspace_mem {
	struct dmamem dmem;           ///< The memory, as passed to dmamem_heap_init()
	struct hostmem_config config; ///< The hugepage size
	struct hostmem_hugepage hp;   ///< TYPE1 and NONE: the hugepage memory of dmem
	int hp_alive;                 ///< Whether hp is allocated
	int dmabuf_fd;                ///< The dma-buf of dmem, while dmabuf_alive is set
	int dmabuf_alive;             ///< Whether upcie_aspace_mem_free() closes dmabuf_fd
	struct dmabuf import;         ///< NONE: the dma-buf's bus addresses
	void *va;                     ///< The range of addresses reserved for a dma-buf
	size_t va_nbytes;             ///< Length of va
};

/**
 * Where an IOMMU address space maps the memory of its open
 */
enum upcie_aspace_iova {
	UPCIE_ASPACE_IOVA_VA = 0,         ///< At an IOVA equal to its address
	UPCIE_ASPACE_IOVA_VA_OR_BASE = 1, ///< At its address; at iova_base when that map fails
	UPCIE_ASPACE_IOVA_BASE = 2,       ///< At iova_base
};

/**
 * Options of upcie_aspace_open(); with every field zero, upcie_aspace_open()
 * opens an address space of the kind of upcie_aspace_kind_auto() without memory
 */
struct upcie_aspace_opts {
	uint8_t kind;       ///< An enum upcie_aspace_kind; 0 for upcie_aspace_kind_auto()
	size_t nbytes;      ///< Hugepage memory to allocate; a multiple of the hugepage size
	uint8_t iova_where; ///< An enum upcie_aspace_iova, for the memory of the open
	uint64_t iova_base; ///< A nonzero multiple of the hugepage size, unless iova_where is VA
	int va_bits;        ///< Without an IOMMU: the registry's va_bits; 0 for its default
};

/**
 * An address space: an iommufd IOAS, a vfio type1 container, or none
 *
 * The memory and the devices of an open address space contain pointers into the
 * struct, so an open struct upcie_aspace must not be copied or moved.
 */
struct upcie_aspace {
	uint8_t kind;                    ///< An enum upcie_aspace_kind; 0 when not open
	uint8_t iova_where;              ///< An enum upcie_aspace_iova, for the memory of the open
	uint64_t iova_base;              ///< The IOVA of UPCIE_ASPACE_IOVA_BASE and _VA_OR_BASE
	int va_bits;                     ///< NONE: the va_bits of each registry
	struct iommufd iommufd;          ///< IOMMUFD: the iommufd and its IOAS
	struct vfio_container container; ///< TYPE1: the container
	int iommu_set;                   ///< TYPE1: whether VFIO_SET_IOMMU was done
	struct upcie_aspace_group groups[UPCIE_ASPACE_GROUPS_MAX]; ///< TYPE1
	struct upcie_aspace_mem mem; ///< The memory of the open; none for nbytes 0
	int mem_mapped;              ///< TYPE1: whether mem is mapped into the container
};

/**
 * Free memory of upcie_aspace_mem_alloc() or upcie_aspace_dmabuf_map(); mem may
 * also be zeroed, or filled by a call that failed
 */
static inline void
upcie_aspace_mem_free(struct upcie_aspace_mem *mem)
{
	dmamem_destroy(&mem->dmem);
	if (mem->import.pages) {
		// dmabuf_import_detach() closes the dma-buf
		dmabuf_import_detach(&mem->import);
		mem->dmabuf_alive = 0;
	}
	if (mem->dmabuf_alive) {
		close(mem->dmabuf_fd);
		mem->dmabuf_alive = 0;
	}
	if (mem->va) {
		munmap(mem->va, mem->va_nbytes);
		mem->va = NULL;
	}
	if (mem->hp_alive) {
		hostmem_hugepage_free(&mem->hp);
		mem->hp_alive = 0;
	}
}

/**
 * Return the kind of address space to open on this system: the IOAS of an
 * iommufd when /dev/iommu can be read and written and the kernel headers of the
 * build define IOMMU_IOAS_MAP_FILE (Linux 6.13 or later), and a type1 container
 * otherwise. The memory of an iommufd address space is mapped with
 * IOMMU_IOAS_MAP_FILE.
 */
static inline uint8_t
upcie_aspace_kind_auto(void)
{
#if defined(UPCIE_HAVE_IOMMUFD) && defined(IOMMU_IOAS_MAP_FILE)
	if (!access("/dev/iommu", R_OK | W_OK)) {
		return UPCIE_ASPACE_KIND_IOMMUFD;
	}
#endif
	return UPCIE_ASPACE_KIND_TYPE1;
}

/**
 * Set the fields of an address space that is not open
 */
static inline void
upcie_aspace_init(struct upcie_aspace *aspace)
{
	memset(aspace, 0, sizeof(*aspace));
	aspace->iommufd.fd = -1;
	aspace->container.fd = -1;
	aspace->mem.dmem.fd = -1;
}

/**
 * Close an address space whose devices and memory are closed
 */
static inline void
upcie_aspace_close(struct upcie_aspace *aspace)
{
	// Unmap and free the memory before closing the groups and the container
	upcie_aspace_mem_free(&aspace->mem);
	aspace->mem_mapped = 0;
	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		if (aspace->groups[i].refs) {
			vfio_group_close(&aspace->groups[i].group);
		}
	}
	switch (aspace->kind) {
	case UPCIE_ASPACE_KIND_IOMMUFD:
		iommufd_destroy(&aspace->iommufd, aspace->iommufd.ioas_id);
		iommufd_close(&aspace->iommufd);
		break;
	case UPCIE_ASPACE_KIND_TYPE1:
		vfio_container_close(&aspace->container);
		break;
	default:
		break;
	}
	upcie_aspace_init(aspace);
}

/**
 * Return where mem is mapped: the iova_where of the address space for the
 * memory of the open, and UPCIE_ASPACE_IOVA_VA for other memory
 */
static inline uint8_t
upcie_aspace_iova_where(const struct upcie_aspace *aspace, const struct upcie_aspace_mem *mem)
{
	return (mem == &aspace->mem) ? aspace->iova_where : UPCIE_ASPACE_IOVA_VA;
}

/**
 * Return whether to map at iova_base after the map at the address of the
 * memory returned err;
 * VFIO_IOMMU_MAP_DMA returns -EINVAL for an IOVA outside the IOMMU's aperture
 * or in a reserved range, and -EEXIST for one already mapped
 */
static inline int
upcie_aspace_iova_fallback(uint8_t where, int err)
{
	return (where == UPCIE_ASPACE_IOVA_BASE) ||
	       ((where == UPCIE_ASPACE_IOVA_VA_OR_BASE) && ((err == -EINVAL) || (err == -EEXIST)));
}

/**
 * Map the hugepage memory of mem into the type1 container
 */
static inline int
upcie_aspace_map_type1(struct upcie_aspace *aspace, struct upcie_aspace_mem *mem)
{
	uint8_t where = upcie_aspace_iova_where(aspace, mem);
	int err = -EINVAL;

	if (where != UPCIE_ASPACE_IOVA_BASE) {
		err = dmamem_from_hostmem_type1(&mem->dmem, &aspace->container,
						(uint64_t)(uintptr_t)mem->hp.virt, &mem->hp);
	}
	if (err && upcie_aspace_iova_fallback(where, err)) {
		err = dmamem_from_hostmem_type1(&mem->dmem, &aspace->container, aspace->iova_base,
						&mem->hp);
	}

	return err;
}

/**
 * Allocate nbytes of hugepage memory, mapped into a type1 container when map
 * is set
 */
static inline int
upcie_aspace_mem_init(struct upcie_aspace *aspace, struct upcie_aspace_mem *mem, size_t nbytes,
		      int map)
{
	int err;

	memset(mem, 0, sizeof(*mem));
	mem->dmem.fd = -1;
	err = hostmem_config_init(&mem->config);
	if (err) {
		return err;
	}
	if (aspace->kind == UPCIE_ASPACE_KIND_IOMMUFD) {
		uint8_t where = upcie_aspace_iova_where(aspace, mem);

		err = -EINVAL;
		if (where != UPCIE_ASPACE_IOVA_BASE) {
			err = dmamem_from_memfd_at_va(&mem->dmem, &aspace->iommufd, nbytes,
						      (size_t)mem->config.hugepgsz);
		}
		if (err && upcie_aspace_iova_fallback(where, err)) {
			err = dmamem_from_memfd_at(
				&mem->dmem, &aspace->iommufd, nbytes, (size_t)mem->config.hugepgsz,
				IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE |
					IOMMU_IOAS_MAP_FIXED_IOVA,
				aspace->iova_base);
		}
		return err;
	}

	err = hostmem_hugepage_alloc(nbytes, &mem->hp, &mem->config);
	if (err) {
		return err;
	}
	mem->hp_alive = 1;
	if (aspace->kind == UPCIE_ASPACE_KIND_NONE) {
		err = dmamem_from_hostmem_registry(&mem->dmem, &mem->hp, aspace->va_bits);
	} else if (map) {
		err = upcie_aspace_map_type1(aspace, mem);
	}
	if (err) {
		hostmem_hugepage_free(&mem->hp);
		mem->hp_alive = 0;
	}

	return err;
}

/**
 * Open an address space with opts->nbytes of hugepage memory for its devices
 *
 * opts->nbytes is a multiple of the hugepage size, or 0 for no memory. Without
 * an IOMMU, the physical addresses are read from pagemap, which needs
 * CAP_SYS_ADMIN.
 *
 * An IOMMU cannot map an IOVA above its aperture or in a reserved range, and a
 * driver may reserve a range of IOVAs for memory of its own. With
 * UPCIE_ASPACE_IOVA_BASE, the memory of the open is mapped at iova_base, and
 * with UPCIE_ASPACE_IOVA_VA_OR_BASE, at its address when that map succeeds and
 * at iova_base otherwise. mem.dmem.base_iova is the IOVA of the memory. The
 * map at the address is retried at iova_base when it fails with -EINVAL or
 * -EEXIST. For iommufd, a map into an IOAS with no device attached succeeds
 * at any IOVA, so an IOVA that the IOMMU of a device cannot map makes the
 * attach fail instead, with upcie_aspace_device_open() returning -EADDRINUSE. Without an
 * IOMMU, iova_base and the valid values of iova_where have no effect, and
 * va_bits bounds the reservation of each registry, as the va_bits argument of
 * dmamem_from_hostmem_registry() does. For type1, upcie_aspace_device_open()
 * maps the memory when it opens the first device, so mem.dmem.base_iova is set
 * from then on.
 *
 * @param aspace The address space to open
 * @param opts   NULL for the defaults
 *
 * @return 0 on success; -EINVAL for a kind or an iova_where outside its enum,
 *         or an iova_base that iova_where needs and that is 0 or not aligned;
 *         -ENOTSUP for a container without VFIO_TYPE1_IOMMU; negative errno
 *         otherwise. On failure, upcie_aspace_open() closes what it opened,
 *         and the struct is as after upcie_aspace_close().
 */
static inline int
upcie_aspace_open(struct upcie_aspace *aspace, const struct upcie_aspace_opts *opts)
{
	const struct upcie_aspace_opts defaults = {0};
	uint8_t kind, where;
	uint64_t iova_base;
	size_t nbytes;
	int version = 0;
	int err = 0;

	opts = opts ? opts : &defaults;
	kind = opts->kind;
	nbytes = opts->nbytes;
	where = opts->iova_where;
	iova_base = opts->iova_base;

	upcie_aspace_init(aspace);
	if (!kind) {
		kind = upcie_aspace_kind_auto();
	}
	if (where > UPCIE_ASPACE_IOVA_BASE) {
		return -EINVAL;
	}
	if ((where != UPCIE_ASPACE_IOVA_VA) && (kind != UPCIE_ASPACE_KIND_NONE)) {
		struct hostmem_config config;

		err = hostmem_config_init(&config);
		if (err) {
			return err;
		}
		if (!iova_base || (iova_base & (config.hugepgsz - 1))) {
			return -EINVAL;
		}
	}

	switch (kind) {
	case UPCIE_ASPACE_KIND_IOMMUFD:
		err = iommufd_open(&aspace->iommufd);
		if (err) {
			goto fail;
		}
		err = iommufd_ioas_alloc(&aspace->iommufd);
		if (err) {
			iommufd_close(&aspace->iommufd);
			goto fail;
		}
		break;

	case UPCIE_ASPACE_KIND_TYPE1:
		err = vfio_container_open(&aspace->container);
		if (err) {
			goto fail;
		}
		err = vfio_get_api_version(&aspace->container, &version);
		if (!err && (version != VFIO_API_VERSION)) {
			err = -EINVAL;
		}
		if (!err && (vfio_check_extension(&aspace->container, VFIO_TYPE1_IOMMU) <= 0)) {
			err = -ENOTSUP;
		}
		if (err) {
			vfio_container_close(&aspace->container);
			goto fail;
		}
		break;

	case UPCIE_ASPACE_KIND_NONE:
		break;

	default:
		return -EINVAL;
	}
	aspace->kind = kind;
	if (kind == UPCIE_ASPACE_KIND_NONE) {
		aspace->va_bits = opts->va_bits;
	} else if (where != UPCIE_ASPACE_IOVA_VA) {
		aspace->iova_where = where;
		aspace->iova_base = iova_base;
	}

	if (nbytes) {
		err = upcie_aspace_mem_init(aspace, &aspace->mem, nbytes, 0);
		if (err) {
			upcie_aspace_close(aspace);
			return err;
		}
	}

	return 0;

fail:
	upcie_aspace_init(aspace);
	return err;
}

/**
 * Return whether the memory of the open is at an IOVA equal to its address
 *
 * For type1, upcie_aspace_device_open() maps the memory when it opens the first
 * device, and upcie_aspace_device_close() unmaps it when it closes the last.
 * Call upcie_aspace_mem_at_va() while a device is open: with no device open, it
 * returns 1 for UPCIE_ASPACE_IOVA_VA_OR_BASE, although the map at the next open
 * of a device can map the memory at iova_base.
 */
static inline int
upcie_aspace_mem_at_va(const struct upcie_aspace *aspace)
{
	const struct dmamem *dmem = &aspace->mem.dmem;

	if (aspace->iova_where == UPCIE_ASPACE_IOVA_BASE) {
		return 0;
	}

	return !dmem->size || (dmem->base_iova == (uint64_t)(uintptr_t)dmem->base_va);
}

static inline void
upcie_aspace_group_put(struct upcie_aspace *aspace, int id)
{
	struct upcie_aspace_group *g = NULL;
	int left = 0;

	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		if (aspace->groups[i].refs && (aspace->groups[i].id == id)) {
			g = &aspace->groups[i];
		}
	}
	if (!g || --g->refs) {
		return;
	}
	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		left += aspace->groups[i].refs ? 1 : 0;
	}
	// Closing the last group unsets the IOMMU of the container and removes its mappings
	if (!left) {
		if (aspace->mem_mapped) {
			dmamem_destroy(&aspace->mem.dmem);
			aspace->mem_mapped = 0;
		}
		aspace->iommu_set = 0;
	}
	vfio_group_close(&g->group);
}

/**
 * Get the type1 group of IOMMU group id; on first use, open the group and set
 * its container
 */
static inline int
upcie_aspace_group_get(struct upcie_aspace *aspace, int id, struct vfio_group **group)
{
	struct upcie_aspace_group *g = NULL;
	int err;

	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		if (aspace->groups[i].refs && (aspace->groups[i].id == id)) {
			aspace->groups[i].refs += 1;
			*group = &aspace->groups[i].group;
			return 0;
		}
		if (!g && !aspace->groups[i].refs) {
			g = &aspace->groups[i];
		}
	}
	if (!g) {
		return -ENOSPC;
	}

	err = vfio_group_open(id, &g->group);
	if (err) {
		return err;
	}
	if (vfio_group_get_status(&g->group) < 0) {
		err = -errno;
	} else if (!(g->group.status.flags & VFIO_GROUP_FLAGS_VIABLE)) {
		// A device of the group is bound to a driver other than vfio-pci
		err = -EBUSY;
	} else if (vfio_group_set_container(&g->group, &aspace->container) < 0) {
		err = -errno;
	} else if (!aspace->iommu_set) {
		if (vfio_set_iommu(&aspace->container, VFIO_TYPE1_IOMMU) < 0) {
			err = -errno;
		} else if (aspace->mem.hp_alive) {
			err = upcie_aspace_map_type1(aspace, &aspace->mem);
			aspace->mem_mapped = !err;
		}
	}
	if (err) {
		vfio_group_close(&g->group);
		return err;
	}
	aspace->iommu_set = 1;
	g->id = id;
	g->refs = 1;
	*group = &g->group;

	return 0;
}

/**
 * Open a function in the address space, through the interface of the driver
 * that the function is bound to
 *
 * A function bound to vfio-pci is opened in an address space with an IOMMU:
 * through its device cdev in an iommufd, and through its group in a type1
 * container. A function bound to uio_pci_generic is opened in an address space
 * without an IOMMU, as its DMA is not translated.
 *
 * @return 0 on success; -EINVAL for an address space that is not open, for a
 *         function bound to vfio-pci in an address space without an IOMMU, or
 *         for one bound to uio_pci_generic in an address space with an IOMMU;
 *         -ENODEV for a function bound to no driver, or absent; -EBUSY for one
 *         bound to another kernel driver, and for type1 also when a function of
 *         the same IOMMU group is; -ENOSPC for type1 when the address space has
 *         UPCIE_ASPACE_GROUPS_MAX other groups open; otherwise the negative
 *         errno of opening the group or, for the first device of type1, of
 *         mapping the memory of the open, or the return value of
 *         upcie_device_open_vfio_cdev(), upcie_device_open_vfio_type1() or
 *         upcie_device_open_uio(); on error, dev is closed
 */
static inline int
upcie_aspace_device_open(struct upcie_aspace *aspace, struct upcie_device *dev, const char *bdf)
{
	struct vfio_group *group = NULL;
	char driver[32];
	int uio, id = -1;
	int err;

	upcie_device_init(dev);
	if (!aspace->kind) {
		return -EINVAL;
	}
	err = pci_func_driver(bdf, driver, sizeof(driver));
	if (err) {
		return err;
	}
	uio = !strcmp(driver, "uio_pci_generic");
	if (!uio && strcmp(driver, "vfio-pci")) {
		return driver[0] ? -EBUSY : -ENODEV;
	}
	if (uio != (aspace->kind == UPCIE_ASPACE_KIND_NONE)) {
		return -EINVAL;
	}

	switch (aspace->kind) {
	case UPCIE_ASPACE_KIND_IOMMUFD:
		return upcie_device_open_vfio_cdev(dev, bdf, &aspace->iommufd);

	case UPCIE_ASPACE_KIND_TYPE1:
		err = vfio_device_get_iommu_group_id(bdf, &id);
		if (!err) {
			err = upcie_aspace_group_get(aspace, id, &group);
		}
		if (err) {
			return err;
		}
		err = upcie_device_open_vfio_type1(dev, bdf, group);
		if (err) {
			upcie_aspace_group_put(aspace, id);
		}
		return err;

	default:
		return upcie_device_open_uio(dev, bdf);
	}
}

/**
 * Close a device that upcie_aspace_device_open() opened
 */
static inline void
upcie_aspace_device_close(struct upcie_aspace *aspace, struct upcie_device *dev)
{
	int type1 = dev->backend == UPCIE_BACKEND_VFIO_TYPE1;
	int id = dev->iommu_group;

	upcie_device_close(dev);
	if (type1) {
		upcie_aspace_group_put(aspace, id);
	}
}

/**
 * Allocate nbytes of hugepage memory for the devices of the address space, in
 * addition to the memory of the open
 *
 * In a type1 container, the memory is mapped once, unlike the memory of the
 * open, and upcie_aspace_mem_alloc() needs a device open; the caller frees the
 * memory with upcie_aspace_mem_free() before closing the last device.
 *
 * @return 0 on success; -EINVAL for an address space that is not open; -ENODEV
 *         for type1 without a device open; negative errno otherwise
 */
static inline int
upcie_aspace_mem_alloc(struct upcie_aspace *aspace, struct upcie_aspace_mem *mem, size_t nbytes)
{
	memset(mem, 0, sizeof(*mem));
	mem->dmem.fd = -1;
	if (!aspace->kind || (aspace->kind > UPCIE_ASPACE_KIND_TYPE1)) {
		return -EINVAL;
	}
	if ((aspace->kind == UPCIE_ASPACE_KIND_TYPE1) && !aspace->iommu_set) {
		return -ENODEV;
	}

	return upcie_aspace_mem_init(aspace, mem, nbytes, 1);
}

/**
 * Reserve a range of addresses of nbytes, rounded up to and aligned to granule,
 * and map the dma-buf at its start when the exporter supports mmap
 */
static inline int
upcie_aspace_dmabuf_reserve(struct upcie_aspace_mem *mem, int dmabuf_fd, size_t nbytes,
			    size_t granule)
{
	const int anon = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
	size_t head;
	char *raw;
	void *at;

	mem->va_nbytes = (nbytes + granule - 1) & ~(granule - 1);
	raw = mmap(NULL, mem->va_nbytes + granule, PROT_NONE, anon, -1, 0);
	if (raw == MAP_FAILED) {
		return -errno;
	}
	head = (granule - ((uintptr_t)raw & (granule - 1))) & (granule - 1);
	if (head) {
		munmap(raw, head);
	}
	munmap(raw + head + mem->va_nbytes, granule - head);
	mem->va = raw + head;

	at = mmap(mem->va, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dmabuf_fd, 0);
	if (at != MAP_FAILED) {
		mem->dmem.cpu_va = at;
		return 0;
	}
	// A failed MAP_FIXED mmap() may unmap part of the reservation, so map it again
	at = mmap(mem->va, nbytes, PROT_NONE, anon | MAP_FIXED, -1, 0);

	return (at == MAP_FAILED) ? -errno : 0;
}

/**
 * Map a dma-buf into the address space, for DMA by its devices
 *
 * upcie_aspace_dmabuf_map() reserves a range of addresses for the dma-buf,
 * aligned to the hugepage size, and maps the dma-buf there for the CPU when the
 * exporter supports mmap; otherwise mem.dmem.cpu_va is NULL. In an iommufd,
 * the dma-buf is mapped with IOMMU_IOAS_MAP_FILE at an IOVA equal to that
 * address, which succeeds for dma-bufs that vfio-pci exports. In a type1
 * container, VFIO_IOMMU_MAP_DMA maps the CPU mapping at an IOVA equal to its
 * address, which needs a device open, as for memory of
 * upcie_aspace_mem_alloc(); VFIO_IOMMU_MAP_DMA succeeds when the exporter maps
 * device memory for the CPU, and returns -EFAULT for the host memory of a
 * udmabuf.
 * Without an IOMMU, upcie_aspace_dmabuf_map() reads the bus addresses with
 * dmabuf_import_attach() of the experimental dmabuf_import module, see
 * <upcie/experimental/dmabuf_import.h>, and each hugepage-sized granule of the
 * dma-buf must be contiguous.
 *
 * @return 0 on success, after which upcie_aspace_mem_free() closes dmabuf_fd;
 *         -EINVAL for an address space that is not open; -ENODEV for type1
 *         without a device open; -EOPNOTSUPP for type1 and a dma-buf without
 *         mmap, for a granule that is not contiguous, and when built without
 *         the dmabuf_import UAPI header, whose -ENOTSUP has the same value on
 *         Linux; -ENOENT when the module is not loaded; negative errno
 *         otherwise. On failure, dmabuf_fd stays open, and the caller closes
 *         it.
 */
static inline int
upcie_aspace_dmabuf_map(struct upcie_aspace *aspace, struct upcie_aspace_mem *mem, int dmabuf_fd,
			size_t nbytes)
{
	struct vfio_iommu_type1_dma_map map = {0};
	uint64_t iova, *lut = NULL;
	size_t granule;
	int shift;
	int err;

	memset(mem, 0, sizeof(*mem));
	mem->dmem.fd = -1;
	if (!aspace->kind || (aspace->kind > UPCIE_ASPACE_KIND_TYPE1) || (dmabuf_fd < 0) ||
	    !nbytes) {
		return -EINVAL;
	}
	if ((aspace->kind == UPCIE_ASPACE_KIND_TYPE1) && !aspace->iommu_set) {
		return -ENODEV;
	}
	err = hostmem_config_init(&mem->config);
	if (err) {
		return err;
	}
	granule = (size_t)mem->config.hugepgsz;
	shift = mem->config.hugepgsz_shift;

	err = upcie_aspace_dmabuf_reserve(mem, dmabuf_fd, nbytes, granule);
	if (err) {
		goto fail;
	}
	iova = (uint64_t)(uintptr_t)mem->va;

	switch (aspace->kind) {
	case UPCIE_ASPACE_KIND_IOMMUFD:
		err = iommufd_ioas_map_file(&aspace->iommufd, dmabuf_fd, 0, nbytes,
					    IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE |
						    IOMMU_IOAS_MAP_FIXED_IOVA,
					    &iova);
		if (!err) {
			mem->dmem.iommufd = &aspace->iommufd;
		}
		break;

	case UPCIE_ASPACE_KIND_TYPE1:
		if (!mem->dmem.cpu_va) {
			err = -EOPNOTSUPP;
			break;
		}
		map.argsz = sizeof(map);
		map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
		map.vaddr = iova;
		map.iova = iova;
		map.size = nbytes;
		if (vfio_iommu_map_dma(&aspace->container, &map) < 0) {
			err = -errno;
			break;
		}
		mem->dmem.vfio_container = &aspace->container;
		break;

	default:
		err = dmabuf_import_attach(dmabuf_fd, &mem->import);
		if (err) {
			break;
		}
		lut = calloc(mem->va_nbytes / granule, sizeof(*lut));
		if (!lut) {
			err = -ENOMEM;
			break;
		}
		err = dmabuf_get_granule_lut(&mem->import, lut, mem->va_nbytes / granule, granule);
		if (!err) {
			err = dmamem_registry_init(&mem->dmem.registry, granule, aspace->va_bits,
						   NULL, NULL, NULL, NULL);
		}
		if (!err) {
			mem->dmem.translator = DMAMEM_XLATE_LUT;
			err = dmamem_registry_adopt(&mem->dmem.registry, mem->va, nbytes, lut,
						    shift, NULL);
		}
		free(lut);
		break;
	}
	if (err) {
		goto fail;
	}

	mem->dmem.fd = dmabuf_fd;
	mem->dmem.base_va = mem->va;
	mem->dmem.size = nbytes;
	mem->dmem.base_iova = (mem->dmem.translator == DMAMEM_XLATE_LUT) ? 0 : iova;
	mem->dmem.backing = DMAMEM_BACKING_DMABUF;
	mem->dmabuf_fd = dmabuf_fd;
	mem->dmabuf_alive = 1;

	return 0;

fail:
	// dmabuf_import_detach() would close dmabuf_fd, which stays open on failure;
	// free the pages of the import and close its import_fd instead
	if (mem->import.pages) {
		free(mem->import.pages);
		mem->import.pages = NULL;
		close(mem->import.import_fd);
	}
	upcie_aspace_mem_free(mem);

	return err;
}

#endif /* __UPCIE_ASPACE_H */
