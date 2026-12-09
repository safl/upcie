// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe DMA into GPU VRAM via a shared iommufd IOAS (end-to-end proof)
 * ==================================================================
 *
 * Attach an NVMe controller and a vfio-pci-bound GPU to the SAME iommufd
 * IOAS, import the GPU's BAR (the VRAM window when ReBAR is on) as a
 * dmamem via VFIO_DEVICE_FEATURE_DMA_BUF, and issue an NVMe IDENTIFY
 * CONTROLLER whose PRP1 points into that VRAM IOVA range. The controller
 * DMAs the 4 KiB identify response directly into GPU memory; we then peek
 * at that VRAM offset by mmap-ing the GPU BAR through the vfio device fd
 * and compare the 4 KiB with an IDENTIFY CONTROLLER into host memory.
 *
 * On top of that IDENTIFY proof, an IO-queue-pair WRITE exercises the
 * fragile peer direction: the controller *reads* GPU VRAM over PCIe
 * (PRP1 in VRAM) and writes it to LBA 0, verified by reading LBA 0 back
 * into host memory. This overwrites LBA 0 on the DUT.
 *
 * Usage:
 *   test_dmamem_nvme_vram <nvme_cdev> <gpu_cdev> <gpu_bar_index> <gpu_bar_size>
 *   e.g.
 *   test_dmamem_nvme_vram /dev/vfio/devices/vfio0 /dev/vfio/devices/vfio1 0 0x400000000
 */
#include "nvme_min.h"

#define IDENTIFY_OFFSET 0x2000 /* 8 KiB into VRAM, arbitrary */
#define WRITE_NBYTES 4096u

static uint8_t
pattern_at(size_t i)
{
	return (uint8_t)(0xA5 ^ (i & 0xFF));
}

static int
pattern_differs(const uint8_t *buf, size_t nbytes)
{
	for (size_t i = 0; i < nbytes; i++) {
		if (buf[i] != pattern_at(i)) {
			return 1;
		}
	}

	return 0;
}

static int
open_gpu_and_import_bar(struct iommufd *iommufd, const char *gpu_cdev, uint32_t bar_index,
			uint64_t bar_size, struct vfio_cdev *dev_out, struct dmamem *bar_dmem_out,
			void **bar_va_out, size_t *bar_va_size_out)
{
	struct vfio_region_info region = {0};
	int dbuf_fd;
	int err;

	err = vfio_cdev_open(gpu_cdev, dev_out);
	if (err) {
		fprintf(stderr, "FAIL: vfio_cdev_open(gpu, '%s') err(%d)\n", gpu_cdev, err);
		return err;
	}

	err = iommufd_bind(iommufd, dev_out);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_bind(gpu) err(%d)\n", err);
		goto err_close;
	}

	err = iommufd_attach(iommufd, dev_out);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_attach(gpu) err(%d)\n", err);
		goto err_close;
	}

	dbuf_fd = vfio_device_bar_export_dmabuf(dev_out->fd, bar_index, 0, bar_size);
	if (dbuf_fd < 0) {
		fprintf(stderr, "FAIL: vfio_device_bar_export_dmabuf(region=%u) err(%d)\n",
			bar_index, dbuf_fd);
		err = dbuf_fd;
		goto err_detach;
	}

	err = dmamem_from_dmabuf(bar_dmem_out, iommufd, dbuf_fd, bar_size);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_dmabuf(gpu bar) err(%d)\n", err);
		close(dbuf_fd);
		goto err_detach;
	}

	/* Also mmap the BAR through the vfio fd so we can CPU-verify the DMA. */
	region.index = bar_index;
	err = vfio_device_get_region_info(dev_out->fd, &region);
	if (err < 0) {
		fprintf(stderr, "FAIL: vfio_device_get_region_info(gpu) errno(%d)\n", errno);
		err = -errno;
		goto err_dmem;
	}

	*bar_va_size_out = region.size;
	*bar_va_out = vfio_map_region(dev_out->fd, region.size, region.offset);
	if (*bar_va_out == MAP_FAILED) {
		fprintf(stderr, "FAIL: mmap gpu bar errno(%d): %s\n", errno, strerror(errno));
		*bar_va_out = NULL;
		err = -errno;
		goto err_dmem;
	}
	return 0;

err_dmem:
	dmamem_destroy(bar_dmem_out);
err_detach:
	iommufd_detach(dev_out);
err_close:
	vfio_cdev_close(dev_out);
	return err;
}

int
main(int argc, char *argv[])
{
	struct iommufd iommufd = {0};
	struct vfio_cdev gpu_dev = {0};
	struct dmamem gpu_bar_dmem = {0};
	struct dmamem admin_dmem = {0};
	struct dmamem_heap admin_heap = {0};
	struct upcie_device dev = {0};
	struct nvme_min ctrlr = {0};
	void *gpu_bar_va = NULL;
	size_t gpu_bar_va_size = 0;
	uint32_t gpu_bar_index;
	uint64_t gpu_bar_size;
	uint64_t identify_iova;
	int err;

	if (argc != 5) {
		fprintf(stderr,
			"usage: %s <nvme_cdev> <gpu_cdev> <gpu_bar_index> <gpu_bar_size>\n"
			"  e.g. %s /dev/vfio/devices/vfio0 /dev/vfio/devices/vfio1 0 0x400000000\n",
			argv[0], argv[0]);
		return 2;
	}
	gpu_bar_index = (uint32_t)strtoul(argv[3], NULL, 0);
	gpu_bar_size = (uint64_t)strtoull(argv[4], NULL, 0);

	err = iommufd_open(&iommufd);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_open err(%d)\n", err);
		return 1;
	}
	err = iommufd_ioas_alloc(&iommufd);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_ioas_alloc err(%d)\n", err);
		goto out_iommufd;
	}

	err = open_gpu_and_import_bar(&iommufd, argv[2], gpu_bar_index, gpu_bar_size, &gpu_dev,
				      &gpu_bar_dmem, &gpu_bar_va, &gpu_bar_va_size);
	if (err) {
		goto out_ioas;
	}
	printf("gpu BAR imported: base_iova=0x%" PRIx64 " size=0x%" PRIx64
	       ", cpu bar view=%p size=%zu\n",
	       gpu_bar_dmem.base_iova, (uint64_t)gpu_bar_dmem.size, gpu_bar_va, gpu_bar_va_size);

	/* The NVMe queues and the readback buffer are in a dmamem of a hugetlb memfd. */
	err = dmamem_from_memfd(&admin_dmem, &iommufd, 16ULL * 1024 * 1024, 2ULL * 1024 * 1024);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_memfd(admin) err(%d)\n", err);
		goto out_gpu;
	}
	err = dmamem_heap_init(&admin_heap, &admin_dmem, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_heap_init(admin) err(%d)\n", err);
		goto out_admin_dmem;
	}

	err = upcie_device_open_vfio_cdev(&dev, argv[1], &iommufd);
	if (err) {
		fprintf(stderr, "FAIL: upcie_device_open_vfio_cdev err(%d)\n", err);
		goto out_admin_heap;
	}
	err = nvme_min_open(&ctrlr, &dev, &admin_heap);
	if (err) {
		fprintf(stderr, "FAIL: nvme_min_open err(%d)\n", err);
		goto out_dev;
	}

	/* Prime the GPU-side target region so we can distinguish DMA'd bytes from
	 * whatever the last renderer left there. Writing to BAR VRAM through the
	 * vfio mmap is uncached and slow but fine for a small region. */
	memset((uint8_t *)gpu_bar_va + IDENTIFY_OFFSET, 0x00, 4096);

	identify_iova = gpu_bar_dmem.base_iova + IDENTIFY_OFFSET;

	printf("issue: IDENTIFY CONTROLLER, PRP1=0x%" PRIx64 " (gpu VRAM IOVA base 0x%" PRIx64
	       " + offset 0x%x)\n",
	       identify_iova, gpu_bar_dmem.base_iova, IDENTIFY_OFFSET);

	err = nvme_min_identify(&ctrlr, 0, 1, identify_iova);
	if (err) {
		fprintf(stderr, "FAIL: nvme_min_identify err(%d)\n", err);
		goto out_ctrlr;
	}

	/*
	 * The identify data in VRAM must equal the data of a second Identify of
	 * the same controller into host memory. When the BAR does not map VRAM
	 * directly, the bytes that the CPU reads through the BAR differ from the
	 * bytes that the controller wrote, and a comparison of a single byte can
	 * miss the difference.
	 */
	{
		uint8_t *view = (uint8_t *)gpu_bar_va + IDENTIFY_OFFSET;
		size_t host_off = 0;
		uint8_t *host;

		err = dmamem_heap_alloc_aligned(&admin_heap, 4096, 4096, &host_off);
		if (err) {
			fprintf(stderr, "FAIL: dmamem_heap_alloc_aligned(identify) err(%d)\n",
				err);
			goto out_ctrlr;
		}
		host = dmamem_heap_at_va(&admin_heap, host_off);
		err = nvme_min_identify(&ctrlr, 0, 1, dmamem_heap_at_iova(&admin_heap, host_off));
		if (err) {
			fprintf(stderr, "FAIL: nvme_min_identify(host) err(%d)\n", err);
			goto out_ctrlr;
		}
		printf("VRAM: SN='%.20s' host SN='%.20s'\n", (char *)view + 4,
		       (char *)host + 4);
		if (memcmp(view, host, 4096)) {
			fprintf(stderr,
				"FAIL: the identify data in VRAM differs from the host's\n");
			err = -EIO;
			goto out_ctrlr;
		}
		dmamem_heap_free(&admin_heap, host_off);
	}

	printf("OK: NVMe DMAed IDENTIFY response into GPU VRAM through iommufd IOAS\n");

	/*
	 * WRITE from VRAM through an IO queue pair: the controller must *read*
	 * GPU memory over PCIe (PRP1 in VRAM, data flowing device-inbound), the
	 * direction of a peer-to-peer read. Write a known pattern at a VRAM offset,
	 * WRITE it to LBA 0, then read LBA 0 back into host memory and compare it
	 * with the pattern. This overwrites LBA 0 on the DUT.
	 */
	{
		const uint32_t NSID = 1;
		const size_t WRITE_OFFSET = 0x4000;
		uint8_t *vram = (uint8_t *)gpu_bar_va + WRITE_OFFSET;
		uint64_t write_iova = gpu_bar_dmem.base_iova + WRITE_OFFSET;
		size_t verify_off = 0;
		uint8_t *verify_va;
		uint32_t lba_bytes = 0;
		uint16_t nblocks;

		err = nvme_min_lba_nbytes(&ctrlr, NSID, &lba_bytes);
		if (err) {
			fprintf(stderr, "FAIL: nvme_min_lba_nbytes err(%d)\n", err);
			goto out_ctrlr;
		}
		if (lba_bytes > WRITE_NBYTES || WRITE_NBYTES % lba_bytes) {
			fprintf(stderr,
				"FAIL: %u-byte write is not a whole number of %u-byte blocks\n",
				WRITE_NBYTES, lba_bytes);
			err = -ENOTSUP;
			goto out_ctrlr;
		}
		nblocks = WRITE_NBYTES / lba_bytes;

		err = dmamem_heap_alloc_aligned(&admin_heap, WRITE_NBYTES, 4096, &verify_off);
		if (err) {
			fprintf(stderr, "FAIL: dmamem_heap_alloc_aligned(verify buf) err(%d)\n",
				err);
			goto out_ctrlr;
		}
		verify_va = dmamem_heap_at_va(&admin_heap, verify_off);

		/* Prime the VRAM source with a recognizable pattern. */
		for (size_t i = 0; i < WRITE_NBYTES; i++) {
			vram[i] = pattern_at(i);
		}

		/* WRITE LBA 0 from VRAM: the controller reads GPU memory. */
		printf("issue: NVMe WRITE LBA 0..%u <- PRP1=0x%" PRIx64
		       " (VRAM IOVA base 0x%" PRIx64 " + offset 0x%zx)\n",
		       nblocks - 1U, write_iova, gpu_bar_dmem.base_iova, WRITE_OFFSET);
		err = nvme_min_rw(&ctrlr, NVME_MIN_OPC_WRITE, NSID, 0, nblocks, write_iova,
				  WRITE_NBYTES);
		if (err) {
			fprintf(stderr, "FAIL: WRITE from VRAM err(%d)\n", err);
			goto out_ctrlr;
		}

		/* Read LBA 0 back to host memory and confirm the pattern. */
		err = nvme_min_rw(&ctrlr, NVME_MIN_OPC_READ, NSID, 0, nblocks,
				  dmamem_heap_at_iova(&admin_heap, verify_off), WRITE_NBYTES);
		if (err) {
			fprintf(stderr, "FAIL: verify READ LBA 0 err(%d)\n", err);
		} else if (pattern_differs(verify_va, WRITE_NBYTES) == 0) {
			printf("OK: NVMe WRITE from VRAM round-tripped through LBA 0"
			       " (device read GPU memory over PCIe)\n");
		} else {
			fprintf(stderr, "FAIL: LBA 0 readback does not match the VRAM pattern\n");
			err = -EIO;
		}
	}

out_ctrlr:
	nvme_min_close(&ctrlr);
out_dev:
	upcie_device_close(&dev);
out_admin_heap:
	dmamem_heap_term(&admin_heap);
out_admin_dmem:
	dmamem_destroy(&admin_dmem);
out_gpu:
	if (gpu_bar_va) {
		munmap(gpu_bar_va, gpu_bar_va_size);
	}
	dmamem_destroy(&gpu_bar_dmem);
	iommufd_detach(&gpu_dev);
	vfio_cdev_close(&gpu_dev);
out_ioas:
	iommufd_destroy(&iommufd, iommufd.ioas_id);
out_iommufd:
	iommufd_close(&iommufd);
	return err ? 1 : 0;
}
