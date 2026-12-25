// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe read and write on memory registered by its dma-buf
 * =======================================================
 *
 * The memory is a udmabuf of a hugetlb memfd, which the test exports as a
 * program exports the memory that it registers with uPCIe. The test registers
 * the udmabuf twice with dmamem_register_dmabuf(): at an offset in its first
 * granule and at an offset in its second. The test writes LBA 0 from the first
 * registration, reads LBA 0 into the second, and compares the two buffers.
 *
 * With one argument, the controller is bound to uio_pci_generic and accesses
 * the dma-buf at its physical addresses, which dmamem_from_dmabuf_registry()
 * obtains through the dmabuf_import module; this needs iommu=pt or no IOMMU.
 * With a vfio cdev as the second argument, the controller is attached to an
 * iommufd IOAS, and the iommu_map_pa module maps the dma-buf into the IOMMU
 * domain of the controller, through dmamem_from_iommu_map_pa() with the
 * callbacks of dmamem_dmabuf_registry.h. In both cases, the test writes LBA 0
 * of namespace 1.
 *
 * Usage:
 *   test_dmamem_dmabuf_registry_nvme <PCI-BDF> [<vfio-cdev>]
 */
#include "nvme_min.h"

/** The IOVA range of iommu_map_pa, inside the 39-bit aperture of VT-d */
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
	struct dmamem src; ///< The memfd of the udmabuf, mapped for the CPU
	int dmabuf_fd;     ///< The udmabuf of src
	struct dmamem_dmabuf_backend backend;
	struct dmamem dmem; ///< Translates the addresses of the registrations of the dma-buf
	struct dmamem_iommu_map_pa imp;
	struct upcie_device dev;
	struct nvme_min ctrlr;
	uint32_t lba_bytes;
	int vfio, src_alive, dmem_alive, imp_alive, ctrlr_alive;
};

static int
nvme_io(struct rte *rte, struct dmamem *dmem, uint8_t opc, void *buf, size_t nbytes)
{
	uint64_t iova = dmamem_va_to_iova(dmem, buf);
	int err;

	if (!iova) {
		printf("# FAILED: dmamem_va_to_iova(%p)\n", buf);
		return -EINVAL;
	}
	err = nvme_min_rw(&rte->ctrlr, opc, TEST_NSID, 0, nbytes / rte->lba_bytes, iova, nbytes);
	if (err) {
		printf("# FAILED: nvme_min_rw(opc(0x%x)); err(%d)\n", opc, err);
	}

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
		printf("# FAILED: dmamem_export_udmabuf(); err(%d); no /dev/udmabuf?\n", err);
		return err;
	}

	if (cdev) {
		err = upcie_device_open_vfio_cdev(&rte->dev, cdev, &rte->iommufd);
	} else {
		err = upcie_device_open_uio(&rte->dev, bdf);
	}
	if (err) {
		printf("# FAILED: opening %s; err(%d)\n", bdf, err);
		return err;
	}
	err = nvme_min_open(&rte->ctrlr, &rte->dev, &rte->host_heap);
	if (err) {
		printf("# FAILED: nvme_min_open(); err(%d)\n", err);
		upcie_device_close(&rte->dev);
		return err;
	}
	rte->ctrlr_alive = 1;

	err = nvme_min_lba_nbytes(&rte->ctrlr, TEST_NSID, &rte->lba_bytes);
	if (err || (rte->lba_bytes > TEST_XFER_BYTES)) {
		printf("# FAILED: nvme_min_lba_nbytes(); err(%d), lba_bytes(%u)\n", err,
		       rte->lba_bytes);
		return err ? err : -ENOTSUP;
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
		printf("# FAILED: creating the dmamem of the dma-buf; err(%d)\n", err);
		return err;
	}
	rte->dmem_alive = 1;

	return 0;
}

static void
rte_term(struct rte *rte)
{
	// dmamem_destroy() unmaps from the IOMMU domain of the controller, so it runs before
	// upcie_device_close() detaches the controller from that domain
	if (rte->dmem_alive) {
		dmamem_destroy(&rte->dmem);
	}
	if (rte->imp_alive) {
		dmamem_iommu_map_pa_close(&rte->imp);
	}
	if (rte->ctrlr_alive) {
		nvme_min_close(&rte->ctrlr);
		upcie_device_close(&rte->dev);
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
 * Register the nbytes at offset in the dma-buf with dmamem_register_dmabuf()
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
