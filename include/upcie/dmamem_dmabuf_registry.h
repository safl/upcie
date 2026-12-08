// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem constructor: memory registered by its dma-buf (LUT translator)
 * =====================================================================
 *
 * A program hands uPCIe memory of any kind, host memory or a device's such as
 * a GPU's, as a dma-buf it exported itself, described by a struct
 * upcie_mem_info, and registers it with dmamem_register_dmabuf(). uPCIe calls
 * no runtime of the exporter. IOMMU_IOAS_MAP_FILE rejects the dma-bufs that GPU
 * runtimes export (see iommufd.h), so this backend attaches each dma-buf with
 * dmabuf_import instead, and summarises its scatter list into one address per
 * granule of the registry.
 *
 * dmamem_from_dmabuf_registry() puts the physical addresses in the LUT, for a
 * device that reaches them with iommu=pt/off. For a device behind an enforcing
 * IOMMU, pass dmamem_dmabuf_registry_range(), dmamem_dmabuf_registry_populate()
 * and dmamem_dmabuf_registry_release() with the backend to
 * dmamem_from_iommu_map_pa().
 *
 * A dma-buf is one backing of the registry, shared by every registration that
 * lies in it, so its first byte must lie at an address aligned to the
 * registry's granularity, and each granule of it must be physically
 * contiguous; the caller chooses a granularity for which the exporter holds
 * both.
 *
 * ==========================================================================
 * EXPERIMENTAL DEPENDENCY
 * Requires the out-of-tree dmabuf_import DKMS module, as
 * <upcie/experimental/dmabuf_import.h> does.
 * ==========================================================================
 *
 * @file dmamem_dmabuf_registry.h
 * @version 0.13.1
 */

/**
 * The dma-buf of the registration in progress
 *
 * The registry's callbacks read it; dmamem_register_dmabuf() fills it for the
 * one call, so it is borrowed by the dmamem and outlives it. Registration is
 * not thread-safe, as for the registry. dmamem_from_dmabuf_registry() sets fd
 * to -1; a caller that passes the backend to dmamem_from_iommu_map_pa() instead
 * sets fd to -1 itself.
 */
struct dmamem_dmabuf_backend {
	int fd;        ///< The dma-buf being registered; -1 between registrations
	uint64_t base; ///< The address of its first byte
};

/**
 * The dma-buf being registered, as the allocation `va` lies in, for a
 * dmamem_registry
 *
 * @return 0 on success; -EINVAL outside dmamem_register_dmabuf(); -EIO when
 *         `va` is not inside the dma-buf
 */
static inline int
dmamem_dmabuf_registry_range(void *ctx, uint64_t va, uint64_t *base_out, size_t *size_out)
{
	struct dmamem_dmabuf_backend *backend = ctx;
	off_t nbytes;

	if (backend->fd < 0) {
		UPCIE_DEBUG(
			"FAILED: register memory of this dmamem with dmamem_register_dmabuf()");
		return -EINVAL;
	}
	nbytes = lseek(backend->fd, 0, SEEK_END);
	if ((nbytes <= 0) || (va < backend->base) || ((va - backend->base) >= (uint64_t)nbytes)) {
		UPCIE_DEBUG("FAILED: 0x%" PRIx64 " is not inside its dma-buf at 0x%" PRIx64, va,
			    backend->base);
		return -EIO;
	}

	*base_out = backend->base;
	*size_out = (size_t)nbytes;

	return 0;
}

/**
 * Attach the dma-buf being registered and fill its granules' addresses, for a
 * dmamem_registry
 *
 * @return 0 on success, negative errno on failure; -EOPNOTSUPP when a granule
 *         is not contiguous
 */
static inline int
dmamem_dmabuf_registry_populate(void *ctx, uint64_t UPCIE_UNUSED(va), uint64_t base,
				size_t UPCIE_UNUSED(size), uint64_t granularity, uint64_t *lut_out,
				size_t nlut, struct dmabuf *attach_out)
{
	struct dmamem_dmabuf_backend *backend = ctx;
	struct dmabuf attach = {0};
	int fd, err;

	if ((backend->fd < 0) || (base != backend->base)) {
		return -EINVAL;
	}
	// The attachment closes its descriptor on detach; the caller keeps its own
	fd = fcntl(backend->fd, F_DUPFD_CLOEXEC, 0);
	if (fd < 0) {
		return -errno;
	}

	/* NOTE: EXPERIMENTAL dependency, see <upcie/experimental/dmabuf_import.h> */
	err = dmabuf_import_attach(fd, &attach);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_import_attach(), err: %d", err);
		close(fd);
		return err;
	}

	err = dmabuf_get_granule_lut(&attach, lut_out, nlut, granularity);
	if (err) {
		UPCIE_DEBUG("FAILED: dmabuf_get_granule_lut(), err: %d", err);
		dmabuf_import_detach(&attach);
		return err;
	}

	*attach_out = attach;

	return 0;
}

/**
 * Detach a dma-buf attached by dmamem_dmabuf_registry_populate()
 */
static inline void
dmamem_dmabuf_registry_release(void *UPCIE_UNUSED(ctx), struct dmabuf *attach)
{
	dmabuf_import_detach(attach);
}

/**
 * Build a registry-translating dmamem over memory registered by its dma-bufs,
 * for a device that reaches physical addresses
 *
 * `backend` is borrowed and must outlive the dmamem. The dmamem owns the
 * registry; dmamem_destroy() detaches every dma-buf. `va_bits` bounds the LUT
 * reservation; 0 selects the default, which covers the 47-bit user range.
 *
 * @return 0 on success, negative errno on failure
 */
static inline int
dmamem_from_dmabuf_registry(struct dmamem *dmem, struct dmamem_dmabuf_backend *backend,
			    size_t granularity, int va_bits)
{
	int err;

	if (!dmem || !backend) {
		return -EINVAL;
	}
	backend->fd = -1;

	memset(dmem, 0, sizeof(*dmem));
	dmem->fd = -1;

	err = dmamem_registry_init(&dmem->registry, granularity, va_bits,
				   dmamem_dmabuf_registry_range, dmamem_dmabuf_registry_populate,
				   dmamem_dmabuf_registry_release, backend);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_registry_init(), err: %d", err);
		return err;
	}

	dmem->cpu_va = NULL;
	dmem->backing = DMAMEM_BACKING_DMABUF;
	dmem->translator = DMAMEM_XLATE_LUT;
	dmem->owned = 0;

	return 0;
}

/**
 * Register the memory that `mem` describes, by its dma-buf
 *
 * `mem->va` is the address that commands name the memory by, and it lies
 * `mem->dmabuf_offset` bytes into the dma-buf `mem->dmabuf_fd`. The dmamem
 * keeps a duplicate of the descriptor while any registration in the dma-buf
 * remains; the caller keeps its own. Remove it with dmamem_unregister() and
 * `mem->va`.
 *
 * @param dmem    A dmamem from dmamem_from_dmabuf_registry(), or from
 *                dmamem_from_iommu_map_pa() with this header's callbacks
 * @param backend The backend given to that constructor
 * @param mem     The memory: va, nbytes, dmabuf_fd and dmabuf_offset
 *
 * @return 0 on success, negative errno on failure
 */
static inline int
dmamem_register_dmabuf(struct dmamem *dmem, struct dmamem_dmabuf_backend *backend,
		       const struct upcie_mem_info *mem)
{
	int err;

	if (!dmem || !backend || !mem || !mem->va || !mem->nbytes || (mem->dmabuf_fd < 0) ||
	    (mem->dmabuf_offset > mem->va)) {
		return -EINVAL;
	}

	backend->fd = mem->dmabuf_fd;
	backend->base = mem->va - mem->dmabuf_offset;
	err = dmamem_register(dmem, (void *)(uintptr_t)mem->va, (size_t)mem->nbytes);
	backend->fd = -1;

	return err;
}
