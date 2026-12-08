// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A client's DMA memory, made reachable through a device server
 * =============================================================
 *
 * A client of a server translates the addresses of its buffers itself, when it
 * builds commands, and asks the server only to make memory reachable. This
 * file holds that part of a client, for one connection. It attaches to the
 * server's devices, maps the heap once, and makes the client's own memory
 * reachable: with UPCIE_IPC_OP_DMA_MAP; or, when the server passed the
 * descriptor of the address space, an iommufd or a type1 container, by mapping
 * it into the address space and reporting it with UPCIE_IPC_OP_MAP_REPORT; or,
 * in an address space without an IOMMU, by reporting its physical addresses
 * with UPCIE_IPC_OP_MAP_REPORT. Every registration has a region handle.
 *
 * The devices share the address space of the first attachment, and so the
 * heap and every registration, which outlive the device they were made
 * through. A device whose attachment is in another address space is refused.
 *
 * The heap and every registration go into the registry of one dmamem, so
 * dmamem_va_to_iova() on mem->dmem translates an address in any of them with
 * one table load, however many there are and whichever way they were mapped.
 * Registrations inside one mapping share it, refcounted by the registry, so
 * the memory is mapped once. Memory in the heap is reachable from the start,
 * and registering it only takes a reference.
 *
 * Allocations from the heap of up to half of UPCIE_IPC_MEM_CHUNK_NBYTES are
 * carved from chunks of that size, each one allocation of the server's, since
 * the server limits the regions a client holds. A larger allocation is a chunk
 * of its own size.
 *
 * Registration and allocation are not thread-safe, as for the registry;
 * translation is.
 *
 * @file upcie_ipc_mem.h
 * @version 0.13.1
 */

#ifndef __UPCIE_IPC_MEM_H
#define __UPCIE_IPC_MEM_H

/**
 * A mapping this client made, undone when its last registration goes
 */
struct upcie_ipc_mem_map {
	uint64_t vaddr;                 ///< Start, where the registry's backing starts
	uint64_t nbytes;                ///< Length
	uint64_t iova;                  ///< Where the devices reach it
	uint64_t region;                ///< Its region handle
	int reported; ///< 1: reported with UPCIE_IPC_OP_MAP_REPORT; 0: by UPCIE_IPC_OP_DMA_MAP
	struct upcie_ipc_mem_map *next; ///< List linkage
};

/**
 * A chunk of the server's heap, from which upcie_ipc_mem_heap_alloc() carves
 */
struct upcie_ipc_mem_chunk {
	uint64_t vaddr;                   ///< Start, in this process's mapping of the heap
	uint64_t nbytes;                  ///< Length
	uint64_t region;                  ///< Its region handle
	struct dmamem dmem;               ///< Only the size, which heap carves
	struct dmamem_heap heap;          ///< The allocations carved from the chunk
	uint32_t nallocs;                 ///< The allocations not yet freed
	int carved; ///< Taken at a chunk boundary to carve from, so its offsets align in the heap
	struct upcie_ipc_mem_chunk *next; ///< List linkage
};

/**
 * The size of the chunks upcie_ipc_mem_heap_alloc() takes from the server's
 * heap and carves allocations of up to half of it from
 */
#define UPCIE_IPC_MEM_CHUNK_NBYTES (2ULL << 20)

/** Devices one upcie_ipc_mem attaches, as many as a server of upcie_server.h serves */
#define UPCIE_IPC_MEM_DEVS_MAX 64

/**
 * A client's memory for the devices it attaches on one connection
 */
struct upcie_ipc_mem {
	struct dmamem dmem;             ///< Translates the heap and every registration
	struct upcie_ipc_conn *conn;    ///< Not owned
	struct upcie_ipc_attach attach; ///< The reply to the first UPCIE_IPC_OP_ATTACH
	void *heap;                     ///< This process's mapping of the heap, or NULL
	int heap_fd;                    ///< The heap's memfd, or -1
	/** The address space: fd is -1 when not passed, and a type1 container's otherwise */
	struct iommufd aspace;
	struct dmamem_registry_registration *heap_reg; ///< The heap's own registration
	struct upcie_ipc_mem_map *maps;                ///< Mappings made by this client
	struct upcie_ipc_mem_chunk *chunks;            ///< Chunks of the heap, newest first
	uint32_t devs[UPCIE_IPC_MEM_DEVS_MAX];         ///< The attached devices
	uint32_t ndevs;                                ///< Entries in devs
	uint32_t dev_index; ///< The device requests name: an attached one, else the last
};

/**
 * upcie_ipc_mem_register(): map through the server, so that the registration
 * has a region handle, also where this process could map the memory itself
 */
#define UPCIE_IPC_MEM_FLAG_REGION 0x80000000U

/**
 * A copy of the description at an offset in the heap, if it lies in the heap
 * and covers nbytes
 *
 * The description is in memory every client of the device can write, as
 * hostmem_shared_desc_addr() notes. Its header is read once and checked, and
 * the copy holds the entries that cover nbytes, so that a change to the heap
 * after the check reaches no read of this process.
 *
 * @return The copy, to free(), or NULL with errno set to EPROTO, or to ENOMEM
 */
static inline struct hostmem_shared_desc *
upcie_ipc_mem_desc_copy(const struct upcie_ipc_mem *mem, uint64_t offset, uint64_t nbytes)
{
	const uint64_t heap_nbytes = mem->attach.heap_nbytes;
	const struct hostmem_shared_desc *shared;
	struct hostmem_shared_desc hdr, *copy;
	uint64_t room, need = 0;

	if (!mem->heap || (offset & 7) || (offset > heap_nbytes) ||
	    ((heap_nbytes - offset) < sizeof(hdr))) {
		errno = EPROTO;
		return NULL;
	}
	shared = (const void *)((const uint8_t *)mem->heap + offset);
	memcpy(&hdr, shared, sizeof(hdr));
	room = (heap_nbytes - offset - sizeof(hdr)) / sizeof(hdr.phys[0]);

	if ((hdr.version != HOSTMEM_SHARED_DESC_VERSION) || (hdr.nbytes < nbytes)) {
		errno = EPROTO;
		return NULL;
	}
	switch (hdr.kind) {
	case HOSTMEM_SHARED_ARITHMETIC:
		hdr.nphys = 0;
		break;

	case HOSTMEM_SHARED_LUT:
		if ((hdr.gran_shift < 12) || (hdr.gran_shift > 63) || (hdr.nphys > room)) {
			errno = EPROTO;
			return NULL;
		}
		need = (nbytes >> hdr.gran_shift) +
		       ((nbytes & (((uint64_t)1 << hdr.gran_shift) - 1)) ? 1 : 0);
		if (hdr.nphys < need) {
			errno = EPROTO;
			return NULL;
		}
		hdr.nphys = (uint32_t)need;
		hdr.nbytes = nbytes;
		break;

	default:
		errno = EPROTO;
		return NULL;
	}

	copy = malloc(sizeof(*copy) + need * sizeof(copy->phys[0]));
	if (!copy) {
		errno = ENOMEM;
		return NULL;
	}
	*copy = hdr;
	memcpy(copy->phys, shared->phys, need * sizeof(copy->phys[0]));

	return copy;
}

/**
 * Put the translation of [vaddr, vaddr + nbytes) from a description into the
 * registry
 *
 * A table of granules no larger than the registry's is adopted as it is;
 * anything else is resolved to one address per granule of the registry first.
 *
 * @return 0 on success, negative errno as dmamem_registry_adopt()
 */
static inline int
upcie_ipc_mem_adopt(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes,
		    const struct hostmem_shared_desc *desc,
		    struct dmamem_registry_registration **out)
{
	struct dmamem_registry *registry = &mem->dmem.registry;
	uint64_t *lut;
	size_t nlut;
	int err = 0;

	if ((desc->kind == HOSTMEM_SHARED_LUT) &&
	    ((int)desc->gran_shift <= registry->gran_shift)) {
		return dmamem_registry_adopt(registry, vaddr, nbytes, desc->phys,
					     (int)desc->gran_shift, out);
	}

	nlut = dmamem_registry_backing_nlut(registry, nbytes);
	lut = calloc(nlut, sizeof(*lut));
	if (!lut) {
		return -ENOMEM;
	}
	for (size_t i = 0; (i < nlut) && !err; ++i) {
		err = hostmem_shared_desc_addr(desc, (uint64_t)i << registry->gran_shift, 1,
					       &lut[i]);
	}
	if (!err) {
		err = dmamem_registry_adopt(registry, vaddr, nbytes, lut, registry->gran_shift,
					    out);
	}
	free(lut);

	return err;
}

/**
 * Undo a mapping this client made; the server unmaps a reported one
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_dma_unmap() or
 *         upcie_ipc_conn_map_report()
 */
static inline int
upcie_ipc_mem_unmap(struct upcie_ipc_mem *mem, const struct upcie_ipc_mem_map *map)
{
	struct upcie_ipc_map_report report = {
		.hdr = {.dev_index = mem->dev_index},
		.iova = map->iova,
		.nbytes = map->nbytes,
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.removed = 1,
	};

	if (!map->reported) {
		return upcie_ipc_conn_dma_unmap(mem->conn, map->region);
	}

	return upcie_ipc_conn_map_report(mem->conn, &report);
}

/**
 * Map memory of this process into a type1 container at its address
 *
 * type1 has no IOVA allocator, so the address is the IOVA, and the kernel
 * refuses a range that overlaps a mapping in the container.
 *
 * @return 0 on success, negative errno as VFIO_IOMMU_MAP_DMA
 */
static inline int
upcie_ipc_mem_map_type1(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, uint32_t flags,
			uint64_t *iova)
{
	struct vfio_container container = {.fd = mem->aspace.fd};
	struct vfio_iommu_type1_dma_map map = {
		.argsz = sizeof(map),
		.vaddr = (uint64_t)vaddr,
		.iova = (uint64_t)vaddr,
		.size = nbytes,
	};

	if (flags & UPCIE_IPC_DMA_MAP_FLAG_READ) {
		map.flags |= VFIO_DMA_MAP_FLAG_READ;
	}
	if (flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) {
		map.flags |= VFIO_DMA_MAP_FLAG_WRITE;
	}
	if (vfio_iommu_map_dma(&container, &map) < 0) {
		return -errno;
	}
	*iova = map.iova;

	return 0;
}

/**
 * Undo upcie_ipc_mem_map_type1()
 */
static inline void
upcie_ipc_mem_unmap_type1(struct upcie_ipc_mem *mem, uint64_t iova, uint64_t nbytes)
{
	struct vfio_container container = {.fd = mem->aspace.fd};
	struct vfio_iommu_type1_dma_unmap unmap = {
		.argsz = sizeof(unmap),
		.iova = iova,
		.size = nbytes,
	};

	vfio_iommu_unmap_dma(&container, &unmap);
}

/**
 * Map memory of this process into the server's address space, and report it
 *
 * An iommufd maps it at an IOVA of the kernel's choosing, or at its address
 * under UPCIE_IPC_IOVA_POLICY_VA; a type1 container at its address.
 *
 * @return 0 on success, negative errno as iommufd_ioas_map(),
 *         upcie_ipc_mem_map_type1() or upcie_ipc_conn_map_report()
 */
static inline int
upcie_ipc_mem_map_self(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, uint32_t flags,
		       uint64_t *iova, uint64_t *region)
{
	const int type1 = mem->attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_TYPE1;
	struct upcie_ipc_map_report report = {
		.hdr = {.dev_index = mem->dev_index},
		.nbytes = nbytes,
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.flags = flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE),
	};
	int err;

	if (type1) {
		err = upcie_ipc_mem_map_type1(mem, vaddr, nbytes, flags, iova);
	} else {
#ifdef UPCIE_HAVE_IOMMUFD
		uint32_t map_flags = 0;

		if (flags & UPCIE_IPC_DMA_MAP_FLAG_READ) {
			map_flags |= IOMMU_IOAS_MAP_READABLE;
		}
		if (flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) {
			map_flags |= IOMMU_IOAS_MAP_WRITEABLE;
		}
		*iova = 0;
		if (mem->attach.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) {
			map_flags |= IOMMU_IOAS_MAP_FIXED_IOVA;
			*iova = (uint64_t)vaddr;
		}
		err = iommufd_ioas_map(&mem->aspace, (uint64_t)vaddr, nbytes, map_flags, iova);
#else
		err = -ENOTSUP;
#endif
	}
	if (err) {
		return err;
	}

	report.iova = *iova;
	err = upcie_ipc_conn_map_report(mem->conn, &report);
	*region = report.region;
	if (err && type1) {
		upcie_ipc_mem_unmap_type1(mem, *iova, nbytes);
	} else if (err) {
#ifdef UPCIE_HAVE_IOMMUFD
		iommufd_ioas_unmap(&mem->aspace, *iova, nbytes);
#endif
	}

	return err;
}

/**
 * Read the physical address of each page of page_nbytes from va on, from
 * /proc/self/pagemap
 *
 * @return 0 on success, -EPERM when the kernel hides physical addresses from
 *         this process, which lacks CAP_SYS_ADMIN, -EFAULT when a page is not
 *         present, -EINVAL when a page is not physically contiguous or not
 *         aligned to page_nbytes, negative errno as open() or pread()
 */
static inline int
upcie_ipc_mem_pagemap(uint64_t va, uint32_t npages, uint64_t page_nbytes, uint64_t *pages)
{
	const uint64_t pgsz = (uint64_t)sysconf(_SC_PAGESIZE);
	const uint64_t per_page = page_nbytes / pgsz, n = npages * per_page;
	uint64_t entries[512];
	int fd, err = 0;

	if (!per_page || (page_nbytes % pgsz)) {
		return -EINVAL;
	}
	fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	for (uint64_t at = 0; !err && (at < n);) {
		const uint64_t chunk = ((n - at) < 512) ? (n - at) : 512;
		const ssize_t want = (ssize_t)(chunk * sizeof(*entries));
		ssize_t got = pread(fd, entries, (size_t)want,
				    (off_t)(((va / pgsz) + at) * sizeof(*entries)));

		if (got != want) {
			err = (got < 0) ? -errno : -EIO;
			break;
		}
		for (uint64_t i = 0; (i < chunk) && !err; ++i, ++at) {
			const uint64_t phys = (entries[i] & ((1ULL << 55) - 1)) * pgsz;
			const uint64_t page = at / per_page, within = (at % per_page) * pgsz;

			if (!(entries[i] >> 63)) {
				err = -EFAULT;
			} else if (!phys) {
				err = -EPERM;
			} else if (!within) {
				pages[page] = phys;
				err = (phys & (page_nbytes - 1)) ? -EINVAL : 0;
			} else if (phys != pages[page] + within) {
				err = -EINVAL;
			}
		}
	}
	close(fd);

	return err;
}

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

/**
 * Fault in every page of [vaddr, vaddr + nbytes) for writing
 *
 * pagemap gives no frame for a page that was never touched, and anonymous
 * memory that was only read maps the shared zero page, whose frame a device
 * would then write. A kernel before 5.14 lacks MADV_POPULATE_WRITE; the pages
 * are then left as they are.
 *
 * @return 0 on success, negative errno as madvise()
 */
static inline int
upcie_ipc_mem_populate(void *vaddr, uint64_t nbytes)
{
	if (madvise(vaddr, nbytes, MADV_POPULATE_WRITE) && (errno != EINVAL)) {
		return -errno;
	}

	return 0;
}

/**
 * Report memory of this process by its physical addresses, one per granule of
 * the registry, for an address space without an IOMMU
 *
 * @param desc Set to a description of the addresses, for the caller to adopt
 *             and free
 *
 * @return 0 on success, -ENOMEM, negative errno as upcie_ipc_mem_populate(),
 *         upcie_ipc_mem_pagemap() or upcie_ipc_conn_map_report()
 */
static inline int
upcie_ipc_mem_map_pages(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, uint32_t flags,
			struct upcie_ipc_mem_map *map, struct hostmem_shared_desc **desc)
{
	const uint64_t gran = mem->dmem.registry.gran_mask + 1;
	const uint64_t npages = (nbytes + gran - 1) / gran;
	struct upcie_ipc_map_report *report;
	int err;

	*desc = NULL;
	if (npages > UINT32_MAX) {
		return -EMSGSIZE;
	}
	report = calloc(1, sizeof(*report) + npages * sizeof(uint64_t));
	*desc = calloc(1, hostmem_shared_desc_nbytes(npages));
	if (!report || !*desc) {
		free(report);
		free(*desc);
		*desc = NULL;
		return -ENOMEM;
	}
	err = upcie_ipc_mem_populate(vaddr, npages * gran);
	if (!err) {
		err = upcie_ipc_mem_pagemap((uint64_t)vaddr, (uint32_t)npages, gran,
					    (uint64_t *)(report + 1));
	}
	if (!err) {
		report->hdr.dev_index = mem->dev_index;
		report->nbytes = nbytes;
		report->kind = UPCIE_IPC_MAP_KIND_HOST;
		report->flags =
			flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
		report->npages = (uint32_t)npages;
		report->page_nbytes = gran;
		err = upcie_ipc_conn_map_report(mem->conn, report);
	}
	if (!err) {
		(*desc)->version = HOSTMEM_SHARED_DESC_VERSION;
		(*desc)->kind = HOSTMEM_SHARED_LUT;
		(*desc)->nbytes = nbytes;
		(*desc)->nphys = (uint32_t)npages;
		(*desc)->gran_shift = (uint32_t)mem->dmem.registry.gran_shift;
		memcpy((*desc)->phys, report + 1, npages * sizeof(uint64_t));
		map->iova = (*desc)->phys[0];
		map->region = report->region;
	} else {
		free(*desc);
		*desc = NULL;
	}
	free(report);

	return err;
}

/**
 * Undo what this client mapped, hand the chunks of the heap back, unmap the
 * heap, and close the descriptors
 *
 * The connection stays open. The caller must quiesce I/O over the memory
 * first, as for dmamem_unregister().
 */
static inline void
upcie_ipc_mem_term(struct upcie_ipc_mem *mem)
{
	while (mem->chunks) {
		struct upcie_ipc_mem_chunk *c = mem->chunks;

		mem->chunks = c->next;
		upcie_ipc_conn_heap_free(mem->conn, c->vaddr - (uint64_t)mem->heap);
		dmamem_heap_term(&c->heap);
		free(c);
	}
	while (mem->maps) {
		struct upcie_ipc_mem_map *map = mem->maps;
		int err;

		mem->maps = map->next;
		err = upcie_ipc_mem_unmap(mem, map);
		if (err) {
			UPCIE_DEBUG("FAILED: upcie_ipc_mem_unmap(); err(%d)", err);
		}
		free(map);
	}

	dmamem_destroy(&mem->dmem);
	if (mem->heap) {
		munmap(mem->heap, mem->attach.heap_nbytes);
	}
	if (mem->heap_fd >= 0) {
		close(mem->heap_fd);
	}
	if (mem->aspace.fd >= 0) {
		close(mem->aspace.fd);
	}

	memset(mem, 0, sizeof(*mem));
	mem->heap_fd = -1;
	mem->aspace.fd = -1;
}

/**
 * Move the heap to addr, when nothing is mapped there in this process
 *
 * Under UPCIE_IPC_IOVA_POLICY_VA the heap's IOVA is the server's address of
 * it, and memory this process maps gets its own address as IOVA. Mapping the
 * heap at the server's address keeps the two apart. When the address is taken,
 * the heap stays where it is, and a later mapping at the taken address fails
 * as an overlap in the address space.
 */
static inline void
upcie_ipc_mem_heap_move(struct upcie_ipc_mem *mem, uint64_t addr)
{
#ifdef MAP_FIXED_NOREPLACE
	const uint64_t nbytes = mem->attach.heap_nbytes;
	void *moved;

	if (!addr || ((uint64_t)mem->heap == addr)) {
		return;
	}
	moved = mmap((void *)addr, nbytes, PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_FIXED_NOREPLACE, mem->heap_fd, 0);
	if (moved == MAP_FAILED) {
		return;
	}
	// Kernels before 4.17 take the address as a hint
	if ((uint64_t)moved != addr) {
		munmap(moved, nbytes);
		return;
	}
	munmap(mem->heap, nbytes);
	mem->heap = moved;
#else
	(void)mem;
	(void)addr;
#endif
}

/**
 * Set up the translation of a client's memory on a connection
 *
 * Nothing is attached yet; upcie_ipc_mem_attach() attaches the devices.
 *
 * @param mem The client's memory to set up
 * @param conn An open connection, which must outlive mem
 * @param granularity The registry's granule, a power of two; memory is
 *                    registered at addresses aligned to it, and the server
 *                    describes memory it maps in granules of it
 * @param va_bits Bounds the registry's table, as for dmamem_registry_init()
 *
 * @return 0 on success, negative errno as dmamem_registry_init()
 */
static inline int
upcie_ipc_mem_init(struct upcie_ipc_mem *mem, struct upcie_ipc_conn *conn, size_t granularity,
		   int va_bits)
{
	int err;

	memset(mem, 0, sizeof(*mem));
	mem->conn = conn;
	mem->heap_fd = -1;
	mem->aspace.fd = -1;

	err = dmamem_registry_init(&mem->dmem.registry, granularity, va_bits, NULL, NULL, NULL,
				   NULL);
	if (err) {
		return err;
	}
	mem->dmem.fd = -1;
	mem->dmem.backing = DMAMEM_BACKING_HOSTMEM;
	mem->dmem.translator = DMAMEM_XLATE_LUT;

	return 0;
}

/**
 * Map the heap that the first attachment passed, and put it in the registry
 *
 * @return 0 on success, -EPROTO when the heap's memfd is shorter than
 *         heap_nbytes or not sealed with F_SEAL_SHRINK and F_SEAL_GROW, or its
 *         description is not readable, negative errno as fstat(), mmap() or
 *         dmamem_registry_adopt(); on error the heap is not mapped
 */
static inline int
upcie_ipc_mem_heap_map(struct upcie_ipc_mem *mem)
{
	const int want = F_SEAL_SHRINK | F_SEAL_GROW;
	struct hostmem_shared_desc *desc;
	struct stat st;
	int err, seals;

	// A heap that could shrink, or that is shorter than the reply says, faults
	// this process on access; F_GET_SEALS fails for a file that is no memfd
	if (fstat(mem->heap_fd, &st)) {
		return -errno;
	}
	seals = fcntl(mem->heap_fd, F_GET_SEALS);
	if (((uint64_t)st.st_size < mem->attach.heap_nbytes) || (seals < 0) ||
	    ((seals & want) != want)) {
		return -EPROTO;
	}
	mem->heap = mmap(NULL, mem->attach.heap_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED,
			 mem->heap_fd, 0);
	if (mem->heap == MAP_FAILED) {
		mem->heap = NULL;
		return -errno;
	}
	desc = upcie_ipc_mem_desc_copy(mem, mem->attach.heap_desc_offset, mem->attach.heap_nbytes);
	if (desc && (mem->attach.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) &&
	    (desc->kind == HOSTMEM_SHARED_ARITHMETIC)) {
		upcie_ipc_mem_heap_move(mem, desc->base_addr);
	}
	err = desc ? upcie_ipc_mem_adopt(mem, mem->heap, mem->attach.heap_nbytes, desc,
					 &mem->heap_reg)
		   : -errno;
	free(desc);
	if (err) {
		munmap(mem->heap, mem->attach.heap_nbytes);
		mem->heap = NULL;
		return err;
	}
	mem->dmem.base_va = mem->heap;
	mem->dmem.cpu_va = mem->heap;
	mem->dmem.size = mem->attach.heap_nbytes;

	return 0;
}

/**
 * Whether a reply to UPCIE_IPC_OP_ATTACH gives the address space and the heap
 * of an earlier one
 *
 * A device's own address space, UPCIE_IPC_ASPACE_KIND_DEVICE, is never shared.
 */
static inline int
upcie_ipc_mem_attach_same(const struct upcie_ipc_attach *a, const struct upcie_ipc_attach *b)
{
	return (a->aspace_kind != UPCIE_IPC_ASPACE_KIND_DEVICE) && (a->aspace == b->aspace) &&
	       (a->aspace_kind == b->aspace_kind) && (a->iova_policy == b->iova_policy) &&
	       (a->ioas_id == b->ioas_id) && (a->aspace_fd == b->aspace_fd) &&
	       (a->arrangement == b->arrangement) && (a->heap_nbytes == b->heap_nbytes) &&
	       (a->heap_desc_offset == b->heap_desc_offset);
}

/**
 * Attach to a device of the server
 *
 * The first attachment maps the heap, under UPCIE_IPC_IOVA_POLICY_VA at the
 * server's address of it when that is free in this process, as
 * upcie_ipc_mem_heap_move() describes. A later attachment must give the same
 * address space and heap, which the device then shares. Attaching an attached
 * device changes nothing.
 *
 * @param mem The client's memory
 * @param dev_index The device
 *
 * @return 0 on success, -EXDEV when the device's attachment is in another
 *         address space, -ENOSPC past UPCIE_IPC_MEM_DEVS_MAX, -EPROTO when the
 *         heap's description is not readable, negative errno as
 *         upcie_ipc_conn_attach(); on error the device is not attached here,
 *         and the server may hold an attachment to it until the connection
 *         closes
 */
static inline int
upcie_ipc_mem_attach(struct upcie_ipc_mem *mem, uint32_t dev_index)
{
	struct upcie_ipc_attach attach = {0};
	int err, heap_fd = -1, aspace_fd = -1;

	for (uint32_t i = 0; i < mem->ndevs; ++i) {
		if (mem->devs[i] == dev_index) {
			return 0;
		}
	}
	if (mem->ndevs == UPCIE_IPC_MEM_DEVS_MAX) {
		return -ENOSPC;
	}

	err = upcie_ipc_conn_attach(mem->conn, dev_index, &attach, &heap_fd, &aspace_fd);
	if (err) {
		return err;
	}

	if (mem->attach.aspace_kind) {
		if (heap_fd >= 0) {
			close(heap_fd);
		}
		if (aspace_fd >= 0) {
			close(aspace_fd);
		}
		if (!upcie_ipc_mem_attach_same(&mem->attach, &attach)) {
			return -EXDEV;
		}
	} else {
		mem->attach = attach;
		mem->heap_fd = heap_fd;
		mem->aspace.fd = aspace_fd;
		mem->aspace.ioas_id = attach.ioas_id;
		err = attach.heap_nbytes ? upcie_ipc_mem_heap_map(mem) : 0;
		if (err) {
			if (heap_fd >= 0) {
				close(heap_fd);
			}
			if (aspace_fd >= 0) {
				close(aspace_fd);
			}
			memset(&mem->attach, 0, sizeof(mem->attach));
			mem->heap_fd = -1;
			mem->aspace.fd = -1;
			return err;
		}
	}

	if (!mem->ndevs) {
		mem->dev_index = dev_index;
	}
	mem->devs[mem->ndevs++] = dev_index;

	return 0;
}

/**
 * Detach from a device, with UPCIE_IPC_OP_DETACH
 *
 * The client destroys its channels on the device first. The heap and the
 * registrations stay, and requests name another attached device; with no
 * device left, requests still name the last one.
 *
 * @return 0 on success, -ENOENT when the device is not attached, negative
 *         errno as upcie_ipc_conn_detach(), and then the device stays attached
 */
static inline int
upcie_ipc_mem_detach(struct upcie_ipc_mem *mem, uint32_t dev_index)
{
	for (uint32_t i = 0; i < mem->ndevs; ++i) {
		int err;

		if (mem->devs[i] != dev_index) {
			continue;
		}
		err = upcie_ipc_conn_detach(mem->conn, dev_index);
		if (err) {
			return err;
		}
		mem->devs[i] = mem->devs[--mem->ndevs];
		if ((mem->dev_index == dev_index) && mem->ndevs) {
			mem->dev_index = mem->devs[0];
		}
		return 0;
	}

	return -ENOENT;
}

/**
 * Make memory reachable by the devices, and translatable through mem->dmem
 *
 * Memory inside a live registration, the heap included, only takes a
 * reference. Other memory is mapped once: by this process when the server
 * passed an iommufd or a type1 container and the memory is not a dma-buf;
 * not at all in an address space without an IOMMU when there is no fd, where
 * this process reports the physical addresses of memory it keeps pinned, as
 * hugetlb memory, one per granule of the registry; and otherwise by the
 * server, from fd. Every attached device reaches it.
 *
 * @param mem The client's memory
 * @param vaddr Start, aligned to the registry's granule; for device memory,
 *              the device pointer
 * @param nbytes Length
 * @param fd The memfd or dma-buf that vaddr maps, or -1 for memory that only
 *           this process can map
 * @param fd_offset Where in fd the memory at vaddr starts
 * @param flags UPCIE_IPC_DMA_MAP_FLAG_READ and _WRITE, _DMABUF when fd is a
 *              dma-buf, and UPCIE_IPC_MEM_FLAG_REGION; a dma-buf goes at an
 *              IOVA of the server's choosing, as the server may map it for
 *              other devices and clients
 *
 * @return 0 on success, -ENODEV before a device is attached, -EEXIST when the
 *         range partly overlaps a registration, -EOPNOTSUPP when memory
 *         without fd cannot be mapped by this process, -EPROTO when the
 *         server's description does not cover the range, negative errno as
 *         upcie_ipc_conn_dma_map(), iommufd_ioas_map(), upcie_ipc_mem_pagemap(),
 *         upcie_ipc_conn_map_report() or dmamem_registry_adopt()
 */
static inline int
upcie_ipc_mem_register(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, int fd,
		       uint64_t fd_offset, uint32_t flags)
{
	struct dmamem_registry *registry = &mem->dmem.registry;
	const struct hostmem_shared_desc *desc = NULL;
	struct hostmem_shared_desc *paged = NULL, *copied = NULL;
	struct hostmem_shared_desc linear;
	struct upcie_ipc_mem_map *map;
	const uint64_t va = (uint64_t)vaddr;
	int err;

	if (!vaddr || !nbytes || (nbytes > (UINT64_MAX - va)) || (va & registry->gran_mask) ||
	    !(flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE))) {
		return -EINVAL;
	}
	if (!mem->attach.aspace_kind) {
		return -ENODEV;
	}
	if (dmamem_registry_backing_find(registry, va, nbytes)) {
		return dmamem_registry_add(registry, vaddr, nbytes, NULL);
	}
	if (dmamem_registry_backing_overlaps(registry, va, nbytes)) {
		return -EEXIST;
	}

	map = calloc(1, sizeof(*map));
	if (!map) {
		return -ENOMEM;
	}
	map->vaddr = va;
	map->nbytes = nbytes;

	if ((mem->aspace.fd >= 0) &&
	    ((mem->attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) ||
	     (mem->attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_TYPE1)) &&
	    !(flags & (UPCIE_IPC_DMA_MAP_FLAG_DMABUF | UPCIE_IPC_MEM_FLAG_REGION))) {
		map->reported = 1;
		err = upcie_ipc_mem_map_self(mem, vaddr, nbytes, flags, &map->iova, &map->region);
	} else if ((fd < 0) && (mem->attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_NONE) &&
		   !(flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF)) {
		map->reported = 1;
		err = upcie_ipc_mem_map_pages(mem, vaddr, nbytes, flags, map, &paged);
		desc = paged;
	} else if (fd >= 0) {
		const int va_policy = mem->attach.iova_policy == UPCIE_IPC_IOVA_POLICY_VA;
		const int dmabuf = !!(flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF);
		struct upcie_ipc_dma_map cmd = {
			.hdr = {.dev_index = mem->dev_index},
			.flags = (flags & ~UPCIE_IPC_MEM_FLAG_REGION) |
				 ((va_policy && dmabuf) ? UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA : 0),
			.offset = fd_offset,
			.address = (va_policy && !dmabuf) ? va : 0,
			.size = nbytes,
			.page_size = (uint32_t)(registry->gran_mask + 1),
		};

		err = upcie_ipc_conn_dma_map(mem->conn, &cmd, fd);
		map->iova = cmd.address;
		map->region = cmd.region;
		if (!err && (cmd.desc_offset != UPCIE_IPC_DMA_MAP_NO_DESC)) {
			copied = upcie_ipc_mem_desc_copy(mem, cmd.desc_offset, nbytes);
			desc = copied;
			if (!desc) {
				err = -errno;
				upcie_ipc_mem_unmap(mem, map);
			}
		}
	} else {
		err = -EOPNOTSUPP;
	}
	if (err) {
		free(map);
		return err;
	}

	if (!desc) {
		hostmem_shared_desc_fill_arithmetic(&linear, nbytes, map->iova);
		desc = &linear;
	}
	err = upcie_ipc_mem_adopt(mem, vaddr, nbytes, desc, NULL);
	free(paged);
	free(copied);
	if (err) {
		upcie_ipc_mem_unmap(mem, map);
		free(map);
		return err;
	}

	map->next = mem->maps;
	mem->maps = map;

	return 0;
}

/**
 * Name registered memory as a request names it, by region handle and offset
 *
 * @param mem The client's memory
 * @param vaddr Start of the range
 * @param nbytes Length of the range
 * @param buf Set to the range
 *
 * @return 0 on success, -ENOENT when no mapping with a region handle nor a
 *         chunk of the heap covers the range, as for memory this process
 *         mapped itself
 */
static inline int
upcie_ipc_mem_region(const struct upcie_ipc_mem *mem, const void *vaddr, uint64_t nbytes,
		     struct upcie_ipc_ring_buf *buf)
{
	const uint64_t va = (uint64_t)vaddr;

	for (const struct upcie_ipc_mem_map *map = mem->maps; map; map = map->next) {
		if (map->region && (va >= map->vaddr) && (va - map->vaddr < map->nbytes) &&
		    (nbytes <= map->nbytes - (va - map->vaddr))) {
			buf->region = map->region;
			buf->offset = va - map->vaddr;
			buf->nbytes = nbytes;
			return 0;
		}
	}
	for (const struct upcie_ipc_mem_chunk *c = mem->chunks; c; c = c->next) {
		if ((va >= c->vaddr) && (va - c->vaddr < c->nbytes) &&
		    (nbytes <= c->nbytes - (va - c->vaddr))) {
			buf->region = c->region;
			buf->offset = va - c->vaddr;
			buf->nbytes = nbytes;
			return 0;
		}
	}

	return -ENOENT;
}

/**
 * Drop a registration made by upcie_ipc_mem_register()
 *
 * The mapping behind it is undone when its last registration goes. The caller
 * must quiesce I/O over the range first, as for dmamem_unregister().
 *
 * @param mem The client's memory
 * @param vaddr The address that was registered
 *
 * @return 0 on success, -EINVAL when nothing was registered at vaddr, negative
 *         errno as upcie_ipc_mem_unmap(), in which case the registration is
 *         gone and the mapping may remain
 */
static inline int
upcie_ipc_mem_unregister(struct upcie_ipc_mem *mem, void *vaddr)
{
	struct dmamem_registry *registry = &mem->dmem.registry;
	struct dmamem_registry_registration *reg;
	struct upcie_ipc_mem_map **prev, *map;
	uint64_t base;
	int last, err;

	/* The heap's registration is the oldest, so it is the last in the list */
	for (reg = registry->list; reg && (reg->vaddr != (uint64_t)vaddr); reg = reg->next) {
	}
	if (!reg || (reg == mem->heap_reg)) {
		return -EINVAL;
	}
	base = reg->backing->base;
	last = reg->backing->rc == 1;

	err = dmamem_registry_remove(registry, vaddr);
	if (err || !last) {
		return err;
	}

	for (prev = &mem->maps; (map = *prev) && (map->vaddr != base); prev = &map->next) {
	}
	if (!map) {
		return 0;
	}
	*prev = map->next;
	err = upcie_ipc_mem_unmap(mem, map);
	free(map);

	return err;
}

/**
 * A chunk of nbytes from the server's heap, at the front of mem->chunks
 *
 * @return The chunk, or NULL with errno set
 */
static inline struct upcie_ipc_mem_chunk *
upcie_ipc_mem_chunk_alloc(struct upcie_ipc_mem *mem, uint64_t nbytes, uint64_t align)
{
	const uint64_t heap_nbytes = mem->attach.heap_nbytes;
	struct upcie_ipc_mem_chunk *c;
	uint64_t offset = 0;
	int err;

	c = calloc(1, sizeof(*c));
	if (!c) {
		errno = ENOMEM;
		return NULL;
	}
	err = upcie_ipc_conn_heap_alloc(mem->conn, nbytes, align, &offset, &c->region);
	if (!err && ((offset > heap_nbytes) || (nbytes > (heap_nbytes - offset)))) {
		upcie_ipc_conn_heap_free(mem->conn, offset);
		err = -EPROTO;
	}
	if (!err) {
		c->vaddr = (uint64_t)mem->heap + offset;
		c->nbytes = nbytes;
		c->dmem.size = nbytes;
		err = dmamem_heap_init(&c->heap, &c->dmem, 4096);
		if (err) {
			upcie_ipc_conn_heap_free(mem->conn, offset);
		}
	}
	if (err) {
		free(c);
		errno = -err;
		return NULL;
	}
	c->next = mem->chunks;
	mem->chunks = c;

	return c;
}

/**
 * Allocate memory from the server's heap
 *
 * An allocation of up to half of UPCIE_IPC_MEM_CHUNK_NBYTES, with an alignment
 * of up to UPCIE_IPC_MEM_CHUNK_NBYTES, is carved from a chunk. A larger one is
 * a chunk of its own size, and so is a small one when the server has no whole
 * chunk left. Name the memory in requests with upcie_ipc_mem_region().
 *
 * @param mem The client's memory
 * @param nbytes Length
 * @param align Alignment, or 0 for 4096
 *
 * @return The memory, reachable and translatable already, or NULL with errno
 *         set: EOPNOTSUPP without a heap, EINVAL for a zero nbytes or an
 *         alignment that is not a power of two, EPROTO when the server gives
 *         an offset outside the heap, otherwise as upcie_ipc_conn_heap_alloc()
 */
static inline void *
upcie_ipc_mem_heap_alloc(struct upcie_ipc_mem *mem, uint64_t nbytes, uint64_t align)
{
	const int carve = (nbytes <= UPCIE_IPC_MEM_CHUNK_NBYTES / 2) &&
			  (align <= UPCIE_IPC_MEM_CHUNK_NBYTES);
	struct upcie_ipc_mem_chunk *c = NULL;
	size_t offset = 0;
	int err = -ENOMEM;

	if (!mem->heap) {
		errno = EOPNOTSUPP;
		return NULL;
	}
	align = align ? align : 4096;
	if (!nbytes || (align & (align - 1))) {
		errno = EINVAL;
		return NULL;
	}

	for (c = mem->chunks; c && carve; c = c->next) {
		if (!c->carved) {
			continue;
		}
		err = dmamem_heap_alloc_aligned(&c->heap, nbytes, align, &offset);
		if (err != -ENOMEM) {
			break;
		}
	}
	if (err == -ENOMEM) {
		c = carve ? upcie_ipc_mem_chunk_alloc(mem, UPCIE_IPC_MEM_CHUNK_NBYTES,
						      UPCIE_IPC_MEM_CHUNK_NBYTES)
			  : NULL;
		if (c) {
			c->carved = 1;
		} else {
			c = upcie_ipc_mem_chunk_alloc(mem, (nbytes + 4095) & ~4095ULL, align);
		}
		err = c ? dmamem_heap_alloc_aligned(&c->heap, nbytes, align, &offset) : -errno;
	}
	if (err) {
		errno = -err;
		return NULL;
	}
	c->nallocs += 1;

	return (uint8_t *)c->vaddr + offset;
}

/**
 * Hand memory from upcie_ipc_mem_heap_alloc() back
 *
 * A chunk with nothing left in it goes back to the server, except the only
 * chunk when allocations are carved from it, as the next allocation would ask
 * for such a chunk again.
 *
 * @return 0 on success, -EINVAL when vaddr is in no chunk, negative errno as
 *         upcie_ipc_conn_heap_free(), and then the memory stays allocated
 */
static inline int
upcie_ipc_mem_heap_free(struct upcie_ipc_mem *mem, void *vaddr)
{
	const uint64_t va = (uint64_t)vaddr;
	struct upcie_ipc_mem_chunk **prev, *c;
	int err;

	for (prev = &mem->chunks; (c = *prev); prev = &c->next) {
		if ((va >= c->vaddr) && (va - c->vaddr < c->nbytes)) {
			break;
		}
	}
	if (!c) {
		return -EINVAL;
	}
	if ((c->nallocs > 1) || (c->carved && (c == mem->chunks) && !c->next)) {
		dmamem_heap_free(&c->heap, va - c->vaddr);
		c->nallocs -= 1;
		return 0;
	}
	err = upcie_ipc_conn_heap_free(mem->conn, c->vaddr - (uint64_t)mem->heap);
	if (err) {
		return err;
	}
	*prev = c->next;
	dmamem_heap_term(&c->heap);
	free(c);

	return 0;
}

#endif /* __UPCIE_IPC_MEM_H */
