// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe read and write on memory registered by its dma-buf
 * =======================================================
 *
 * The memory is a udmabuf of a hugetlb memfd, exported by the test as any
 * program exports the memory it hands uPCIe, and registered twice with
 * dmamem_register_dmabuf(): at an offset in its first granule and at an offset
 * in its second. The controller writes LBA 0 from the first registration and
 * reads it into the second, and the CPU compares the two.
 *
 * With one argument the controller is bound to uio_pci_generic and reaches
 * the dma-buf's physical addresses, from dmamem_from_dmabuf_registry(), which
 * needs the dmabuf_import module and iommu=pt/off. With a vfio cdev as the
 * second argument the controller is in an iommufd IOAS, and the iommu_map_pa
 * module maps the dma-buf into its domain, through dmamem_from_iommu_map_pa()
 * with the callbacks of dmamem_dmabuf_registry.h. Both write LBA 0 of
 * namespace 1.
 *
 * Usage:
 *   test_dmamem_dmabuf_registry_nvme <PCI-BDF> [<vfio-cdev>]
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

/** The IOVA window of iommu_map_pa, inside the 39-bit aperture of VT-d */
#define TEST_IOVA_BASE (256ULL << 30)
#define TEST_IOVA_SIZE (64ULL << 30)

#define TEST_HOSTMEM_BYTES (64ULL << 20)
#define TEST_GRANULE (2ULL << 20)
#define TEST_DMABUF_BYTES (2 * TEST_GRANULE)
#define TEST_XFER_BYTES 4096u
#define TEST_NSID 1u

struct rte {
	struct iommufd iommufd;
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct dmamem host_dmem;
	struct dmamem_heap host_heap;
	struct dmamem src; ///< The memfd the dma-buf is made of; the CPU's view of it
	int dmabuf_fd;     ///< The udmabuf of src
	struct dmamem_dmabuf_backend backend;
	struct dmamem dmem; ///< Translates the dma-buf's registrations
	struct dmamem_iommu_map_pa imp;
	struct nvme_controller ctrlr;
	struct nvme_qpair ioq;
	size_t ioq_sq, ioq_cq, ioq_prp;
	uint32_t lba_bytes;
	int vfio, src_alive, dmem_alive, imp_alive, ctrlr_alive, ioq_alive;
};

static int
nvme_io(struct rte *rte, struct dmamem *dmem, uint8_t opc, void *buf, size_t nbytes)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_request *req;
	int err;

	req = nvme_request_alloc(rte->ioq.rpool);
	if (!req) {
		return -ENOMEM;
	}
	cmd.cid = req->cid;
	cmd.nsid = TEST_NSID;
	cmd.opc = opc;
	cmd.cdw12 = (uint32_t)(nbytes / rte->lba_bytes) - 1;

	err = nvme_request_prep_command_prps_contig(req, dmem, buf, nbytes, &cmd);
	if (err) {
		printf("# FAILED: prps_contig(%p); err(%d)\n", buf, err);
		nvme_request_free(rte->ioq.rpool, req->cid);
		return err;
	}
	err = nvme_qpair_enqueue(&rte->ioq, &cmd);
	if (err) {
		nvme_request_free(rte->ioq.rpool, req->cid);
		return err;
	}
	nvme_qpair_sqdb_update(&rte->ioq);

	err = nvme_qpair_reap_cpl(&rte->ioq, rte->ctrlr.base.timeout_ms, &cpl);
	if (err) {
		// The command may still complete, so its cid stays taken
		printf("# FAILED: nvme_qpair_reap_cpl(); err(%d)\n", err);
		return err;
	}
	nvme_request_free(rte->ioq.rpool, cpl.cid);
	if ((cpl.status >> 1) & 0x7FF) {
		printf("# FAILED: opc(0x%x) status(0x%x)\n", opc, cpl.status);
		return -EIO;
	}

	return 0;
}

/**
 * The LBA size of namespace TEST_NSID, from Identify Namespace
 */
static int
read_lba_bytes(struct rte *rte)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	uint32_t lbaf, lbads;
	size_t off = 0;
	uint8_t *buf;
	int err;

	err = dmamem_heap_alloc_aligned(&rte->host_heap, 4096, 4096, &off);
	if (err) {
		return err;
	}
	buf = dmamem_heap_at_va(&rte->host_heap, off);
	memset(buf, 0, 4096);

	cmd.opc = 0x6;
	cmd.cid = 1;
	cmd.nsid = TEST_NSID;
	cmd.prp1 = dmamem_heap_at_iova(&rte->host_heap, off);

	err = nvme_qpair_enqueue(&rte->ctrlr.aq, &cmd);
	if (!err) {
		nvme_qpair_sqdb_update(&rte->ctrlr.aq);
		err = nvme_qpair_reap_cpl(&rte->ctrlr.aq, rte->ctrlr.base.admin_timeout_ms, &cpl);
		if (err) {
			// The controller may still write the buffer, so it stays allocated
			return err;
		}
	}
	if (!err && ((cpl.status >> 1) & 0x7FF)) {
		err = -EIO;
	}
	if (!err) {
		// LBADS, byte 2 of the format FLBAS[3:0] names in the table at byte 128
		memcpy(&lbaf, &buf[128 + (buf[26] & 0xF) * 4], sizeof(lbaf));
		lbads = (lbaf >> 16) & 0xFF;
		if ((lbads < 9) || (lbads > 12) || (TEST_XFER_BYTES % (1u << lbads))) {
			err = -ENOTSUP;
		} else {
			rte->lba_bytes = 1u << lbads;
		}
	}
	dmamem_heap_free(&rte->host_heap, off);

	return err;
}

static int
rte_init(struct rte *rte, const char *bdf, const char *cdev)
{
	int err;

	rte->dmabuf_fd = -1;
	rte->vfio = cdev != NULL;

	if (rte->vfio) {
		if (iommufd_open(&rte->iommufd) || iommufd_ioas_alloc(&rte->iommufd)) {
			printf("# FAILED: iommufd open/alloc; is an IOMMU enabled?\n");
			return -ENODEV;
		}
		err = dmamem_from_memfd(&rte->host_dmem, &rte->iommufd, TEST_HOSTMEM_BYTES,
					TEST_GRANULE);
	} else {
		err = hostmem_config_init(&rte->config);
		err = err ? err
			  : hostmem_hugepage_alloc(TEST_HOSTMEM_BYTES, &rte->hp, &rte->config);
		err = err ? err : dmamem_from_hostmem_registry(&rte->host_dmem, &rte->hp, 0);
	}
	if (err) {
		printf("# FAILED: host memory; err(%d); are hugepages reserved?\n", err);
		return err;
	}
	err = dmamem_heap_init(&rte->host_heap, &rte->host_dmem, 4096);
	if (err) {
		return err;
	}

	err = dmamem_from_memfd(&rte->src, NULL, TEST_DMABUF_BYTES, TEST_GRANULE);
	if (err) {
		printf("# FAILED: dmamem_from_memfd(src); err(%d)\n", err);
		return err;
	}
	rte->src_alive = 1;
	err = dmamem_export_udmabuf(&rte->src, 0, TEST_DMABUF_BYTES, &rte->dmabuf_fd);
	if (err) {
		printf("# FAILED: dmamem_export_udmabuf(); err(%d); is udmabuf loaded?\n", err);
		return err;
	}

	if (rte->vfio) {
		err = upcie_device_open_vfio_cdev(&rte->ctrlr.dev, cdev, &rte->iommufd);
	} else {
		err = upcie_device_open_uio(&rte->ctrlr.dev, bdf);
	}
	if (err) {
		printf("# FAILED: opening %s; err(%d)\n", bdf, err);
		return err;
	}
	err = nvme_controller_open(&rte->ctrlr, &rte->host_heap);
	if (err) {
		printf("# FAILED: nvme_controller_open(); err(%d)\n", err);
		upcie_device_close(&rte->ctrlr.dev);
		return err;
	}
	rte->ctrlr_alive = 1;

	err = read_lba_bytes(rte);
	if (err) {
		printf("# FAILED: read_lba_bytes(); err(%d)\n", err);
		return err;
	}

	if (rte->vfio) {
		err = dmamem_iommu_map_pa_open(&rte->imp, bdf, TEST_IOVA_BASE, TEST_IOVA_SIZE);
		if (err) {
			printf("# FAILED: dmamem_iommu_map_pa_open(); err(%d); is iommu_map_pa "
			       "loaded?\n",
			       err);
			return err;
		}
		rte->imp_alive = 1;
		err = dmamem_iommu_map_pa_reserve_window(&rte->imp, &rte->iommufd);
		err = err ? err
			  : dmamem_from_iommu_map_pa(
				    &rte->dmem, &rte->imp, TEST_GRANULE, 0,
				    dmamem_dmabuf_registry_range, dmamem_dmabuf_registry_populate,
				    dmamem_dmabuf_registry_release, &rte->backend);
		rte->backend.fd = -1;
	} else {
		err = dmamem_from_dmabuf_registry(&rte->dmem, &rte->backend, TEST_GRANULE, 0);
	}
	if (err) {
		printf("# FAILED: the dma-buf dmamem; err(%d)\n", err);
		return err;
	}
	rte->dmem_alive = 1;

	err = nvme_controller_create_io_qpair(&rte->ctrlr, &rte->ioq, 32, &rte->host_heap,
					      &rte->ioq_sq, &rte->ioq_cq, &rte->ioq_prp);
	if (err) {
		printf("# FAILED: nvme_controller_create_io_qpair(); err(%d)\n", err);
		return err;
	}
	rte->ioq_alive = 1;

	return 0;
}

static void
rte_term(struct rte *rte)
{
	if (rte->ioq_alive) {
		nvme_controller_delete_io_qpair(&rte->ctrlr, &rte->ioq, &rte->host_heap,
						rte->ioq_sq, rte->ioq_cq, rte->ioq_prp);
	}
	// Unmapped from the domain that closing the controller replaces
	if (rte->dmem_alive) {
		dmamem_destroy(&rte->dmem);
	}
	if (rte->imp_alive) {
		dmamem_iommu_map_pa_close(&rte->imp);
	}
	if (rte->ctrlr_alive) {
		nvme_controller_close(&rte->ctrlr, &rte->host_heap);
		upcie_device_close(&rte->ctrlr.dev);
	}
	if (rte->dmabuf_fd >= 0) {
		close(rte->dmabuf_fd);
	}
	if (rte->src_alive) {
		dmamem_destroy(&rte->src);
	}
	dmamem_heap_term(&rte->host_heap);
	dmamem_destroy(&rte->host_dmem);
	if (!rte->vfio) {
		hostmem_hugepage_free(&rte->hp);
	} else if (rte->iommufd.fd > 0) {
		iommufd_destroy(&rte->iommufd, rte->iommufd.ioas_id);
		iommufd_close(&rte->iommufd);
	}
}

/**
 * Register `nbytes` at `offset` into the dma-buf
 */
static int
register_at(struct rte *rte, uint64_t offset, size_t nbytes)
{
	struct upcie_mem_info mem = {
		.kind = UPCIE_MEM_KIND_HOST,
		.va = (uint64_t)(uintptr_t)rte->src.cpu_va + offset,
		.nbytes = nbytes,
		.dmabuf_offset = offset,
		.dmabuf_fd = rte->dmabuf_fd,
	};
	int err;

	err = dmamem_register_dmabuf(&rte->dmem, &rte->backend, &mem);
	if (err) {
		printf("# FAILED: dmamem_register_dmabuf(offset 0x%" PRIx64 "); err(%d)\n", offset,
		       err);
	}

	return err;
}

int
main(int argc, char **argv)
{
	const uint64_t woff = 0x1000, roff = TEST_GRANULE + 0x3000;
	struct rte rte = {0};
	uint8_t *wbuf, *rbuf;
	int err;

	if ((argc != 2) && (argc != 3)) {
		printf("Usage: %s <PCI-BDF> [<vfio-cdev>]\n", argv[0]);
		return 1;
	}

	err = rte_init(&rte, argv[1], (argc == 3) ? argv[2] : NULL);
	if (err) {
		goto exit;
	}
	wbuf = (uint8_t *)rte.src.cpu_va + woff;
	rbuf = (uint8_t *)rte.src.cpu_va + roff;

	err = register_at(&rte, woff, TEST_XFER_BYTES);
	err = err ? err : register_at(&rte, roff, TEST_XFER_BYTES);
	if (err) {
		goto exit;
	}

	for (size_t i = 0; i < TEST_XFER_BYTES; ++i) {
		wbuf[i] = (uint8_t)((i * 7 + 29) & 0xFF);
	}
	memset(rbuf, 0xA5, TEST_XFER_BYTES);

	err = nvme_io(&rte, &rte.dmem, 0x1, wbuf, TEST_XFER_BYTES);
	err = err ? err : nvme_io(&rte, &rte.dmem, 0x2, rbuf, TEST_XFER_BYTES);
	if (!err && memcmp(wbuf, rbuf, TEST_XFER_BYTES)) {
		printf("# FAILED: the data read into the dma-buf is not the data written from "
		       "it\n");
		err = -EIO;
	}

	dmamem_unregister(&rte.dmem, wbuf);
	dmamem_unregister(&rte.dmem, rbuf);

exit:
	rte_term(&rte);
	printf("%s 1 - NVMe I/O on a dma-buf, %s\n1..1\n", err ? "not ok" : "ok",
	       rte.vfio ? "through iommu_map_pa" : "by physical address");

	return err ? 1 : 0;
}
