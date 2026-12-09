// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A minimal NVMe driver that makes a controller do DMA for uPCIe's tests
 * =====================================================================
 *
 * The admin queue, one I/O queue pair, Identify, Read and Write: one command
 * at a time, polled, without interrupts. The queues come from a dmamem_heap
 * and every data buffer is given as an IOVA, so a test decides what memory the
 * controller reaches. It is not installed; xNVMe is taking over the NVMe driver
 * of include/upcie/nvme/.
 */
#ifndef NVME_MIN_H
#define NVME_MIN_H

#include <upcie/upcie.h>

#define NVME_MIN_DEPTH 32
#define NVME_MIN_PAGE 4096ULL

#define NVME_MIN_REG_CAP 0x00
#define NVME_MIN_REG_CC 0x14
#define NVME_MIN_REG_CSTS 0x1C
#define NVME_MIN_REG_AQA 0x24
#define NVME_MIN_REG_ASQ 0x28
#define NVME_MIN_REG_ACQ 0x30
#define NVME_MIN_REG_SQ0TDBL 0x1000

#define NVME_MIN_OPC_DELETE_SQ 0x00
#define NVME_MIN_OPC_CREATE_SQ 0x01
#define NVME_MIN_OPC_DELETE_CQ 0x04
#define NVME_MIN_OPC_CREATE_CQ 0x05
#define NVME_MIN_OPC_IDENTIFY 0x06
#define NVME_MIN_OPC_SET_FEATURES 0x09
#define NVME_MIN_OPC_WRITE 0x01
#define NVME_MIN_OPC_READ 0x02

struct nvme_min_cmd {
	uint8_t opc;
	uint8_t fuse;
	uint16_t cid;
	uint32_t nsid;
	uint64_t rsvd2;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10;
	uint32_t cdw11;
	uint32_t cdw12;
	uint32_t cdw13;
	uint32_t cdw14;
	uint32_t cdw15;
};
UPCIE_STATIC_ASSERT(sizeof(struct nvme_min_cmd) == 64, "an NVMe command is 64 bytes")

struct nvme_min_cpl {
	uint32_t cdw0;
	uint32_t rsvd;
	uint16_t sqhd;
	uint16_t sqid;
	uint16_t cid;
	uint16_t status;
};
UPCIE_STATIC_ASSERT(sizeof(struct nvme_min_cpl) == 16, "an NVMe completion is 16 bytes")

struct nvme_min_queue {
	struct nvme_min_cmd *sq;
	struct nvme_min_cpl *cq;
	uint64_t sq_iova;
	uint64_t cq_iova;
	size_t sq_offset;
	size_t cq_offset;
	uint16_t qid;
	uint16_t depth;
	uint16_t tail;
	uint16_t head;
	uint16_t cid;
	uint8_t phase;
	int alive;
};

/**
 * A controller on a device the caller opened, with its admin queue and I/O queue pair 1
 */
struct nvme_min {
	struct upcie_device *dev;
	struct dmamem_heap *heap;
	uint8_t *bar0;
	uint64_t cap;
	uint32_t timeout_ms;
	struct nvme_min_queue aq;
	struct nvme_min_queue ioq;
};

static inline void *
nvme_min_db(struct nvme_min *n, uint16_t qid, int cq)
{
	uint32_t stride = 4U << ((n->cap >> 32) & 0xF);

	return n->bar0 + NVME_MIN_REG_SQ0TDBL + (2U * qid + cq) * stride;
}

static inline int
nvme_min_wait_rdy(struct nvme_min *n, uint32_t rdy)
{
	for (uint32_t ms = 0; ms <= n->timeout_ms; ++ms) {
		uint32_t csts = mmio_read32(n->bar0, NVME_MIN_REG_CSTS);

		if (csts == UINT32_MAX) {
			return -ENODEV;
		}
		if ((csts & 0x1) == rdy) {
			return 0;
		}
		if (rdy && (csts & 0x2)) {
			return -EIO;
		}
		usleep(1000);
	}

	return -ETIMEDOUT;
}

static inline void
nvme_min_queue_free(struct nvme_min *n, struct nvme_min_queue *q)
{
	if (!q->alive) {
		return;
	}
	dmamem_heap_free(n->heap, q->sq_offset);
	dmamem_heap_free(n->heap, q->cq_offset);
	memset(q, 0, sizeof(*q));
}

static inline int
nvme_min_queue_alloc(struct nvme_min *n, struct nvme_min_queue *q, uint16_t qid, uint16_t depth)
{
	int err;

	memset(q, 0, sizeof(*q));
	err = dmamem_heap_alloc_aligned(n->heap, depth * sizeof(*q->sq), NVME_MIN_PAGE,
					&q->sq_offset);
	if (err) {
		return err;
	}
	err = dmamem_heap_alloc_aligned(n->heap, depth * sizeof(*q->cq), NVME_MIN_PAGE,
					&q->cq_offset);
	if (err) {
		dmamem_heap_free(n->heap, q->sq_offset);
		return err;
	}
	q->sq = dmamem_heap_at_va(n->heap, q->sq_offset);
	q->cq = dmamem_heap_at_va(n->heap, q->cq_offset);
	q->sq_iova = dmamem_heap_at_iova(n->heap, q->sq_offset);
	q->cq_iova = dmamem_heap_at_iova(n->heap, q->cq_offset);
	memset(q->sq, 0, depth * sizeof(*q->sq));
	memset(q->cq, 0, depth * sizeof(*q->cq));
	q->qid = qid;
	q->depth = depth;
	q->phase = 1;
	q->alive = 1;

	return 0;
}

/**
 * Submit cmd on q and poll for its completion
 *
 * @return 0 on success; -EIO when the completion carries an error status, which
 *         cpl holds; -ETIMEDOUT when no completion arrives in the CAP.TO time.
 */
static inline int
nvme_min_submit(struct nvme_min *n, struct nvme_min_queue *q, struct nvme_min_cmd *cmd,
		struct nvme_min_cpl *cpl)
{
	volatile struct nvme_min_cpl *cqe = &q->cq[q->head];

	cmd->cid = ++q->cid;
	q->sq[q->tail] = *cmd;
	q->tail = (q->tail + 1) % q->depth;
	dma_wmb();
	mmio_write32(nvme_min_db(n, q->qid, 0), 0, q->tail);

	for (uint32_t ms = 0; (cqe->status & 0x1) != q->phase; ++ms) {
		if (ms > n->timeout_ms) {
			return -ETIMEDOUT;
		}
		usleep(1000);
	}
	dma_rmb();
	*cpl = *(struct nvme_min_cpl *)cqe;

	q->head = (q->head + 1) % q->depth;
	if (!q->head) {
		q->phase ^= 1;
	}
	mmio_write32(nvme_min_db(n, q->qid, 1), 0, q->head);

	if (cpl->cid != cmd->cid) {
		return -EPROTO;
	}

	return (cpl->status >> 1) ? -EIO : 0;
}

static inline int
nvme_min_admin(struct nvme_min *n, struct nvme_min_cmd *cmd)
{
	struct nvme_min_cpl cpl = {0};

	return nvme_min_submit(n, &n->aq, cmd, &cpl);
}

/**
 * Disable the controller, clear Bus Master and release the queues
 *
 * Without CSTS.RDY clear the controller may still reach the queues, so they
 * stay in the heap then.
 */
static inline int
nvme_min_close(struct nvme_min *n)
{
	int err = 0;

	if (n->ioq.alive) {
		struct nvme_min_cmd dsq = {.opc = NVME_MIN_OPC_DELETE_SQ, .cdw10 = n->ioq.qid};
		struct nvme_min_cmd dcq = {.opc = NVME_MIN_OPC_DELETE_CQ, .cdw10 = n->ioq.qid};

		nvme_min_admin(n, &dsq);
		nvme_min_admin(n, &dcq);
	}
	if (n->bar0) {
		mmio_write32(n->bar0, NVME_MIN_REG_CC, 0);
		err = nvme_min_wait_rdy(n, 0);
		upcie_device_bus_master_set(n->dev, 0);
	}
	if (!err) {
		nvme_min_queue_free(n, &n->ioq);
		nvme_min_queue_free(n, &n->aq);
	}

	return err;
}

/**
 * Reset and enable the controller on dev, and create I/O queue pair 1
 *
 * The caller has opened dev and placed the heap where dev reaches it.
 *
 * @return 0 on success; -ENOTSUP when the controller does not take 4 KiB
 *         pages; the negative errno of the step that failed otherwise.
 */
static inline int
nvme_min_open(struct nvme_min *n, struct upcie_device *dev, struct dmamem_heap *heap)
{
	struct nvme_min_cmd cmd;
	uint16_t depth;
	int err;

	memset(n, 0, sizeof(*n));
	n->dev = dev;
	n->heap = heap;

	err = upcie_device_bar_map(dev, 0);
	if (err) {
		return err;
	}
	n->bar0 = dev->func.bars[0].region;
	n->cap = mmio_read64(n->bar0, NVME_MIN_REG_CAP);
	n->timeout_ms = (((n->cap >> 24) & 0xFF) + 1) * 500;
	if ((n->cap >> 48) & 0xF) {
		return -ENOTSUP;
	}
	depth = (n->cap & 0xFFFF) + 1 < NVME_MIN_DEPTH ? (n->cap & 0xFFFF) + 1 : NVME_MIN_DEPTH;

	mmio_write32(n->bar0, NVME_MIN_REG_CC, 0);
	err = nvme_min_wait_rdy(n, 0);
	if (err) {
		return err;
	}
	err = upcie_device_bus_master_set(dev, 1);
	if (err) {
		return err;
	}

	err = nvme_min_queue_alloc(n, &n->aq, 0, depth);
	if (err) {
		goto fail;
	}
	mmio_write32(n->bar0, NVME_MIN_REG_AQA, ((depth - 1U) << 16) | (depth - 1U));
	mmio_write64(n->bar0, NVME_MIN_REG_ASQ, n->aq.sq_iova);
	mmio_write64(n->bar0, NVME_MIN_REG_ACQ, n->aq.cq_iova);
	mmio_write32(n->bar0, NVME_MIN_REG_CC, (4U << 20) | (6U << 16) | 0x1);
	err = nvme_min_wait_rdy(n, 1);
	if (err) {
		goto fail;
	}

	cmd = (struct nvme_min_cmd){.opc = NVME_MIN_OPC_SET_FEATURES, .cdw10 = 0x7};
	err = nvme_min_admin(n, &cmd);
	if (err) {
		goto fail;
	}

	err = nvme_min_queue_alloc(n, &n->ioq, 1, depth);
	if (err) {
		goto fail;
	}
	cmd = (struct nvme_min_cmd){
		.opc = NVME_MIN_OPC_CREATE_CQ,
		.prp1 = n->ioq.cq_iova,
		.cdw10 = ((depth - 1U) << 16) | 1,
		.cdw11 = 0x1,
	};
	err = nvme_min_admin(n, &cmd);
	if (err) {
		goto fail;
	}
	cmd = (struct nvme_min_cmd){
		.opc = NVME_MIN_OPC_CREATE_SQ,
		.prp1 = n->ioq.sq_iova,
		.cdw10 = ((depth - 1U) << 16) | 1,
		.cdw11 = (1U << 16) | 0x1,
	};
	err = nvme_min_admin(n, &cmd);
	if (err) {
		struct nvme_min_cmd dcq = {.opc = NVME_MIN_OPC_DELETE_CQ, .cdw10 = 1};

		nvme_min_admin(n, &dcq);
		nvme_min_queue_free(n, &n->ioq);
		goto fail;
	}

	return 0;

fail:
	nvme_min_close(n);
	return err;
}

/**
 * Identify into the 4 KiB at iova: the controller with cns 1, namespace nsid with cns 0
 */
static inline int
nvme_min_identify(struct nvme_min *n, uint32_t nsid, uint32_t cns, uint64_t iova)
{
	struct nvme_min_cmd cmd = {
		.opc = NVME_MIN_OPC_IDENTIFY,
		.nsid = nsid,
		.prp1 = iova,
		.cdw10 = cns,
	};

	return nvme_min_admin(n, &cmd);
}

/**
 * Read or write nlb blocks from slba of namespace nsid at iova, on I/O queue pair 1
 *
 * The transfer spans at most two pages, and a second page is the one that
 * follows the first in IOVA.
 *
 * @return 0 on success; -EINVAL when the transfer spans more than two pages.
 */
static inline int
nvme_min_rw(struct nvme_min *n, uint8_t opc, uint32_t nsid, uint64_t slba, uint16_t nlb,
	    uint64_t iova, size_t nbytes)
{
	struct nvme_min_cpl cpl = {0};
	struct nvme_min_cmd cmd = {
		.opc = opc,
		.nsid = nsid,
		.prp1 = iova,
		.cdw10 = (uint32_t)slba,
		.cdw11 = (uint32_t)(slba >> 32),
		.cdw12 = nlb - 1U,
	};
	uint64_t first = iova & ~(NVME_MIN_PAGE - 1);

	if (!nlb || ((iova - first) + nbytes > 2 * NVME_MIN_PAGE)) {
		return -EINVAL;
	}
	if ((iova - first) + nbytes > NVME_MIN_PAGE) {
		cmd.prp2 = first + NVME_MIN_PAGE;
	}

	return nvme_min_submit(n, &n->ioq, &cmd, &cpl);
}

/**
 * The LBA data size of namespace nsid, from Identify Namespace into the heap
 */
static inline int
nvme_min_lba_nbytes(struct nvme_min *n, uint32_t nsid, uint32_t *nbytes)
{
	size_t off;
	uint8_t *id;
	int err;

	err = dmamem_heap_alloc_aligned(n->heap, NVME_MIN_PAGE, NVME_MIN_PAGE, &off);
	if (err) {
		return err;
	}
	id = dmamem_heap_at_va(n->heap, off);
	memset(id, 0, NVME_MIN_PAGE);

	err = nvme_min_identify(n, nsid, 0, dmamem_heap_at_iova(n->heap, off));
	if (!err) {
		uint8_t flbas = id[26] & 0xF;
		uint32_t lbaf;

		memcpy(&lbaf, &id[128 + 4 * flbas], sizeof(lbaf));
		*nbytes = 1U << ((lbaf >> 16) & 0xFF);
	}
	// A command without a completion may still write the buffer
	if (err != -ETIMEDOUT) {
		dmamem_heap_free(n->heap, off);
	}

	return err;
}

#endif
