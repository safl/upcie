// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe Controller Extension: dmamem
 * =================================
 *
 * An NVMe controller on a device opened with upcie_device.h, whatever the
 * backend, with its queues sub-allocated from a caller-provided dmamem_heap.
 * The heap's IOVAs are what the device reaches: an IOAS the device is attached
 * to through a vfio cdev, a type1 container through a vfio group, or physical
 * addresses through uio_pci_generic with iommu=pt or iommu=off.
 *
 * The submit/reap path is the existing nvme_qpair primitives; only the
 * SQ/CQ backing (and the DMA-address arithmetic) is different, so the
 * dmamem-backed admin queue reuses nvme_qpair_enqueue,
 * nvme_qpair_sqdb_update, and nvme_qpair_reap_cpl unchanged.
 *
 * @file nvme_controller_dmamem.h
 * @version 0.13.0
 */

/**
 * Allocate SQ, CQ, and a request pool with per-request PRP-list scratch
 * for a queue pair from a dmamem_heap, and populate the nvme_qpair
 * fields the submit/reap primitives read.
 *
 * The heap stays with the caller. Use nvme_qpair_dmamem_term to free,
 * passing back the same offsets returned here.
 *
 * A queue holds depth - 1 commands, each needing a request-pool identifier,
 * and an I/O queue holds at most CAP.MQES + 1 entries (the admin queue is
 * bounded by AQA). A depth past either is refused here, not at first use.
 *
 * @param qp             Queue pair to populate; fully memset before use.
 * @param qid            NVMe queue identifier (0 for the admin queue).
 * @param depth          Queue depth in entries.
 * @param bar0           mmap'd BAR0 base; used to derive SQ/CQ doorbell
 *                       addresses via CAP.DSTRD.
 * @param heap           dmamem_heap the SQ, CQ, and PRP scratch are
 *                       carved from.
 * @param sq_offset_out  On success, heap offset of the SQ allocation.
 * @param cq_offset_out  On success, heap offset of the CQ allocation.
 * @param prp_offset_out On success, heap offset of the per-request PRP
 *                       scratch region (needed by nvme_qpair_dmamem_term).
 * @param sq_iova_out    On success, IOVA of the SQ (for AQA/ASQ or
 *                       CREATE_IO_SQ).
 * @param cq_iova_out    On success, IOVA of the CQ (for AQA/ACQ or
 *                       CREATE_IO_CQ).
 *
 * @return 0 on success; -ERANGE for a depth the request pool or the controller
 *         cannot hold; another negative errno on allocation failure.
 */
static inline int
nvme_qpair_dmamem_init(struct nvme_qpair *qp, uint32_t qid, uint16_t depth, uint8_t *bar0,
		       struct dmamem_heap *heap, size_t *sq_offset_out, size_t *cq_offset_out,
		       size_t *prp_offset_out, uint64_t *sq_iova_out, uint64_t *cq_iova_out)
{
	uint64_t cap = nvme_mmio_cap_read(bar0);
	size_t sq_bytes = (size_t)depth * sizeof(struct nvme_command);
	size_t cq_bytes = (size_t)depth * sizeof(struct nvme_completion);
	size_t sq_offset = 0, cq_offset = 0, prp_offset = 0;
	int err;

	if (depth < 2 || depth - 1 > NVME_REQUEST_POOL_LEN ||
	    (qid && depth - 1 > nvme_reg_cap_get_mqes(cap))) {
		UPCIE_DEBUG("FAILED: depth(%u) > pool(%u) + 1 or > MQES(%u) + 1", depth,
			    NVME_REQUEST_POOL_LEN, nvme_reg_cap_get_mqes(cap));
		return -ERANGE;
	}

	memset(qp, 0, sizeof(*qp));
	qp->qid = qid;
	qp->depth = depth;
	qp->phase = 1;
	qp->tail_last_written = UINT16_MAX;
	qp->sqdb = bar0 + nvme_reg_sqtdbl(cap, qid);
	qp->cqdb = bar0 + nvme_reg_cqhdbl(cap, qid);

	/* One element: the controller walks the queue from a single base. */
	err = dmamem_heap_alloc_array_aligned(heap, 1, sq_bytes, 4096, &sq_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_heap_alloc_array_aligned(sq); err(%d)", err);
		return err;
	}

	err = dmamem_heap_alloc_array_aligned(heap, 1, cq_bytes, 4096, &cq_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: dmamem_heap_alloc_array_aligned(cq); err(%d)", err);
		dmamem_heap_free(heap, sq_offset);
		return err;
	}

	qp->rpool = nvme_request_pool_alloc();
	if (!qp->rpool) {
		UPCIE_DEBUG("FAILED: nvme_request_pool_alloc(); errno(%d)", errno);
		dmamem_heap_free(heap, cq_offset);
		dmamem_heap_free(heap, sq_offset);
		return -errno;
	}
	nvme_request_pool_init(qp->rpool);

	err = nvme_request_pool_init_prps_dmamem(qp->rpool, heap, &prp_offset);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_request_pool_init_prps_dmamem(); err(%d)", err);
		free(qp->rpool);
		qp->rpool = NULL;
		dmamem_heap_free(heap, cq_offset);
		dmamem_heap_free(heap, sq_offset);
		return err;
	}

	qp->sq = dmamem_heap_at_va(heap, sq_offset);
	qp->cq = dmamem_heap_at_va(heap, cq_offset);
	memset(qp->sq, 0, sq_bytes);
	memset(qp->cq, 0, cq_bytes);

	*sq_offset_out = sq_offset;
	*cq_offset_out = cq_offset;
	*prp_offset_out = prp_offset;
	*sq_iova_out = dmamem_heap_at_iova(heap, sq_offset);
	*cq_iova_out = dmamem_heap_at_iova(heap, cq_offset);

	return 0;
}

/**
 * Release the SQ, CQ, and request pool of a qp initialised by
 * nvme_qpair_dmamem_init.
 *
 * @param qp          Queue pair to release; memset to zero on return.
 * @param heap        The heap the SQ, CQ, and PRP scratch were carved from.
 * @param sq_offset   SQ offset returned by nvme_qpair_dmamem_init.
 * @param cq_offset   CQ offset returned by nvme_qpair_dmamem_init.
 * @param prp_offset  PRP scratch offset returned by nvme_qpair_dmamem_init.
 */
static inline void
nvme_qpair_dmamem_term(struct nvme_qpair *qp, struct dmamem_heap *heap, size_t sq_offset,
		       size_t cq_offset, size_t prp_offset)
{
	if (qp->rpool) {
		nvme_request_pool_term_prps_dmamem(qp->rpool, heap, prp_offset);
		free(qp->rpool);
		qp->rpool = NULL;
	}
	if (qp->sq) {
		dmamem_heap_free(heap, sq_offset);
	}
	if (qp->cq) {
		dmamem_heap_free(heap, cq_offset);
	}
	memset(qp, 0, sizeof(*qp));
}

/**
 * Open the NVMe controller on ctrlr->dev, a device the caller opened
 *
 * Maps BAR0, disables the controller, and only then sets Bus Master: a
 * controller found enabled still has ASQ and ACQ from whoever used it last,
 * and must not DMA before CSTS.RDY=0 was seen. Then the admin queue is taken
 * from heap, the controller is enabled and sent Set Features Number of Queues.
 * When a step after the reset fails, Bus Master is cleared again before the
 * admin queue goes back to heap, also if it was set before the open, since the
 * controller may be left enabled.
 *
 * @param ctrlr The controller; everything but dev is zeroed
 * @param heap  dmamem_heap the admin queue is taken from; it must outlive the
 *              controller, and is given again to nvme_controller_close_dmamem()
 *
 * @return 0 on success, negative errno on error, with the controller zeroed
 *         and dev still open. -EBUSY when a step after the reset failed and Bus
 *         Master could not be cleared: the admin queue's SQ, CQ and PRP scratch
 *         stay allocated in heap, and the controller may still DMA into them,
 *         so the memory under heap must not be released before the process
 *         ends.
 */
static inline int
nvme_controller_open_dmamem(struct nvme_controller *ctrlr, struct dmamem_heap *heap)
{
	uint64_t sq_iova = 0, cq_iova = 0;
	uint64_t cap;
	uint8_t *bar0;
	int err;

	if (!ctrlr || !heap || !ctrlr->dev.backend) {
		return -EINVAL;
	}

	nvme_controller_zero(ctrlr);
	nvme_qid_bitmap_init(ctrlr->qids);

	err = upcie_device_bar_map(&ctrlr->dev, 0);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_device_bar_map(BAR0); err(%d)", err);
		goto out;
	}
	bar0 = ctrlr->dev.func.bars[0].region;

	err = nvme_controller_reset_via_bar0(ctrlr, bar0, &cap);
	if (err) {
		goto out;
	}

	err = upcie_device_bus_master_set(&ctrlr->dev, 1);
	if (err) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(on); err(%d)", err);
		goto out;
	}

	err = nvme_qpair_dmamem_init(&ctrlr->aq, 0, 256, bar0, heap, &ctrlr->aq_sq_offset,
				     &ctrlr->aq_cq_offset, &ctrlr->aq_prp_offset, &sq_iova,
				     &cq_iova);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_qpair_dmamem_init(aq); err(%d)", err);
		goto fail;
	}
	ctrlr->aq_alive = 1;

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
	if (upcie_device_bus_master_set(&ctrlr->dev, 0) && ctrlr->aq_alive) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(off) after err(%d); keeping the "
			    "admin queue",
			    err);
		free(ctrlr->aq.rpool);
		err = -EBUSY;
	} else if (ctrlr->aq_alive) {
		nvme_qpair_dmamem_term(&ctrlr->aq, heap, ctrlr->aq_sq_offset, ctrlr->aq_cq_offset,
				       ctrlr->aq_prp_offset);
	}
out:
	nvme_controller_zero(ctrlr);
	return err;
}

/**
 * Close a controller opened with nvme_controller_open_dmamem()
 *
 * Notifies the controller of shutdown and disables it. A controller whose
 * CSTS.RDY does not drop may still DMA into the admin queue, so Bus Master is
 * cleared before the queue goes back to heap. A removed controller, reading
 * all ones, is released without that. With BAR0 not mapped only the queue is
 * released. dev stays open, with BAR0 mapped; upcie_device_close() closes it.
 *
 * @param ctrlr The controller; everything but dev is zeroed on return
 * @param heap  The heap given to nvme_controller_open_dmamem()
 *
 * @return 0 on success; the first negative errno of the teardown otherwise.
 *         -EBUSY when CSTS.RDY did not drop and Bus Master could not be
 *         cleared: the admin queue stays allocated in heap, as described for
 *         nvme_controller_open_dmamem().
 */
static inline int
nvme_controller_close_dmamem(struct nvme_controller *ctrlr, struct dmamem_heap *heap)
{
	uint8_t *bar0 = ctrlr->dev.func.bars[0].region;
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
			bm_err = upcie_device_bus_master_set(&ctrlr->dev, 0);
		}
	}

	if (ctrlr->aq_alive && bm_err) {
		UPCIE_DEBUG("FAILED: upcie_device_bus_master_set(off) after err(%d); err(%d), "
			    "keeping the admin queue",
			    first_err, bm_err);
		free(ctrlr->aq.rpool);
		first_err = -EBUSY;
	} else if (ctrlr->aq_alive) {
		nvme_qpair_dmamem_term(&ctrlr->aq, heap, ctrlr->aq_sq_offset, ctrlr->aq_cq_offset,
				       ctrlr->aq_prp_offset);
	}

	// A shutdown timeout is reported only when the CC.EN=0 sequence and the release that
	// follow it succeed, so a caller acting on a CSTS.RDY timeout is not shown this instead
	if (shn_err && !first_err) {
		first_err = shn_err;
	}

	nvme_controller_zero(ctrlr);
	return first_err;
}

/**
 * Synchronous admin-command helper for the dmamem admin queue.
 *
 * This helper does a manual enqueue + doorbell + reap with a
 * caller-supplied CID. The CID must not be one that the admin queue's
 * request pool holds for a command in flight. The completion is taken by
 * that CID with nvme_qpair_reap_cid(), so the rules of that function
 * apply: no other command may be in flight, except those that timed out.
 */
static inline int
nvme_admin_sync_dmamem(struct nvme_controller *ctrlr, struct nvme_command *cmd, uint16_t cid,
		       struct nvme_completion *cpl)
{
	int err;

	cmd->cid = cid;

	err = nvme_qpair_enqueue(&ctrlr->aq, cmd);
	if (err) {
		return err;
	}
	nvme_qpair_sqdb_update(&ctrlr->aq);

	err = nvme_qpair_reap_cid(&ctrlr->aq, cid, ctrlr->base.admin_timeout_ms, cpl);
	if (err) {
		return err;
	}
	if ((cpl->status >> 1) & 0x7FF) {
		UPCIE_DEBUG("FAILED: admin CQE status=0x%x", cpl->status);
		return -EIO;
	}
	return 0;
}

/**
 * Take a qid and the heap memory of an I/O queue pair, without telling the
 * controller
 *
 * The first of the four phases that nvme_controller_create_io_qpair_dmamem_at()
 * and nvme_controller_delete_io_qpair_dmamem() run in order. The two phases
 * that use the heap, this one and nvme_controller_io_qpair_free_dmamem(),
 * submit no admin command, and the two that submit admin commands,
 * nvme_controller_io_qpair_create_cmds() and
 * nvme_controller_io_qpair_delete_cmds(), use no heap. A caller that runs admin
 * commands on a thread of its own thereby guards the heap with a lock that no
 * admin command holds.
 *
 * @param ctrlr An opened controller; its qid comes from ctrlr->qids
 * @param qp Queue pair to populate; fully memset before use
 * @param sq_iova_out On success, the IOVA of the dmamem SQ
 * @param cq_iova_out On success, the IOVA of the dmamem CQ
 *
 * @return 0 on success; -ENOMEM when no queue identifier is free; as
 *         nvme_qpair_dmamem_init() otherwise, with nothing taken
 */
static inline int
nvme_controller_io_qpair_alloc_dmamem(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				      uint16_t depth, struct dmamem_heap *heap,
				      size_t *sq_offset_out, size_t *cq_offset_out,
				      size_t *prp_offset_out, uint64_t *sq_iova_out,
				      uint64_t *cq_iova_out)
{
	uint16_t qid;
	int err;

	err = nvme_controller_qid_alloc(ctrlr);
	if (err < 0) {
		return err;
	}
	qid = err;

	err = nvme_qpair_dmamem_init(qp, qid, depth, ctrlr->dev.func.bars[0].region, heap,
				     sq_offset_out, cq_offset_out, prp_offset_out, sq_iova_out,
				     cq_iova_out);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_qpair_dmamem_init(io); err(%d)", err);
		nvme_qid_free(ctrlr->qids, qid);
		return err;
	}

	return 0;
}

/**
 * Give back the qid and the heap memory of nvme_controller_io_qpair_alloc_dmamem()
 *
 * Only once the controller no longer reaches the queues: before
 * nvme_controller_io_qpair_create_cmds(), after it failed, or after
 * nvme_controller_io_qpair_delete_cmds() succeeded.
 */
static inline void
nvme_controller_io_qpair_free_dmamem(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				     struct dmamem_heap *heap, size_t sq_offset, size_t cq_offset,
				     size_t prp_offset)
{
	uint16_t qid = qp->qid;

	nvme_qpair_dmamem_term(qp, heap, sq_offset, cq_offset, prp_offset);
	nvme_qid_free(ctrlr->qids, qid);
}

/**
 * Submit Create I/O Completion Queue and Create I/O Submission Queue for qp
 *
 * The controller reads submissions from sq_iova and completes into cq_iova.
 * When the SQ's create fails, the CQ is deleted again. Uses no heap.
 *
 * @return 0 on success; -EIO when the controller refused a create; as
 *         nvme_admin_sync_dmamem() otherwise
 */
static inline int
nvme_controller_io_qpair_create_cmds(struct nvme_controller *ctrlr, const struct nvme_qpair *qp,
				     uint64_t sq_iova, uint64_t cq_iova)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	int err;

	cmd.opc = 0x5; /* Create I/O Completion Queue */
	cmd.prp1 = cq_iova;
	cmd.cdw10 = ((uint32_t)(qp->depth - 1) << 16) | qp->qid;
	cmd.cdw11 = 0x1; /* Physically contiguous, no interrupts */
	err = nvme_admin_sync_dmamem(ctrlr, &cmd, 2, &cpl);
	if (err) {
		UPCIE_DEBUG("FAILED: CREATE_IO_CQ(qid=%u); err(%d)", qp->qid, err);
		return err;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&cpl, 0, sizeof(cpl));
	cmd.opc = 0x1; /* Create I/O Submission Queue */
	cmd.prp1 = sq_iova;
	cmd.cdw10 = ((uint32_t)(qp->depth - 1) << 16) | qp->qid;
	cmd.cdw11 = ((uint32_t)qp->qid << 16) | 0x1; /* CQID | physically contiguous */
	err = nvme_admin_sync_dmamem(ctrlr, &cmd, 3, &cpl);
	if (err) {
		struct nvme_command drop = {0};
		struct nvme_completion drop_cpl = {0};

		UPCIE_DEBUG("FAILED: CREATE_IO_SQ(qid=%u); err(%d)", qp->qid, err);
		drop.opc = 0x4; /* Delete I/O Completion Queue */
		drop.cdw10 = qp->qid;
		(void)nvme_admin_sync_dmamem(ctrlr, &drop, 4, &drop_cpl);
		return err;
	}

	return 0;
}

/**
 * Submit Delete I/O Submission Queue and Delete I/O Completion Queue for qp
 *
 * Both are submitted, also when the first fails. Uses no heap. After an error
 * the controller may still reach the queues, so their memory and qid are kept
 * for the life of the runtime rather than given back.
 *
 * @return 0 when the controller let go, the first delete's error otherwise
 */
static inline int
nvme_controller_io_qpair_delete_cmds(struct nvme_controller *ctrlr, const struct nvme_qpair *qp)
{
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	int first_err = 0;
	int err;

	cmd.opc = 0x0; /* Delete I/O Submission Queue */
	cmd.cdw10 = qp->qid;
	err = nvme_admin_sync_dmamem(ctrlr, &cmd, 5, &cpl);
	if (err) {
		first_err = err;
	}

	memset(&cmd, 0, sizeof(cmd));
	memset(&cpl, 0, sizeof(cpl));
	cmd.opc = 0x4; /* Delete I/O Completion Queue */
	cmd.cdw10 = qp->qid;
	err = nvme_admin_sync_dmamem(ctrlr, &cmd, 6, &cpl);
	if (err && !first_err) {
		first_err = err;
	}
	if (first_err) {
		UPCIE_DEBUG("FAILED: delete(qid=%u); err(%d)", qp->qid, first_err);
	}

	return first_err;
}

/**
 * Create an I/O queue pair on the dmamem path, with the SQ and CQ where the caller says
 *
 * As nvme_controller_create_io_qpair_dmamem(), but the controller reads
 * submissions from sq_iova and completes into cq_iova. The dmamem SQ and CQ
 * are still allocated and qp->sq and qp->cq point at them; a caller that
 * places the CQ elsewhere keeps the dmamem one a copy of it so the reap
 * primitives work unchanged. A CQ beside the data in a peer's memory is not
 * held behind the data it announces, and a device submitting I/O itself needs
 * its SQ where it can write the entries. An address of 0 means the dmamem
 * queue.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 * @param sq_iova Where the controller reads submissions; 0 for the dmamem SQ
 * @param cq_iova Where the controller writes completions; 0 for the dmamem CQ
 *
 * @return 0 on success, negative errno on error; -ENOMEM when no queue
 *         identifier is free, -ERANGE for a depth the request pool or the
 *         controller cannot hold, -EIO when the controller refused a create
 */
static inline int
nvme_controller_create_io_qpair_dmamem_at(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
					  uint16_t depth, struct dmamem_heap *heap,
					  size_t *sq_offset_out, size_t *cq_offset_out,
					  size_t *prp_offset_out, uint64_t sq_iova,
					  uint64_t cq_iova)
{
	uint64_t sq_dmamem_iova = 0, cq_dmamem_iova = 0;
	int err;

	err = nvme_controller_io_qpair_alloc_dmamem(ctrlr, qp, depth, heap, sq_offset_out,
						    cq_offset_out, prp_offset_out, &sq_dmamem_iova,
						    &cq_dmamem_iova);
	if (err) {
		return err;
	}
	err = nvme_controller_io_qpair_create_cmds(ctrlr, qp, sq_iova ? sq_iova : sq_dmamem_iova,
						   cq_iova ? cq_iova : cq_dmamem_iova);
	if (err) {
		nvme_controller_io_qpair_free_dmamem(ctrlr, qp, heap, *sq_offset_out,
						     *cq_offset_out, *prp_offset_out);
		return err;
	}

	return 0;
}

/**
 * Create an I/O queue pair on the dmamem path, with the CQ where the caller says
 *
 * nvme_controller_create_io_qpair_dmamem_at() with the dmamem SQ.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 * @param cq_iova Where the controller writes completions; 0 for the dmamem CQ
 *
 * @return As nvme_controller_create_io_qpair_dmamem_at()
 */
static inline int
nvme_controller_create_io_qpair_dmamem_cq_iova(struct nvme_controller *ctrlr,
					       struct nvme_qpair *qp, uint16_t depth,
					       struct dmamem_heap *heap, size_t *sq_offset_out,
					       size_t *cq_offset_out, size_t *prp_offset_out,
					       uint64_t cq_iova)
{
	return nvme_controller_create_io_qpair_dmamem_at(
		ctrlr, qp, depth, heap, sq_offset_out, cq_offset_out, prp_offset_out, 0, cq_iova);
}

/**
 * Create an I/O queue pair on the dmamem path.
 *
 * Allocates SQ/CQ from the caller's dmamem_heap, then programs the
 * controller via admin CREATE_IO_CQ + CREATE_IO_SQ so the controller
 * knows about the new qpair. The resulting nvme_qpair is compatible
 * with the heap-agnostic submit/reap primitives (nvme_qpair_enqueue,
 * nvme_qpair_sqdb_update, nvme_qpair_reap_cpl).
 *
 * The qid is allocated from the controller's bitmap; the caller must
 * hold on to the returned sq_offset/cq_offset until
 * nvme_controller_delete_io_qpair_dmamem is called.
 *
 * @param ctrlr An opened controller
 * @param qp Queue pair to populate; fully memset before use
 * @param depth Queue depth in entries
 * @param heap dmamem_heap the SQ, CQ and PRP scratch are carved from
 * @param sq_offset_out On success, heap offset of the SQ allocation
 * @param cq_offset_out On success, heap offset of the CQ allocation
 * @param prp_offset_out On success, heap offset of the PRP scratch
 *
 * @return As nvme_controller_create_io_qpair_dmamem_at()
 */
static inline int
nvme_controller_create_io_qpair_dmamem(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				       uint16_t depth, struct dmamem_heap *heap,
				       size_t *sq_offset_out, size_t *cq_offset_out,
				       size_t *prp_offset_out)
{
	return nvme_controller_create_io_qpair_dmamem_at(ctrlr, qp, depth, heap, sq_offset_out,
							 cq_offset_out, prp_offset_out, 0, 0);
}

/**
 * Tear down an I/O queue pair created with the dmamem variant.
 *
 * After a failed delete the controller may still DMA into the queue and hold
 * its identifier, so both memory and identifier are kept for the life of the
 * runtime rather than reused.
 *
 * @param ctrlr The controller the queue pair was created on
 * @param qp The queue pair to delete
 * @param heap The dmamem_heap its memory was carved from
 * @param sq_offset Heap offset of the SQ, as returned at creation
 * @param cq_offset Heap offset of the CQ, as returned at creation
 * @param prp_offset Heap offset of the PRP scratch, as returned at creation
 *
 * @return 0 when the controller let go, the first delete's error otherwise
 */
static inline int
nvme_controller_delete_io_qpair_dmamem(struct nvme_controller *ctrlr, struct nvme_qpair *qp,
				       struct dmamem_heap *heap, size_t sq_offset,
				       size_t cq_offset, size_t prp_offset)
{
	int err;

	err = nvme_controller_io_qpair_delete_cmds(ctrlr, qp);
	if (err) {
		UPCIE_DEBUG("FAILED: delete(qid=%u); err(%d), keeping its memory and its id",
			    qp->qid, err);
		return err;
	}
	nvme_controller_io_qpair_free_dmamem(ctrlr, qp, heap, sq_offset, cq_offset, prp_offset);

	return 0;
}
