// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe Controller Extension: dmamem over uio_pci_generic
 * ======================================================
 *
 * Sibling of nvme_controller_dmamem_vfio for the uio_pci_generic + LUT
 * world. Same submit/reap primitives, same dmamem_heap-backed admin
 * queue, same IO qpair helpers; only the way BAR0 is acquired differs.
 * uio_pci_generic exposes BAR0 through /sys/bus/pci/devices/<bdf>/resource0
 * rather than through a vfio device fd, and DMA addresses on the wire
 * are physical (iommu=pt or iommu=off) so the caller-provided
 * dmamem_heap must sit on a LUT-translator dmamem.
 *
 * The controller enable dance (CC.EN=0/1, CSTS.RDY, AQA/ASQ/ACQ) is shared
 * with the vfio-pci path via nvme_controller_reset_via_bar0 and
 * nvme_controller_enable_via_bar0.
 *
 * uio_pci_generic does not set Bus Master, and nothing owns the function's
 * configuration space the way a vfio device fd does, so open sets it through
 * the sysfs config file once the controller is disabled.
 *
 * @file nvme_controller_dmamem_uio.h
 * @version 0.13.1
 */

/**
 * Context for a single NVMe controller reached via uio_pci_generic.
 *
 * BAR0 lives inside ctrlr->func.bars[0] once pci_bar_map has run. This ctx
 * only tracks the admin qpair's heap offsets so close can release them.
 */
struct nvme_dmamem_uio_ctx {
	size_t aq_sq_offset;  ///< Admin SQ offset in the caller-provided heap
	size_t aq_cq_offset;  ///< Admin CQ offset in the caller-provided heap
	size_t aq_prp_offset; ///< Admin PRP-scratch offset in the caller-provided heap
	int bar0_mapped;      ///< Whether ctrlr->func.bars[0] holds a live mmap
	int aq_alive;         ///< Whether aq_{sq,cq,prp}_offset hold live allocations
};

static inline void
nvme_dmamem_uio_ctx_init(struct nvme_dmamem_uio_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
}

/**
 * Reset the controller, then let it master the bus.
 *
 * In that order: a controller found enabled still has ASQ and ACQ from
 * whoever used it last, and must not DMA before CSTS.RDY=0 was seen. Bus
 * Master is not written when the reset fails.
 *
 * @param config_fd The function's configuration space at offset 0, as the
 *                  sysfs config file.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
nvme_dmamem_uio_reset_and_master(struct nvme_controller *ctrlr, uint8_t *bar0, int config_fd,
				 uint64_t *cap_out)
{
	int err;

	err = nvme_controller_reset_via_bar0(ctrlr, bar0, cap_out);
	if (err) {
		return err;
	}

	err = pci_config_bus_master_set(config_fd, 0, 1);
	if (err) {
		UPCIE_DEBUG("FAILED: pci_config_bus_master_set(on); err(%d)", err);
		return err;
	}

	return 0;
}

/**
 * Bring up the controller behind a mapped BAR0: reset, Bus Master, admin
 * queue, enable.
 *
 * When a step after the reset fails, Bus Master is cleared again before the
 * admin queue goes back to heap; see nvme_controller_open_dmamem_uio() for
 * what is left when it cannot be cleared.
 *
 * @param config_fd The function's configuration space at offset 0, as the
 *                  sysfs config file.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
nvme_dmamem_uio_bringup(struct nvme_controller *ctrlr, struct nvme_dmamem_uio_ctx *ctx,
			struct dmamem_heap *heap, uint8_t *bar0, int config_fd)
{
	uint64_t sq_iova = 0, cq_iova = 0;
	uint64_t cap;
	int err;

	err = nvme_dmamem_uio_reset_and_master(ctrlr, bar0, config_fd, &cap);
	if (err) {
		return err;
	}

	err = nvme_qpair_dmamem_init(&ctrlr->aq, 0, 256, bar0, heap, &ctx->aq_sq_offset,
				     &ctx->aq_cq_offset, &ctx->aq_prp_offset, &sq_iova, &cq_iova);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_qpair_dmamem_init(aq); err(%d)", err);
		goto fail;
	}
	ctx->aq_alive = 1;

	nvme_mmio_aq_setup(bar0, sq_iova, cq_iova, ctrlr->aq.depth);

	err = nvme_controller_enable_via_bar0(ctrlr, bar0, cap);
	if (err) {
		goto fail;
	}

	err = nvme_controller_set_nqueues(ctrlr);
	if (err) {
		goto fail;
	}

	return 0;

fail:
	// The controller may be left with CC.EN=1 and the admin queue's addresses; without Bus
	// Master it cannot reach them. If that cannot be taken away the queue's memory is kept
	if (pci_config_bus_master_set(config_fd, 0, 0) && ctx->aq_alive) {
		UPCIE_DEBUG("FAILED: pci_config_bus_master_set(off) after err(%d); keeping the "
			    "admin queue",
			    err);
		free(ctrlr->aq.rpool);
		ctx->aq_alive = 0;
		return -EBUSY;
	}
	if (ctx->aq_alive) {
		nvme_qpair_dmamem_term(&ctrlr->aq, heap, ctx->aq_sq_offset, ctx->aq_cq_offset,
				       ctx->aq_prp_offset);
		ctx->aq_alive = 0;
	}
	return err;
}

/**
 * Open an NVMe controller through uio_pci_generic.
 *
 * The heap must sit on a LUT-translator dmamem (typically a hostmem
 * hugepage wrapped via dmamem_from_hostmem_registry) so dmamem_heap_at_iova
 * yields physical addresses that the device can DMA against with
 * iommu=pt/off.
 *
 * Bus Master is set once the controller is disabled. When a later step
 * fails it is cleared again before the admin queue goes back to heap, also
 * if it was set before the open, since the controller may be left enabled.
 *
 * @param ctrlr Controller descriptor to populate.
 * @param ctx   Controller context (owned by caller until close).
 * @param heap  dmamem_heap holding admin queue backing storage. The
 *              heap must outlive the controller; its SQ/CQ offsets are
 *              stored in ctx and freed by
 *              nvme_controller_close_dmamem_uio.
 * @param bdf   PCIe address in "0000:bb:dd.f" form.
 *
 * @return 0 on success, negative errno on error. -EBUSY when a step after
 * the reset failed and Bus Master could not be cleared: the admin queue's
 * SQ, CQ and PRP scratch stay allocated in heap and cannot be handed back
 * later, as their offsets are gone with ctx. The controller may still DMA
 * into them, so the memory under heap must not be released before the
 * process ends.
 */
static inline int
nvme_controller_open_dmamem_uio(struct nvme_controller *ctrlr, struct nvme_dmamem_uio_ctx *ctx,
				struct dmamem_heap *heap, const char *bdf)
{
	int config_fd;
	int err;

	if (!ctrlr || !ctx || !heap || !bdf) {
		return -EINVAL;
	}

	memset(ctrlr, 0, sizeof(*ctrlr));
	nvme_dmamem_uio_ctx_init(ctx);

	nvme_qid_bitmap_init(ctrlr->qids);

	err = pci_func_open(bdf, &ctrlr->func);
	if (err) {
		UPCIE_DEBUG("FAILED: pci_func_open('%s'); err(%d)", bdf, err);
		goto fail;
	}

	err = pci_bar_map(ctrlr->func.bdf, 0, &ctrlr->func.bars[0]);
	if (err) {
		UPCIE_DEBUG("FAILED: pci_bar_map(BAR0); err(%d)", err);
		goto fail;
	}
	ctx->bar0_mapped = 1;

	config_fd = pci_config_open(ctrlr->func.bdf);
	if (config_fd < 0) {
		err = config_fd;
		UPCIE_DEBUG("FAILED: pci_config_open('%s'); err(%d)", bdf, err);
		goto fail;
	}

	err = nvme_dmamem_uio_bringup(ctrlr, ctx, heap, ctrlr->func.bars[0].region, config_fd);
	close(config_fd);
	if (err) {
		goto fail;
	}

	return 0;

fail:
	if (ctx->bar0_mapped) {
		pci_func_close(&ctrlr->func);
		ctx->bar0_mapped = 0;
	}
	memset(ctrlr, 0, sizeof(*ctrlr));
	return err;
}

/**
 * Disable the controller behind a mapped BAR0 and release the admin queue.
 *
 * Notifies the controller of shutdown and disables it. A controller whose
 * CSTS.RDY does not drop may still DMA into the admin queue, so Bus Master is
 * cleared before the queue is released. A removed controller, reading all
 * ones, is released without that. With `bar0` NULL only the queue is
 * released.
 *
 * @param config_fd The function's configuration space at offset 0, as the
 *                  sysfs config file; a negative value when it could not be
 *                  opened, which fails the clear of Bus Master.
 *
 * @return As nvme_controller_close_dmamem_uio().
 */
static inline int
nvme_dmamem_uio_teardown(struct nvme_controller *ctrlr, struct nvme_dmamem_uio_ctx *ctx,
			 struct dmamem_heap *heap, uint8_t *bar0, int config_fd)
{
	int first_err = 0;
	int shn_err = 0;
	int bm_err = 0;
	int err;

	if (bar0) {
		shn_err = nvme_controller_shutdown_via_bar0(ctrlr, bar0);
		nvme_mmio_cc_disable(bar0);
		if (ctrlr->base.timeout_ms) {
			err = nvme_mmio_csts_wait_until_not_ready(bar0, ctrlr->base.timeout_ms);
			if (err) {
				first_err = err;
			}
		}
		// Still enabled, it may DMA; -ENODEV is a removed controller, which cannot
		if (first_err && first_err != -ENODEV) {
			bm_err = config_fd < 0 ? config_fd
					       : pci_config_bus_master_set(config_fd, 0, 0);
		}
	}

	if (ctx->aq_alive && bm_err) {
		UPCIE_DEBUG("FAILED: pci_config_bus_master_set(off) after err(%d); err(%d), "
			    "keeping the admin queue",
			    first_err, bm_err);
		free(ctrlr->aq.rpool);
		ctx->aq_alive = 0;
		first_err = -EBUSY;
	} else if (ctx->aq_alive) {
		nvme_qpair_dmamem_term(&ctrlr->aq, heap, ctx->aq_sq_offset, ctx->aq_cq_offset,
				       ctx->aq_prp_offset);
		ctx->aq_alive = 0;
	}

	// A shutdown timeout is reported only when the CC.EN=0 sequence and the release that
	// follow it succeed, so a caller acting on a CSTS.RDY timeout is not shown this instead
	if (shn_err && !first_err) {
		first_err = shn_err;
	}

	return first_err;
}

/**
 * Close a controller opened with nvme_controller_open_dmamem_uio.
 *
 * Disables the controller and releases the admin queue's SQ/CQ back to heap
 * (using the offsets ctx recorded at open), as nvme_dmamem_uio_teardown()
 * describes, and unmaps BAR0. The dmamem_heap itself stays with the caller.
 *
 * @param ctrlr  Controller populated by nvme_controller_open_dmamem_uio;
 *               memset to zero on return.
 * @param ctx    Context populated by nvme_controller_open_dmamem_uio;
 *               reset to a fresh state on return.
 * @param heap   The same heap that was passed to open; must still be
 *               valid.
 *
 * @return 0 on success; first negative errno encountered during
 * teardown otherwise. -EBUSY when CSTS.RDY did not drop and Bus Master
 * could not be cleared: the admin queue stays allocated in heap, as
 * described for nvme_controller_open_dmamem_uio().
 */
static inline int
nvme_controller_close_dmamem_uio(struct nvme_controller *ctrlr, struct nvme_dmamem_uio_ctx *ctx,
				 struct dmamem_heap *heap)
{
	uint8_t *bar0 = ctx->bar0_mapped ? ctrlr->func.bars[0].region : NULL;
	int config_fd = -EBADF;
	int err;

	if (bar0) {
		config_fd = pci_config_open(ctrlr->func.bdf);
	}

	err = nvme_dmamem_uio_teardown(ctrlr, ctx, heap, bar0, config_fd);
	if (config_fd >= 0) {
		close(config_fd);
	}

	if (ctx->bar0_mapped) {
		pci_func_close(&ctrlr->func);
		ctx->bar0_mapped = 0;
	}

	nvme_dmamem_uio_ctx_init(ctx);
	memset(ctrlr, 0, sizeof(*ctrlr));

	return err;
}

/*
 * IO qpair create/delete and the admin-sync helper are the vfio-cdev
 * variants from nvme_controller_dmamem_vfio.h; they touch only nvme_qpair
 * primitives and the caller-provided dmamem_heap, so the uio path
 * reuses them unchanged. Once open, the mode is invisible from here on.
 */
