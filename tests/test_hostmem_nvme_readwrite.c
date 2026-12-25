// SPDX-License-Identifier: BSD-3-Clause

/**
 * NVMe write and read through uio_pci_generic, with the buffers in host memory
 * ============================================================================
 *
 * Writes LBA 0 of namespace 1 and reads it back; fails when the bytes differ. The PRPs are
 * physical addresses, so the test needs iommu=pt or no IOMMU.
 *
 * Usage:
 *   test_hostmem_nvme_readwrite <PCI-BDF>
 */

#include "nvme_min.h"

#define HEAP_NBYTES (16ULL * 1024 * 1024)

struct rte {
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct dmamem dmem;
	struct dmamem_heap heap;
	struct upcie_device dev;
	struct nvme_min ctrlr;
	int hp_alive, dmem_alive, heap_alive, dev_alive, ctrlr_alive;
};

static void
rte_term(struct rte *rte)
{
	if (rte->ctrlr_alive) {
		nvme_min_close(&rte->ctrlr);
	}
	if (rte->dev_alive) {
		upcie_device_close(&rte->dev);
	}
	if (rte->heap_alive) {
		dmamem_heap_term(&rte->heap);
	}
	if (rte->dmem_alive) {
		dmamem_destroy(&rte->dmem);
	}
	if (rte->hp_alive) {
		hostmem_hugepage_free(&rte->hp);
	}
}

static int
rte_init(struct rte *rte, const char *bdf)
{
	int err;

	err = hostmem_config_init(&rte->config);
	if (err) {
		printf("FAILED: hostmem_config_init(); err(%d)\n", err);
		return err;
	}

	err = hostmem_hugepage_alloc(HEAP_NBYTES, &rte->hp, &rte->config);
	if (err) {
		printf("FAILED: hostmem_hugepage_alloc(); err(%d); are hugepages reserved?\n",
		       err);
		return err;
	}
	rte->hp_alive = 1;

	err = dmamem_from_hostmem_registry(&rte->dmem, &rte->hp, 0);
	if (err) {
		printf("FAILED: dmamem_from_hostmem_registry(); err(%d); missing CAP_SYS_ADMIN?\n",
		       err);
		return err;
	}
	rte->dmem_alive = 1;

	err = dmamem_heap_init(&rte->heap, &rte->dmem, 4096);
	if (err) {
		printf("FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}
	rte->heap_alive = 1;

	err = upcie_device_open_uio(&rte->dev, bdf);
	if (err) {
		printf("FAILED: upcie_device_open_uio(%s); err(%d)\n", bdf, err);
		return err;
	}
	rte->dev_alive = 1;

	err = nvme_min_open(&rte->ctrlr, &rte->dev, &rte->heap);
	if (err) {
		printf("FAILED: nvme_min_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	rte->ctrlr_alive = 1;

	return 0;
}

static int
nvme_io(struct rte *rte, uint8_t opc, void *buffer, size_t buffer_size)
{
	int err;

	err = nvme_min_rw(&rte->ctrlr, opc, 1, 0, 1, dmamem_va_to_iova(&rte->dmem, buffer),
			  buffer_size);
	if (err) {
		printf("FAILED: nvme_min_rw(opc(0x%x)); err(%d)\n", opc, err);
	}

	return err;
}

int
main(int argc, char **argv)
{
	struct rte rte = {0};
	const size_t buffer_size = 82 * sizeof(char);
	size_t write_off = 0, read_off = 0;
	char *write_buf, *read_buf;
	int err;

	if (argc != 2) {
		printf("Usage: %s <PCI-BDF>\n", argv[0]);
		return 1;
	}

	err = rte_init(&rte, argv[1]);
	if (err) {
		printf("FAILED: rte_init(); err(%d)\n", err);
		goto exit;
	}

	err = dmamem_heap_alloc(&rte.heap, buffer_size, &write_off);
	if (err) {
		printf("FAILED: dmamem_heap_alloc(write_buf); err(%d)\n", err);
		goto exit;
	}
	err = dmamem_heap_alloc(&rte.heap, buffer_size, &read_off);
	if (err) {
		printf("FAILED: dmamem_heap_alloc(read_buf); err(%d)\n", err);
		goto exit;
	}
	write_buf = dmamem_heap_at_va(&rte.heap, write_off);
	read_buf = dmamem_heap_at_va(&rte.heap, read_off);

	// Fill write buffer with ascii characters
	for (size_t i = 0; i < buffer_size; i++) {
		write_buf[i] = (i % 26) + 65;
	}

	memset(read_buf, 0, buffer_size);

	err = nvme_io(&rte, 0x1, write_buf, buffer_size);
	if (err) {
		printf("FAILED: nvme_io(write); err(%d)\n", err);
		goto exit;
	}

	err = nvme_io(&rte, 0x2, read_buf, buffer_size);
	if (err) {
		printf("FAILED: nvme_io(read); err(%d)\n", err);
		goto exit;
	}

	for (size_t i = 0; i < buffer_size; i++) {
		if (write_buf[i] != read_buf[i]) {
			printf("FAILED: written data != read data\n");
			printf("Wrote: %.*s\n", (int)buffer_size, write_buf);
			printf("Read: %.*s\n", (int)buffer_size, read_buf);
			err = -EIO;
			goto exit;
		}
	}
	printf("SUCCESS: written data == read data\n");

exit:
	rte_term(&rte);

	return err ? 1 : 0;
}
