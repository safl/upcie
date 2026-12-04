// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A client's DMA memory, made reachable through a device server
 * =============================================================
 *
 * A client of a server translates the addresses of its buffers itself, when it
 * builds commands, and asks the server only to make memory reachable. This
 * file holds that part of a client. It attaches to a device, maps the heap,
 * and makes the client's own memory reachable, either with
 * UPCIE_IPC_OP_DMA_MAP or, when the server passed the address space's
 * descriptor, by mapping it into the address space and reporting it with
 * UPCIE_IPC_OP_MAP_REPORT.
 *
 * The heap and every registration go into the registry of one dmamem, so
 * dmamem_va_to_iova() on mem->dmem translates an address in any of them with
 * one table load, however many there are and whichever way they were mapped.
 * Registrations inside one mapping share it, refcounted by the registry, so
 * the memory is mapped once. Memory in the heap is reachable from the start,
 * and registering it only takes a reference.
 *
 * Registration is not thread-safe, as for the registry; translation is.
 *
 * @file upcie_ipc_mem.h
 * @version 0.13.0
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
	uint64_t region;                ///< Its region handle, 0 when reported
	int reported;                   ///< 1: mapped by this process; 0: by UPCIE_IPC_OP_DMA_MAP
	struct upcie_ipc_mem_map *next; ///< List linkage
};

/**
 * A client's memory for one device of a server
 */
struct upcie_ipc_mem {
	struct dmamem dmem;             ///< Translates the heap and every registration
	struct upcie_ipc_conn *conn;    ///< Not owned
	struct upcie_ipc_attach attach; ///< The reply to UPCIE_IPC_OP_ATTACH
	void *heap;                     ///< This process's mapping of the heap, or NULL
	int heap_fd;                    ///< The heap's memfd, or -1
	struct iommufd aspace;          ///< The address space; fd is -1 when it was not passed
	struct dmamem_registry_registration *heap_reg; ///< The heap's own registration
	struct upcie_ipc_mem_map *maps;                ///< Mappings made by this client
	uint32_t dev_index;                            ///< The device of upcie_ipc_mem_init()
};

/**
 * upcie_ipc_mem_register(): map through the server, so that the registration
 * has a region handle, also where this process could map the memory itself
 */
#define UPCIE_IPC_MEM_FLAG_REGION 0x80000000U

/**
 * The description at an offset in the heap, if it lies in the heap and covers
 * nbytes
 *
 * The description is in memory every client of the device can write, as
 * hostmem_shared_desc_addr() notes, so this checks that reading it stays in
 * the heap, not that the server wrote it.
 *
 * @return The description, or NULL with errno set to EPROTO
 */
static inline const struct hostmem_shared_desc *
upcie_ipc_mem_desc_at(const struct upcie_ipc_mem *mem, uint64_t offset, uint64_t nbytes)
{
	const uint64_t heap_nbytes = mem->attach.heap_nbytes;
	const struct hostmem_shared_desc *desc;
	uint64_t room, need;

	if (!mem->heap || (offset & 7) || (offset > heap_nbytes) ||
	    ((heap_nbytes - offset) < sizeof(*desc))) {
		errno = EPROTO;
		return NULL;
	}
	desc = (const void *)((const uint8_t *)mem->heap + offset);
	room = (heap_nbytes - offset - sizeof(*desc)) / sizeof(desc->phys[0]);

	if ((desc->version != HOSTMEM_SHARED_DESC_VERSION) || (desc->nbytes < nbytes)) {
		errno = EPROTO;
		return NULL;
	}

	switch (desc->kind) {
	case HOSTMEM_SHARED_ARITHMETIC:
		return desc;

	case HOSTMEM_SHARED_LUT:
		if ((desc->gran_shift < 12) || (desc->gran_shift > 63) || (desc->nphys > room)) {
			break;
		}
		need = (nbytes >> desc->gran_shift) +
		       ((nbytes & (((uint64_t)1 << desc->gran_shift) - 1)) ? 1 : 0);
		if (desc->nphys < need) {
			break;
		}
		return desc;
	}

	errno = EPROTO;
	return NULL;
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
 * Map memory of this process into the server's address space, and report it
 *
 * @return 0 on success, negative errno as iommufd_ioas_map() or
 *         upcie_ipc_conn_map_report()
 */
static inline int
upcie_ipc_mem_map_self(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, uint32_t flags,
		       uint64_t *iova)
{
#ifdef UPCIE_HAVE_IOMMUFD
	struct upcie_ipc_map_report report = {.nbytes = nbytes, .kind = UPCIE_IPC_MAP_KIND_HOST};
	uint32_t map_flags = 0;
	int err;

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
	if (err) {
		return err;
	}

	report.iova = *iova;
	err = upcie_ipc_conn_map_report(mem->conn, &report);
	if (err) {
		iommufd_ioas_unmap(&mem->aspace, *iova, nbytes);
	}

	return err;
#else
	(void)mem;
	(void)vaddr;
	(void)nbytes;
	(void)flags;
	(void)iova;

	return -ENOTSUP;
#endif
}

/**
 * Undo what this client mapped, unmap the heap, and close the descriptors
 *
 * The connection stays open. The caller must quiesce I/O over the memory
 * first, as for dmamem_unregister().
 */
static inline void
upcie_ipc_mem_term(struct upcie_ipc_mem *mem)
{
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
 * Attach to a device, map its heap, and set up the translation
 *
 * Under UPCIE_IPC_IOVA_POLICY_VA, a heap described by base address is mapped
 * at that address when it is free in this process, as
 * upcie_ipc_mem_heap_move() describes.
 *
 * @param mem The client's memory to set up
 * @param conn An open connection, which must outlive mem
 * @param dev_index The device
 * @param granularity The registry's granule, a power of two; memory is
 *                    registered at addresses aligned to it, and the server
 *                    describes memory it maps in granules of it
 * @param va_bits Bounds the registry's table, as for dmamem_registry_init()
 *
 * @return 0 on success, -EPROTO when the heap's description is not readable,
 *         negative errno as upcie_ipc_conn_attach() or dmamem_registry_init();
 *         on error nothing is left open
 */
static inline int
upcie_ipc_mem_init(struct upcie_ipc_mem *mem, struct upcie_ipc_conn *conn, uint32_t dev_index,
		   size_t granularity, int va_bits)
{
	const struct hostmem_shared_desc *desc;
	int err;

	memset(mem, 0, sizeof(*mem));
	mem->conn = conn;
	mem->dev_index = dev_index;
	mem->heap_fd = -1;
	mem->aspace.fd = -1;

	err = upcie_ipc_conn_attach(conn, dev_index, &mem->attach, &mem->heap_fd, &mem->aspace.fd);
	if (err) {
		return err;
	}
	mem->aspace.ioas_id = mem->attach.ioas_id;

	err = dmamem_registry_init(&mem->dmem.registry, granularity, va_bits, NULL, NULL, NULL,
				   NULL);
	if (err) {
		goto failed;
	}
	mem->dmem.fd = -1;
	mem->dmem.backing = DMAMEM_BACKING_HOSTMEM;
	mem->dmem.translator = DMAMEM_XLATE_LUT;

	if (!mem->attach.heap_nbytes) {
		return 0;
	}

	mem->heap = mmap(NULL, mem->attach.heap_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED,
			 mem->heap_fd, 0);
	if (mem->heap == MAP_FAILED) {
		mem->heap = NULL;
		err = -errno;
		goto failed;
	}
	desc = upcie_ipc_mem_desc_at(mem, mem->attach.heap_desc_offset, mem->attach.heap_nbytes);
	if (!desc) {
		err = -EPROTO;
		goto failed;
	}
	if ((mem->attach.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) &&
	    (desc->kind == HOSTMEM_SHARED_ARITHMETIC)) {
		upcie_ipc_mem_heap_move(mem, desc->base_addr);
		desc = upcie_ipc_mem_desc_at(mem, mem->attach.heap_desc_offset,
					     mem->attach.heap_nbytes);
		if (!desc) {
			err = -EPROTO;
			goto failed;
		}
	}
	err = upcie_ipc_mem_adopt(mem, mem->heap, mem->attach.heap_nbytes, desc, &mem->heap_reg);
	if (err) {
		goto failed;
	}
	mem->dmem.base_va = mem->heap;
	mem->dmem.cpu_va = mem->heap;
	mem->dmem.size = mem->attach.heap_nbytes;

	return 0;

failed:
	upcie_ipc_mem_term(mem);

	return err;
}

/**
 * Make memory reachable by the devices, and translatable through mem->dmem
 *
 * Memory inside a live registration, the heap included, only takes a
 * reference. Other memory is mapped once: by this process when the server
 * passed an iommufd and the memory is not a dma-buf, and otherwise by the
 * server, from fd.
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
 * @return 0 on success, -EEXIST when the range partly overlaps a
 *         registration, -EOPNOTSUPP when memory without fd cannot be mapped by
 *         this process, -EPROTO when the server's description does not cover
 *         the range, negative errno as upcie_ipc_conn_dma_map(),
 *         iommufd_ioas_map() or dmamem_registry_adopt()
 */
static inline int
upcie_ipc_mem_register(struct upcie_ipc_mem *mem, void *vaddr, uint64_t nbytes, int fd,
		       uint64_t fd_offset, uint32_t flags)
{
	struct dmamem_registry *registry = &mem->dmem.registry;
	const struct hostmem_shared_desc *desc = NULL;
	struct hostmem_shared_desc linear;
	struct upcie_ipc_mem_map *map;
	const uint64_t va = (uint64_t)vaddr;
	int err;

	if (!vaddr || !nbytes || (nbytes > (UINT64_MAX - va)) || (va & registry->gran_mask) ||
	    !(flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE))) {
		return -EINVAL;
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

	if ((mem->aspace.fd >= 0) && (mem->attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) &&
	    !(flags & (UPCIE_IPC_DMA_MAP_FLAG_DMABUF | UPCIE_IPC_MEM_FLAG_REGION))) {
		map->reported = 1;
		err = upcie_ipc_mem_map_self(mem, vaddr, nbytes, flags, &map->iova);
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
			desc = upcie_ipc_mem_desc_at(mem, cmd.desc_offset, nbytes);
			if (!desc) {
				upcie_ipc_mem_unmap(mem, map);
				err = -EPROTO;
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
 * @return 0 on success, -ENOENT when no mapping with a region handle covers
 *         the range, as for memory this process mapped itself; memory from
 *         upcie_ipc_mem_heap_alloc() is named by the region it gives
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
 * Allocate memory from the server's heap
 *
 * @param mem The client's memory
 * @param nbytes Length
 * @param align Alignment, or 0 for the heap's
 * @param region Set to the allocation's region handle, which names it in
 *               requests at offset 0; or NULL
 *
 * @return The memory, reachable and translatable already, or NULL with errno
 *         set: EOPNOTSUPP without a heap, EPROTO when the server gives an
 *         offset outside the heap, otherwise as upcie_ipc_conn_heap_alloc()
 */
static inline void *
upcie_ipc_mem_heap_alloc(struct upcie_ipc_mem *mem, uint64_t nbytes, uint64_t align,
			 uint64_t *region)
{
	const uint64_t heap_nbytes = mem->attach.heap_nbytes;
	uint64_t offset = 0;
	int err;

	if (!mem->heap) {
		errno = EOPNOTSUPP;
		return NULL;
	}

	err = upcie_ipc_conn_heap_alloc(mem->conn, nbytes, align, &offset, region);
	if (err) {
		errno = -err;
		return NULL;
	}
	if ((offset > heap_nbytes) || (nbytes > (heap_nbytes - offset))) {
		upcie_ipc_conn_heap_free(mem->conn, offset);
		errno = EPROTO;
		return NULL;
	}

	return (uint8_t *)mem->heap + offset;
}

/**
 * Hand memory from upcie_ipc_mem_heap_alloc() back
 *
 * @return 0 on success, -EINVAL when vaddr is not in the heap, negative errno
 *         as upcie_ipc_conn_heap_free()
 */
static inline int
upcie_ipc_mem_heap_free(struct upcie_ipc_mem *mem, void *vaddr)
{
	const uint64_t va = (uint64_t)vaddr, heap = (uint64_t)mem->heap;

	if (!mem->heap || (va < heap) || ((va - heap) >= mem->attach.heap_nbytes)) {
		return -EINVAL;
	}

	return upcie_ipc_conn_heap_free(mem->conn, va - heap);
}

#endif /* __UPCIE_IPC_MEM_H */
