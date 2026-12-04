// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * CPU-initiated NVMe read/write into AMD GPU memory (hipmem)
 * =========================================================
 *
 * The AMD analog of test_cudamem_nvme_readwrite: the CPU drives a stock NVMe
 * controller (host-memory queues, CPU rings the doorbell), but the data buffers
 * are GPU VRAM allocated via hipmem, so the SSD DMAs straight to/from the GPU
 * over PCIe. Write a pattern host -> GPU -> SSD, read it back SSD -> GPU -> host,
 * and compare. Needs the dmabuf-import module (for dmabuf_import_attach's
 * physical LUT) and an IOMMU in passthrough (iommu=pt) so the NVMe DMAs to the
 * GPU's physical/P2P addresses directly.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie_hip.h>

#define HEAP_NBYTES (16ULL * 1024 * 1024)

struct rte {
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct dmamem host_dmem;
	struct dmamem_heap host_heap;
	struct hipmem_config hip_config;
	struct hipmem_heap hip_heap;
	struct dmamem dmem;
};

struct nvme {
	struct nvme_controller ctrlr;
	struct nvme_qpair ioq;
	size_t ioq_sq, ioq_cq, ioq_prp;
	int ioq_alive;
};

int
rte_init(struct rte *rte)
{
	int err;

	err = hostmem_config_init(&rte->config);
	if (err) {
		printf("FAILED: hostmem_config_init(); err(%d)\n", err);
		return err;
	}

	err = hostmem_hugepage_alloc(HEAP_NBYTES, &rte->hp, &rte->config);
	if (err) {
		printf("FAILED: hostmem_hugepage_alloc(); err(%d)\n", err);
		return err;
	}

	err = dmamem_from_hostmem_registry(&rte->host_dmem, &rte->hp, 0);
	if (err) {
		printf("FAILED: dmamem_from_hostmem_registry(); err(%d)\n", err);
		return err;
	}

	err = dmamem_heap_init(&rte->host_heap, &rte->host_dmem, 4096);
	if (err) {
		printf("FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}

	err = hipInit(0);
	if (err) {
		printf("FAILED: hipInit(); err(%d)\n", err);
		return err;
	}

	err = hipSetDevice(0);
	if (err) {
		printf("FAILED: hipSetDevice(); err(%d)\n", err);
		return err;
	}

	err = hipmem_config_init(&rte->hip_config, 0);
	if (err) {
		printf("FAILED: hipmem_config_init(); err(%d)\n", err);
		return err;
	}

	err = hipmem_heap_init(&rte->hip_heap, 1024 * 1024 * 128ULL, &rte->hip_config);
	if (err) {
		printf("FAILED: hipmem_heap_init(); err(%d)\n", err);
		return err;
	}

	err = dmamem_from_hip_registry(&rte->dmem, &rte->hip_heap, 0);
	if (err) {
		printf("FAILED: dmamem_from_hip_registry(); err(%d)\n", err);
		return err;
	}

	return 0;
}

int
nvme_io(struct nvme *nvme, struct dmamem *dmem, uint8_t opc, void *buffer, size_t buffer_size)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_request *req;
	uint8_t sc, sct;
	int err;

	req = nvme_request_alloc(nvme->ioq.rpool);
	if (!req) {
		err = errno;
		printf("FAILED: nvme_request_alloc(); err(%d)\n", err);
		return err;
	}
	cmd.cid = req->cid;
	cmd.nsid = 1;
	cmd.opc = opc;
	cmd.cdw10 = 0; ///< SLBA == 0
	cmd.cdw12 = 0; ///< NLB == 0

	err = nvme_request_prep_command_prps_contig_dmamem(req, dmem, buffer, buffer_size, &cmd);
	if (err) {
		printf("FAILED: prps_contig_dmamem(); err(%d)\n", err);
		return err;
	}

	err = nvme_qpair_enqueue(&nvme->ioq, &cmd);
	if (err) {
		printf("FAILED: nvme_qpair_enqueue(); err(%d)\n", err);
		return err;
	}

	nvme_qpair_sqdb_update(&nvme->ioq);

	err = nvme_qpair_reap_cpl(&nvme->ioq, nvme->ctrlr.base.timeout_ms, &cpl);
	if (err) {
		printf("FAILED: nvme_qpair_reap_cpl(); err(%d)\n", err);
		return err;
	}

	nvme_request_free(nvme->ioq.rpool, cpl.cid);

	sc = (cpl.status & 0x1FE) >> 1;
	sct = (cpl.status & 0xE00) >> 8;
	if (sc) {
		printf("FAILED: Status Code Type(0x%x), Status Code(0x%x)\n", sct, sc);
		err = EIO;
	}

	return err;
}

int
nvme_init(struct nvme *nvme, const char *bdf, struct rte *rte)
{
	int err;

	err = upcie_device_open_uio(&nvme->ctrlr.dev, bdf);
	if (err) {
		printf("FAILED: upcie_device_open_uio(); err(%d)\n", err);
		return err;
	}

	err = nvme_controller_open_dmamem(&nvme->ctrlr, &rte->host_heap);
	if (err) {
		printf("FAILED: nvme_controller_open_dmamem(); err(%d)\n", err);
		upcie_device_close(&nvme->ctrlr.dev);
		return err;
	}

	err = nvme_controller_create_io_qpair_dmamem(&nvme->ctrlr, &nvme->ioq, 32, &rte->host_heap,
						     &nvme->ioq_sq, &nvme->ioq_cq, &nvme->ioq_prp);
	if (err) {
		printf("FAILED: nvme_controller_create_io_qpair_dmamem(); err(%d)\n", err);
		nvme_controller_close_dmamem(&nvme->ctrlr, &rte->host_heap);
		upcie_device_close(&nvme->ctrlr.dev);
		return err;
	}
	nvme->ioq_alive = 1;

	return 0;
}

void
nvme_term(struct nvme *nvme, struct rte *rte)
{
	if (nvme->ioq_alive) {
		nvme_controller_delete_io_qpair_dmamem(&nvme->ctrlr, &nvme->ioq, &rte->host_heap,
						       nvme->ioq_sq, nvme->ioq_cq, nvme->ioq_prp);
	}
	nvme_controller_close_dmamem(&nvme->ctrlr, &rte->host_heap);
	upcie_device_close(&nvme->ctrlr.dev);
}

/**
 * Read into a small buffer of the caller's own, registered with the dmamem
 *
 * ROCm packs allocations below 2 MiB into a shared buffer object one after the
 * other, so a buffer behind another one does not start where its dma-buf does.
 * The read reaches it only when the registry places it at its offset in the
 * object.
 */
static int
packed_read(struct nvme *nvme, struct rte *rte, const char *expected, size_t nbytes,
	    size_t packed_nbytes)
{
	void *packed = NULL;
	char *actual = NULL;
	int registered = 0;
	int err;

	actual = calloc(1, nbytes);
	if (!actual) {
		err = errno;
		printf("FAILED: calloc(actual); err(%d)\n", err);
		return err;
	}

	err = hipMalloc(&packed, packed_nbytes);
	if (err) {
		printf("FAILED: hipMalloc(%zu); err(%d)\n", packed_nbytes, err);
		goto exit;
	}
	if (!((uint64_t)(uintptr_t)packed & (DMAMEM_HIP_REGISTRY_GRANULARITY - 1))) {
		printf("FAILED: the buffer of %zu bytes starts its granule, so nothing is "
		       "packed\n",
		       packed_nbytes);
		err = EINVAL;
		goto exit;
	}

	err = dmamem_register(&rte->dmem, packed, packed_nbytes);
	if (err) {
		printf("FAILED: dmamem_register(%zu); err(%d)\n", packed_nbytes, err);
		goto exit;
	}
	registered = 1;

	err = hipMemcpyHtoD((hipDeviceptr_t)packed, actual, nbytes);
	if (err) {
		printf("FAILED: hipMemcpyHtoD(actual -> packed); err(%d)\n", err);
		goto exit;
	}

	err = nvme_io(nvme, &rte->dmem, 0x2, packed, nbytes);
	if (err) {
		printf("FAILED: nvme_io(read into packed); err(%d)\n", err);
		goto exit;
	}

	err = hipMemcpyDtoH(actual, (hipDeviceptr_t)packed, nbytes);
	if (err) {
		printf("FAILED: hipMemcpyDtoH(packed -> actual); err(%d)\n", err);
		goto exit;
	}

	if (memcmp(expected, actual, nbytes)) {
		printf("FAILED: written data != data read into the buffer of %zu bytes\n",
		       packed_nbytes);
		printf("Wrote: %.*s\n", (int)nbytes, expected);
		printf("Read: %.*s\n", (int)nbytes, actual);
		err = EIO;
		goto exit;
	}
	printf("SUCCESS: written data == data read into the buffer of %zu bytes\n", packed_nbytes);

exit:
	if (registered) {
		int uerr = dmamem_unregister(&rte->dmem, packed);

		if (uerr) {
			printf("FAILED: dmamem_unregister(%zu); err(%d)\n", packed_nbytes, uerr);
			err = err ? err : uerr;
		}
	}
	hipFree(packed);
	free(actual);

	return err;
}

/**
 * Read into buffers packed behind a spacer: one of whole pages, and one whose
 * size the export has to round up
 */
static int
packed_reads(struct nvme *nvme, struct rte *rte, const char *expected, size_t nbytes)
{
	const size_t sizes[] = {32768, 5000};
	void *spacer = NULL;
	int err;

	err = hipMalloc(&spacer, 4096);
	if (err) {
		printf("FAILED: hipMalloc(spacer); err(%d)\n", err);
		return err;
	}

	for (size_t i = 0; !err && (i < (sizeof(sizes) / sizeof(*sizes))); ++i) {
		err = packed_read(nvme, rte, expected, nbytes, sizes[i]);
	}

	hipFree(spacer);

	return err;
}

int
main(int argc, char **argv)
{
	struct nvme nvme = {0};
	struct rte rte = {0};
	const size_t buffer_size = 82 * sizeof(char);
	void *write_buf = NULL, *read_buf = NULL;
	char *expected = NULL, *actual = NULL;
	int err;

	if (argc != 2) {
		printf("Usage: %s <PCI-BDF>\n", argv[0]);
		return 1;
	}

	err = rte_init(&rte);
	if (err) {
		printf("FAILED: rte_init(); err(%d)\n", err);
		return err;
	}

	err = nvme_init(&nvme, argv[1], &rte);
	if (err) {
		printf("FAILED: nvme_init(); err(%d)\n", err);
		return err;
	}

	write_buf = hipmem_dma_malloc(&rte.hip_heap, buffer_size);
	if (!write_buf) {
		err = errno;
		printf("FAILED: hipmem_dma_malloc(write_buf); err(%d)\n", err);
		goto exit;
	}

	read_buf = hipmem_dma_malloc(&rte.hip_heap, buffer_size);
	if (!read_buf) {
		err = errno;
		printf("FAILED: hipmem_dma_malloc(read_buf); err(%d)\n", err);
		goto exit;
	}

	expected = malloc(buffer_size);
	if (!expected) {
		err = errno;
		printf("FAILED: malloc(expected); err(%d)\n", err);
		goto exit;
	}

	actual = malloc(buffer_size);
	if (!actual) {
		err = errno;
		printf("FAILED: malloc(actual); err(%d)\n", err);
		goto exit;
	}

	for (size_t i = 0; i < buffer_size; i++) {
		expected[i] = (i % 26) + 65;
	}

	memset(actual, 0, buffer_size);

	err = hipMemcpyHtoD((hipDeviceptr_t)write_buf, expected, buffer_size);
	if (err) {
		printf("FAILED: hipMemcpyHtoD(expected -> write_buf); err(%d)\n", err);
		goto exit;
	}

	err = hipMemcpyHtoD((hipDeviceptr_t)read_buf, actual, buffer_size);
	if (err) {
		printf("FAILED: hipMemcpyHtoD(actual -> read_buf); err(%d)\n", err);
		goto exit;
	}

	err = nvme_io(&nvme, &rte.dmem, 0x1, write_buf, buffer_size);
	if (err) {
		printf("FAILED: nvme_io(write); err(%d)\n", err);
		goto exit;
	}

	err = nvme_io(&nvme, &rte.dmem, 0x2, read_buf, buffer_size);
	if (err) {
		printf("FAILED: nvme_io(read); err(%d)\n", err);
		goto exit;
	}

	err = hipMemcpyDtoH(actual, (hipDeviceptr_t)read_buf, buffer_size);
	if (err) {
		printf("FAILED: hipMemcpyDtoH(read_buf -> actual); err(%d)\n", err);
		goto exit;
	}

	for (size_t i = 0; i < buffer_size; i++) {
		if (expected[i] != actual[i]) {
			printf("FAILED: written data != read data\n");
			printf("Wrote: %.*s\n", (int)buffer_size, expected);
			printf("Read: %.*s\n", (int)buffer_size, actual);
			err = EIO;
			goto exit;
		}
	}
	printf("SUCCESS: written data == read data\n");

	err = packed_reads(&nvme, &rte, expected, buffer_size);

exit:
	hipmem_dma_free(&rte.hip_heap, write_buf);
	hipmem_dma_free(&rte.hip_heap, read_buf);
	free(expected);
	free(actual);
	nvme_term(&nvme, &rte);
	dmamem_heap_term(&rte.host_heap);
	dmamem_destroy(&rte.host_dmem);
	hostmem_hugepage_free(&rte.hp);
	dmamem_destroy(&rte.dmem);
	hipmem_heap_term(&rte.hip_heap);

	return err;
}
