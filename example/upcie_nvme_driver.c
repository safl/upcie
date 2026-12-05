// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Reference NVMe driver on uPCIe
 * ==============================
 *
 * Opens an address space, with the memory the controller reaches, of a kind that fits the kernel
 * driver the controller is bound to: none, by physical address, for uio_pci_generic; for vfio-pci
 * the IOAS of an iommufd when /dev/iommu is usable and a type1 container otherwise
 * (UPCIE_VFIO_MODE=type1 or iommufd forces the choice). Then it opens the controller into it, with
 * its queues in a heap on that memory. From the address space onwards the code is the same for
 * all three.
 *
 * Usage:
 *   upcie_nvme_driver <PCI-BDF>
 */

#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#ifndef HEAP_NBYTES
#define HEAP_NBYTES (16ULL * 1024 * 1024)
#endif

/**
 * The kind of address space for a function bound to the given driver; for vfio-pci from
 * UPCIE_VFIO_MODE (auto|type1|iommufd)
 */
static uint8_t
aspace_kind(const char *driver)
{
	const char *mode = getenv("UPCIE_VFIO_MODE");

	if (!strcmp(driver, "uio_pci_generic")) {
		return UPCIE_IPC_ASPACE_KIND_NONE;
	}
	if (mode && !strcmp(mode, "type1")) {
		return UPCIE_IPC_ASPACE_KIND_TYPE1;
	}
	if (mode && !strcmp(mode, "iommufd")) {
		return UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	}
	if (mode && *mode && strcmp(mode, "auto")) {
		printf("WARN: UPCIE_VFIO_MODE='%s' unknown; using auto\n", mode);
	}
	return 0;
}

/**
 * Everything the driver holds for a controller, in an address space it may share with others
 */
struct nvme {
	struct upcie_aspace *aspace;
	struct dmamem_heap heap;
	struct nvme_controller ctrlr;

	struct nvme_qpair ioq;
	size_t ioq_sq, ioq_cq, ioq_prp;

	int dev_alive, heap_alive, ctrlr_alive, ioq_alive;
	int keep; ///< The memory under the heap stays to the end of the process
};

/**
 * Leave the heap and the memory under it to the end of the process
 *
 * For -EBUSY from the controller's open and close: Bus Master could not be cleared on a
 * controller that did not disable, so it may still DMA into the admin queue.
 */
static void
nvme_keep_memory(struct nvme *nvme)
{
	printf("# the controller may still DMA into the admin queue; keeping its memory\n");
	nvme->heap_alive = 0;
	nvme->keep = 1;
}

static void
nvme_term(struct nvme *nvme)
{
	if (nvme->ioq_alive) {
		nvme_controller_delete_io_qpair_dmamem(&nvme->ctrlr, &nvme->ioq, &nvme->heap,
						       nvme->ioq_sq, nvme->ioq_cq, nvme->ioq_prp);
		nvme->ioq_alive = 0;
	}
	if (nvme->ctrlr_alive) {
		if (nvme_controller_close_dmamem(&nvme->ctrlr, &nvme->heap) == -EBUSY) {
			nvme_keep_memory(nvme);
		}
		nvme->ctrlr_alive = 0;
	}
	if (nvme->heap_alive) {
		dmamem_heap_term(&nvme->heap);
		nvme->heap_alive = 0;
	}
	if (nvme->dev_alive) {
		upcie_aspace_device_close(nvme->aspace, &nvme->ctrlr.dev);
		nvme->dev_alive = 0;
	}
}

/**
 * Open the function into the address space, a heap on dmem, memory of the address space, and the
 * controller with its admin queue in the heap
 */
static int
nvme_open(struct nvme *nvme, struct upcie_aspace *aspace, struct dmamem *dmem, const char *bdf)
{
	int err;

	nvme->aspace = aspace;
	err = upcie_aspace_device_open(aspace, &nvme->ctrlr.dev, bdf);
	if (err) {
		printf("FAILED: upcie_aspace_device_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	nvme->dev_alive = 1;

	err = dmamem_heap_init(&nvme->heap, dmem, 4096);
	if (err) {
		printf("FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}
	nvme->heap_alive = 1;

	err = nvme_controller_open_dmamem(&nvme->ctrlr, &nvme->heap);
	if (err == -EBUSY) {
		nvme_keep_memory(nvme);
	}
	if (err) {
		printf("FAILED: nvme_controller_open_dmamem(%s); err(%d)\n", bdf, err);
		return err;
	}
	nvme->ctrlr_alive = 1;

	return 0;
}

/**
 * Identify Controller (opcode 0x6, CNS 1) and print the serial and model numbers
 *
 * When the command was not reaped the controller may still write the buffer, so the buffer is
 * leaked rather than returned to the heap.
 */
static int
nvme_identify(struct nvme *nvme)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	size_t off = 0;
	uint8_t *buf;
	int err;

	err = dmamem_heap_alloc_aligned(&nvme->heap, 4096, 4096, &off);
	if (err) {
		printf("FAILED: dmamem_heap_alloc_aligned(identify); err(%d)\n", err);
		return err;
	}
	buf = dmamem_heap_at_va(&nvme->heap, off);
	memset(buf, 0, 4096);

	cmd.opc = 0x6;
	cmd.cid = 1;
	cmd.prp1 = dmamem_heap_at_iova(&nvme->heap, off);
	cmd.cdw10 = 1;

	err = nvme_qpair_submit_sync(&nvme->ctrlr.aq, &cmd, nvme->ctrlr.base.admin_timeout_ms,
				     &cpl);
	if (err == -EIO) {
		printf("FAILED: IDENTIFY status(0x%x)\n", cpl.status);
		goto exit;
	}
	if (err) {
		printf("FAILED: nvme_qpair_submit_sync(identify); err(%d)\n", err);
		return err;
	}
	if ((cpl.status >> 1) & 0x7FF) {
		printf("FAILED: IDENTIFY status(0x%x)\n", cpl.status);
		err = -EIO;
		goto exit;
	}

	printf("SN('%.*s')\n", 20, buf + 4);
	printf("MN('%.*s')\n", 40, buf + 24);

exit:
	dmamem_heap_free(&nvme->heap, off);

	return err;
}

static int
nvme_init(struct nvme *nvme, struct upcie_aspace *aspace, const char *bdf)
{
	int err;

	err = nvme_open(nvme, aspace, &aspace->mem.dmem, bdf);
	if (err) {
		return err;
	}

	err = nvme_identify(nvme);
	if (err) {
		return err;
	}

	err = nvme_controller_create_io_qpair_dmamem(&nvme->ctrlr, &nvme->ioq, 32, &nvme->heap,
						     &nvme->ioq_sq, &nvme->ioq_cq, &nvme->ioq_prp);
	if (err) {
		printf("FAILED: nvme_controller_create_io_qpair_dmamem(); err(%d)\n", err);
		return err;
	}
	nvme->ioq_alive = 1;

	return 0;
}

int
main(int argc, char **argv)
{
	struct upcie_aspace aspace;
	struct nvme nvme = {0};
	char driver[32];
	int err;

	if (argc != 2) {
		printf("Usage: %s <PCI-BDF>\n", argv[0]);
		return 1;
	}

	err = pci_func_driver(argv[1], driver, sizeof(driver));
	if (err) {
		printf("FAILED: pci_func_driver(%s); err(%d)\n", argv[1], err);
		return 1;
	}
	err = upcie_aspace_open(&aspace, &(struct upcie_aspace_opts){.kind = aspace_kind(driver),
								     .nbytes = HEAP_NBYTES});
	if (err) {
		printf("FAILED: upcie_aspace_open(); err(%d); are hugepages reserved?\n", err);
		return 1;
	}

	err = nvme_init(&nvme, &aspace, argv[1]);
	if (err) {
		printf("FAILED: nvme_init(); err(%d)\n", err);
	}

	nvme_term(&nvme);
	if (!nvme.keep) {
		upcie_aspace_close(&aspace);
	}

	return err ? 1 : 0;
}
