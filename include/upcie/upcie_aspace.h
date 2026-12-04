// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The address space in which devices reach memory
 *
 * struct upcie_aspace is one of the kinds of address space of the device
 * server protocol: the IOAS of an iommufd, a vfio type1 container, or none,
 * where devices reach memory by its physical address. A driver opens one with
 * the memory its devices reach, then opens each device into it with
 * upcie_aspace_device_open(), and builds a dmamem_heap on mem.dmem. The order
 * is the same in every kind; how the device and the memory are reached is the
 * address space's business.
 *
 * The IOMMU isolates groups of devices, not devices, and the kernel holds a
 * group to one owner: every device of an IOMMU group goes into the same address
 * space. Through type1 the address space opens each group once, for all its
 * devices; through iommufd the kernel refuses a device whose group is bound to
 * another iommufd, or attached to another IOAS.
 *
 * In both IOMMU kinds memory is mapped at an IOVA equal to its address, as
 * UPCIE_IPC_IOVA_POLICY_VA describes. A type1 container takes mappings only
 * while a group is in it, so there the memory of the open is mapped when the
 * first device opens and unmapped when the last one closes; mem.dmem is valid
 * from the first device on. Without an IOMMU nothing restricts what a device
 * reaches, and the address space is the memory the driver hands it.
 *
 * @file upcie_aspace.h
 * @version 0.13.0
 */

#ifndef __UPCIE_ASPACE_H
#define __UPCIE_ASPACE_H

#define UPCIE_ASPACE_GROUPS_MAX 32

struct upcie_aspace_group {
	struct vfio_group group; ///< Open while refs is above 0
	int id;                  ///< The IOMMU group's number
	int refs;                ///< Devices opened through it
};

/**
 * Memory that the devices of an address space reach
 */
struct upcie_aspace_mem {
	struct dmamem dmem;           ///< The memory, as dmamem_heap_init() takes it
	struct hostmem_config config; ///< The hugepage size
	struct hostmem_hugepage hp;   ///< TYPE1 and NONE: the hugepage under dmem
	int hp_alive;                 ///< Whether hp is allocated
};

struct upcie_aspace {
	uint8_t kind;                    ///< An enum upcie_ipc_aspace_kind; 0 when not open
	struct iommufd iommufd;          ///< IOMMUFD: the iommufd and its IOAS
	struct vfio_container container; ///< TYPE1: the container
	int iommu_set;                   ///< TYPE1: whether VFIO_SET_IOMMU was done
	struct upcie_aspace_group groups[UPCIE_ASPACE_GROUPS_MAX]; ///< TYPE1
	struct upcie_aspace_mem mem; ///< The memory of the open; none for nbytes 0
	int mem_mapped;              ///< TYPE1: whether mem is mapped into the container
};

/**
 * Release memory of upcie_aspace_mem_alloc(); also one that was zeroed or failed
 */
static inline void
upcie_aspace_mem_free(struct upcie_aspace_mem *mem)
{
	dmamem_destroy(&mem->dmem);
	if (mem->hp_alive) {
		hostmem_hugepage_free(&mem->hp);
		mem->hp_alive = 0;
	}
}

/**
 * The kind of address space that opens on this system: the IOAS of an iommufd
 * where /dev/iommu is usable, a type1 container otherwise
 */
static inline uint8_t
upcie_aspace_kind_auto(void)
{
#ifdef UPCIE_HAVE_IOMMUFD
	if (!access("/dev/iommu", R_OK | W_OK)) {
		return UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	}
#endif
	return UPCIE_IPC_ASPACE_KIND_TYPE1;
}

/**
 * Close an address space whose devices and memory are closed
 */
static inline void
upcie_aspace_close(struct upcie_aspace *aspace)
{
	// Unmapped and freed before the groups and the container go
	upcie_aspace_mem_free(&aspace->mem);
	aspace->mem_mapped = 0;
	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		if (aspace->groups[i].refs) {
			vfio_group_close(&aspace->groups[i].group);
		}
	}
	switch (aspace->kind) {
	case UPCIE_IPC_ASPACE_KIND_IOMMUFD:
		iommufd_destroy(&aspace->iommufd, aspace->iommufd.ioas_id);
		iommufd_close(&aspace->iommufd);
		break;
	case UPCIE_IPC_ASPACE_KIND_TYPE1:
		vfio_container_close(&aspace->container);
		break;
	default:
		break;
	}
	memset(aspace, 0, sizeof(*aspace));
	aspace->iommufd.fd = -1;
	aspace->container.fd = -1;
	aspace->mem.dmem.fd = -1;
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
	if (aspace->kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) {
		return dmamem_from_memfd_at_va(&mem->dmem, &aspace->iommufd, nbytes,
					       (size_t)mem->config.hugepgsz);
	}

	err = hostmem_hugepage_alloc(nbytes, &mem->hp, &mem->config);
	if (err) {
		return err;
	}
	mem->hp_alive = 1;
	if (aspace->kind == UPCIE_IPC_ASPACE_KIND_NONE) {
		err = dmamem_from_hostmem_registry(&mem->dmem, &mem->hp, 0);
	} else if (map) {
		err = dmamem_from_hostmem_type1(&mem->dmem, &aspace->container,
						(uint64_t)(uintptr_t)mem->hp.virt, &mem->hp);
	}
	if (err) {
		hostmem_hugepage_free(&mem->hp);
		mem->hp_alive = 0;
	}

	return err;
}

/**
 * Open an address space with nbytes of hugepage memory its devices reach
 *
 * nbytes is a multiple of the hugepage size, or 0 for no memory. Without an
 * IOMMU the physical addresses come from pagemap, which needs CAP_SYS_ADMIN.
 *
 * @param kind UPCIE_IPC_ASPACE_KIND_IOMMUFD, _TYPE1 or _NONE; 0 for
 *             upcie_aspace_kind_auto()
 *
 * @return 0 on success; -EINVAL for another kind, -ENOTSUP for a container
 *         without type1; negative errno otherwise, with nothing left open
 */
static inline int
upcie_aspace_open(struct upcie_aspace *aspace, uint8_t kind, size_t nbytes)
{
	int version = 0;
	int err = 0;

	memset(aspace, 0, sizeof(*aspace));
	aspace->iommufd.fd = -1;
	aspace->container.fd = -1;
	aspace->mem.dmem.fd = -1;
	if (!kind) {
		kind = upcie_aspace_kind_auto();
	}

	switch (kind) {
	case UPCIE_IPC_ASPACE_KIND_IOMMUFD:
		err = iommufd_open(&aspace->iommufd);
		if (err) {
			return err;
		}
		err = iommufd_ioas_alloc(&aspace->iommufd);
		if (err) {
			iommufd_close(&aspace->iommufd);
			return err;
		}
		break;

	case UPCIE_IPC_ASPACE_KIND_TYPE1:
		err = vfio_container_open(&aspace->container);
		if (err) {
			return err;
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
			return err;
		}
		break;

	case UPCIE_IPC_ASPACE_KIND_NONE:
		break;

	default:
		return -EINVAL;
	}
	aspace->kind = kind;

	if (nbytes) {
		err = upcie_aspace_mem_init(aspace, &aspace->mem, nbytes, 0);
		if (err) {
			upcie_aspace_close(aspace);
			return err;
		}
	}

	return 0;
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
	// The kernel drops the container's IOMMU, and its mappings, with its last group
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
 * The type1 group of IOMMU group id, opened and put in the container on first
 * use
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
			err = dmamem_from_hostmem_type1(&aspace->mem.dmem, &aspace->container,
							(uint64_t)(uintptr_t)aspace->mem.hp.virt,
							&aspace->mem.hp);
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
 * Open a function into the address space, through the interface of the driver
 * it is bound to
 *
 * A function bound to vfio-pci goes into an IOMMU kind, through its device
 * cdev into an iommufd and through its group into a type1 container; one bound
 * to uio_pci_generic goes into the kind without an IOMMU, as its DMA is not
 * translated.
 *
 * @return 0 on success; -EINVAL for an address space that is not open, or a
 *         function whose driver does not fit its kind; -ENODEV for a function
 *         bound to no driver, or absent; -EBUSY for one bound to another kernel
 *         driver; otherwise as the open of upcie_device.h, with dev closed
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
	if (uio != (aspace->kind == UPCIE_IPC_ASPACE_KIND_NONE)) {
		return -EINVAL;
	}

	switch (aspace->kind) {
	case UPCIE_IPC_ASPACE_KIND_IOMMUFD:
		return upcie_device_open_vfio_cdev(dev, bdf, &aspace->iommufd);

	case UPCIE_IPC_ASPACE_KIND_TYPE1:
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
	int type1 = dev->backend == UPCIE_IPC_BACKEND_VFIO_TYPE1;
	int id = dev->iommu_group;

	upcie_device_close(dev);
	if (type1) {
		upcie_aspace_group_put(aspace, id);
	}
}

/**
 * Allocate nbytes more of hugepage memory that the address space's devices
 * reach, beside the memory of the open
 *
 * In a type1 container, unlike the memory of the open, the memory is mapped
 * once and needs a device open: it is freed before the last device closes.
 *
 * @return 0 on success; -ENODEV for type1 without a device open; negative
 *         errno otherwise
 */
static inline int
upcie_aspace_mem_alloc(struct upcie_aspace *aspace, struct upcie_aspace_mem *mem, size_t nbytes)
{
	memset(mem, 0, sizeof(*mem));
	mem->dmem.fd = -1;
	if (!aspace->kind || (aspace->kind > UPCIE_IPC_ASPACE_KIND_TYPE1)) {
		return -EINVAL;
	}
	if ((aspace->kind == UPCIE_IPC_ASPACE_KIND_TYPE1) && !aspace->iommu_set) {
		return -ENODEV;
	}

	return upcie_aspace_mem_init(aspace, mem, nbytes, 1);
}

#endif /* __UPCIE_ASPACE_H */
