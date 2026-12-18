// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * An NVMe controller opened through an address space
 * ===================================================
 *
 * Opens an address space of the kind given, with hugepage memory, opens the
 * function at the BDF given with upcie_aspace_device_open(), and has the
 * controller write its Identify Controller data into the address space's
 * memory through nvme_min.h, and into memory of upcie_aspace_mem_alloc(). For
 * iommufd and type1 the function is bound to vfio-pci, and an address space
 * without an IOMMU must refuse it with -EINVAL; for none it is bound to
 * uio_pci_generic, and an address space with an IOMMU must refuse it.
 * upcie_device_open_bdf() opens the function by the driver it is bound to, for
 * type1 through the address space's group and with -EINVAL without one. The
 * opened device must describe itself and BAR 0 as vfio-pci does, and reset
 * where the kernel can reset it. Memory that upcie_aspace_mem_free() releases
 * is no longer mapped in the IOMMU. For iommufd and type1, a second address
 * space maps the memory of its open at iova_base, where the controller writes
 * its Identify Controller data too. For iommufd, a controller
 * memory buffer in BAR 2 is exported as a dma-buf and mapped with
 * upcie_aspace_dmabuf_map(). Through vfio-pci, the request interrupt signals an
 * eventfd of upcie_device_irq_eventfd() until upcie_device_irq_disable(); the
 * signal itself, which an unbind sends while the device is open, is not
 * exercised. The dmamem of a hugepage holds the hugepage's file
 * descriptor: the memory of a type1 or none address space, and a hugepage that
 * dmamem_from_hostmem_iommufd() wraps.
 *
 * Usage: test_upcie_aspace_nvme <iommufd|type1|none> <bdf>
 *
 * Exits 77 for type1 without /dev/vfio/vfio. Prints "OK" and exits 0 on
 * success.
 */
#include "nvme_min.h"

#define NVME_MIN_CNS_CTRL 0x01

static uint8_t
kind_of(const char *name)
{
	if (!strcmp(name, "iommufd")) {
		return UPCIE_ASPACE_KIND_IOMMUFD;
	}
	if (!strcmp(name, "type1")) {
		return UPCIE_ASPACE_KIND_TYPE1;
	}
	if (!strcmp(name, "none")) {
		return UPCIE_ASPACE_KIND_NONE;
	}

	return 0;
}

static int
check_refused_without_iommu(const char *bdf)
{
	struct upcie_aspace other;
	struct upcie_device dev;
	int err;

	err = upcie_aspace_open(&other,
				&(struct upcie_aspace_opts){.kind = UPCIE_ASPACE_KIND_NONE});
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_open(none) err(%d)\n", err);
		return err;
	}
	err = upcie_aspace_device_open(&other, &dev, bdf);
	if (!err) {
		upcie_aspace_device_close(&other, &dev);
	}
	upcie_aspace_close(&other);
	if (err != -EINVAL) {
		fprintf(stderr, "FAIL: opened without an IOMMU; err(%d)\n", err);
		return -EINVAL;
	}

	return 0;
}

static int
check_refused_with_iommu(const char *bdf)
{
	const uint8_t kinds[] = {UPCIE_ASPACE_KIND_IOMMUFD, UPCIE_ASPACE_KIND_TYPE1};
	struct upcie_aspace other;
	struct upcie_device dev;

	for (size_t i = 0; i < sizeof(kinds); ++i) {
		int err;

		// Set by hand: the guest has no IOMMU to open one with
		memset(&other, 0, sizeof(other));
		other.iommufd.fd = -1;
		other.container.fd = -1;
		other.kind = kinds[i];
		err = upcie_aspace_device_open(&other, &dev, bdf);
		if (err != -EINVAL) {
			fprintf(stderr, "FAIL: a uio_pci_generic function in kind(%u); err(%d)\n",
				kinds[i], err);
			if (!err) {
				upcie_device_close(&dev);
			}
			return -EINVAL;
		}
	}

	return 0;
}

static int
check_open_bdf(struct upcie_aspace *aspace, const char *bdf)
{
	uint8_t want = UPCIE_BACKEND_UIO;
	struct iommufd *iommufd = NULL;
	struct upcie_device dev;
	int err;

	if (aspace->kind == UPCIE_ASPACE_KIND_IOMMUFD) {
		iommufd = &aspace->iommufd;
		want = UPCIE_BACKEND_VFIO_CDEV;
	}
	err = upcie_device_open_bdf(&dev, bdf, iommufd, NULL);
	if (err) {
		fprintf(stderr, "FAIL: upcie_device_open_bdf() err(%d)\n", err);
		return err;
	}
	if (dev.backend != want) {
		fprintf(stderr, "FAIL: upcie_device_open_bdf() backend(%u), not %u\n", dev.backend,
			want);
		err = -EINVAL;
	}
	upcie_device_close(&dev);

	return err;
}

static int
check_open_bdf_type1(struct upcie_aspace *aspace, const char *bdf)
{
	struct vfio_group *group;
	struct upcie_device dev;
	int id, err;

	err = upcie_device_open_bdf(&dev, bdf, NULL, NULL);
	upcie_device_close(&dev);
	if (err != -EINVAL) {
		fprintf(stderr, "FAIL: upcie_device_open_bdf() without a group err(%d)\n", err);
		return -EINVAL;
	}
	err = vfio_device_get_iommu_group_id(bdf, &id);
	if (!err) {
		err = upcie_aspace_group_get(aspace, id, &group);
	}
	if (err) {
		fprintf(stderr, "FAIL: the group of %s err(%d)\n", bdf, err);
		return err;
	}
	err = upcie_device_open_bdf(&dev, bdf, NULL, group);
	if (err) {
		fprintf(stderr, "FAIL: upcie_device_open_bdf() with a group err(%d)\n", err);
	} else if (dev.backend != UPCIE_BACKEND_VFIO_TYPE1) {
		fprintf(stderr, "FAIL: upcie_device_open_bdf() backend(%u), not %u\n", dev.backend,
			UPCIE_BACKEND_VFIO_TYPE1);
		err = -EINVAL;
	}
	upcie_device_close(&dev);
	upcie_aspace_group_put(aspace, id);

	return err;
}

static int
check_info_and_reset(struct upcie_device *dev)
{
	struct vfio_device_info info;
	int err;

	err = upcie_device_info(dev, &info);
	if (err) {
		fprintf(stderr, "FAIL: upcie_device_info() err(%d)\n", err);
		return err;
	}
	if (!(info.flags & VFIO_DEVICE_FLAGS_PCI) || (info.num_regions < VFIO_PCI_NUM_REGIONS)) {
		fprintf(stderr, "FAIL: flags(0x%x) num_regions(%u), not a PCI device\n",
			info.flags, info.num_regions);
		return -EINVAL;
	}

	err = upcie_device_reset(dev);
	if (err && (err != -EINVAL) && (err != -ENOSYS)) {
		fprintf(stderr, "FAIL: upcie_device_reset() err(%d)\n", err);
		return err;
	}

	return 0;
}

static int
check_bar0_info(struct upcie_device *dev)
{
	struct vfio_region_info info = {.index = VFIO_PCI_BAR0_REGION_INDEX};
	int fd, len;

	len = upcie_device_region_info(dev, &info, sizeof(info), &fd);
	if (len < (int)sizeof(info) || (fd < 0)) {
		fprintf(stderr, "FAIL: upcie_device_region_info(BAR 0) len(%d) fd(%d)\n", len, fd);
		return -EINVAL;
	}
	if ((info.size != dev->func.bars[0].size) || !(info.flags & VFIO_REGION_INFO_FLAG_MMAP)) {
		fprintf(stderr, "FAIL: BAR 0 of size(%llu) flags(0x%x), the function's is %llu\n",
			(unsigned long long)info.size, info.flags,
			(unsigned long long)dev->func.bars[0].size);
		return -EINVAL;
	}

	return 0;
}

/**
 * Whether the IOMMU of the address space has nothing mapped at [iova, iova + nbytes)
 */
static int
check_unmapped(struct upcie_aspace *aspace, uint64_t iova, uint64_t nbytes, const char *what)
{
	struct vfio_iommu_type1_dma_unmap unmap = {
		.argsz = sizeof(unmap),
		.iova = iova,
		.size = nbytes,
	};
	int err;

	switch (aspace->kind) {
	case UPCIE_ASPACE_KIND_IOMMUFD:
		err = iommufd_ioas_unmap(&aspace->iommufd, iova, nbytes);
		if (err != -ENOENT) {
			fprintf(stderr, "FAIL: %s is mapped after the free; unmap err(%d)\n", what,
				err);
			return -EINVAL;
		}
		return 0;

	case UPCIE_ASPACE_KIND_TYPE1:
		if (vfio_iommu_unmap_dma(&aspace->container, &unmap) || unmap.size) {
			fprintf(stderr, "FAIL: %s is mapped after the free; unmapped %llu bytes\n",
				what, (unsigned long long)unmap.size);
			return -EINVAL;
		}
		return 0;

	default:
		return 0;
	}
}

static int
check_cmb_dmabuf_map(struct upcie_aspace *aspace, struct upcie_device *dev)
{
	struct vfio_region_info info = {.index = VFIO_PCI_BAR2_REGION_INDEX};
	struct upcie_aspace_mem cmb;
	uint64_t nbytes;
	uint64_t iova;
	int fd, err;

	// The size of a BAR that is not mapped is known to vfio, not to dev->func
	err = upcie_device_region_info(dev, &info, sizeof(info), &fd);
	if (err < 0) {
		fprintf(stderr, "FAIL: upcie_device_region_info(BAR 2) err(%d)\n", err);
		return err;
	}
	nbytes = info.size;
	if (!nbytes) {
		printf("# no controller memory buffer in BAR 2; upcie_aspace_dmabuf_map() not "
		       "run\n");
		return 0;
	}
	fd = upcie_device_region_export(dev, VFIO_PCI_BAR2_REGION_INDEX, 0, nbytes);
	if (fd < 0) {
		fprintf(stderr, "FAIL: upcie_device_region_export(BAR 2) err(%d)\n", fd);
		return fd;
	}
	err = upcie_aspace_dmabuf_map(aspace, &cmb, fd, (size_t)nbytes);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_dmabuf_map() err(%d)\n", err);
		close(fd);
		return err;
	}
	if ((cmb.dmem.size != nbytes) || (cmb.dmem.base_iova != (uint64_t)(uintptr_t)cmb.va)) {
		fprintf(stderr,
			"FAIL: the dma-buf maps size(%zu) at IOVA 0x%" PRIx64 ", not at %p\n",
			cmb.dmem.size, cmb.dmem.base_iova, cmb.va);
		err = -EINVAL;
	}
	iova = cmb.dmem.base_iova;
	upcie_aspace_mem_free(&cmb);
	if (!err) {
		err = check_unmapped(aspace, iova, nbytes, "the dma-buf");
	}

	return err;
}

static int
check_req_irq_eventfd(struct upcie_device *dev)
{
	int efd, err;

	efd = upcie_device_irq_eventfd(dev, VFIO_PCI_REQ_IRQ_INDEX);
	if (efd < 0) {
		fprintf(stderr, "FAIL: upcie_device_irq_eventfd(REQ) err(%d)\n", efd);
		return efd;
	}
	err = upcie_device_irq_disable(dev, VFIO_PCI_REQ_IRQ_INDEX);
	if (err) {
		fprintf(stderr, "FAIL: upcie_device_irq_disable(REQ) err(%d)\n", err);
	} else if (!(fcntl(efd, F_GETFD) & FD_CLOEXEC)) {
		fprintf(stderr,
			"FAIL: the eventfd of the REQ interrupt is open without FD_CLOEXEC\n");
		err = -EINVAL;
	}
	close(efd);

	return err;
}

static int
check_hostmem_iommufd(struct upcie_aspace *aspace, struct hostmem_config *config)
{
	struct hostmem_hugepage hp;
	struct dmamem dmem;
	int err;

	err = hostmem_hugepage_alloc((size_t)config->hugepgsz, &hp, config);
	if (err) {
		fprintf(stderr, "FAIL: hostmem_hugepage_alloc() err(%d)\n", err);
		return err;
	}
	err = dmamem_from_hostmem_iommufd(&dmem, &aspace->iommufd, &hp);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_hostmem_iommufd() err(%d)\n", err);
	} else {
		if (dmem.fd != hp.fd) {
			fprintf(stderr, "FAIL: the wrapped hugepage's fd(%d), not %d\n", dmem.fd,
				hp.fd);
			err = -EINVAL;
		}
		dmamem_destroy(&dmem);
	}
	hostmem_hugepage_free(&hp);

	return err;
}

static int
identify(struct nvme_min *ctrlr, struct dmamem_heap *heap, const char *what)
{
	size_t offset = 0;
	uint8_t *buf;
	int err;

	err = dmamem_heap_alloc_aligned(heap, 4096, 4096, &offset);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_heap_alloc_aligned(%s) err(%d)\n", what, err);
		return err;
	}
	buf = dmamem_heap_at_va(heap, offset);
	memset(buf, 0, 4096);
	err = nvme_min_identify(ctrlr, 0, NVME_MIN_CNS_CTRL, dmamem_heap_at_iova(heap, offset));
	if (err) {
		fprintf(stderr, "FAIL: nvme_min_identify(%s) err(%d)\n", what, err);
	} else if (!buf[0] && !buf[1]) {
		fprintf(stderr, "FAIL: the Identify data in %s has no PCI Vendor ID\n", what);
		err = -EIO;
	}
	dmamem_heap_free(heap, offset);

	return err;
}

static int
identify_in_more_memory(struct upcie_aspace *aspace, struct nvme_min *ctrlr, size_t nbytes)
{
	struct dmamem_heap heap = {0};
	struct upcie_aspace_mem more;
	uint64_t iova;
	int err;

	err = upcie_aspace_mem_alloc(aspace, &more, nbytes);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_mem_alloc() err(%d)\n", err);
		return err;
	}
	err = dmamem_heap_init(&heap, &more.dmem, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_heap_init(more) err(%d)\n", err);
	} else {
		err = identify(ctrlr, &heap, "memory of upcie_aspace_mem_alloc()");
		dmamem_heap_term(&heap);
	}
	iova = more.dmem.base_iova;
	upcie_aspace_mem_free(&more);
	if (!err) {
		err = check_unmapped(aspace, iova, nbytes, "memory of upcie_aspace_mem_alloc()");
	}

	return err;
}

static int
run(struct upcie_aspace *aspace, struct upcie_device *dev, struct hostmem_config *config)
{
	struct dmamem_heap heap = {0};
	struct nvme_min ctrlr = {0};
	int err;

	if ((aspace->kind != UPCIE_ASPACE_KIND_IOMMUFD) &&
	    (aspace->mem.dmem.fd != aspace->mem.hp.fd)) {
		fprintf(stderr, "FAIL: the memory's fd(%d), not the hugepage's %d\n",
			aspace->mem.dmem.fd, aspace->mem.hp.fd);
		return -EINVAL;
	}
	if (aspace->kind == UPCIE_ASPACE_KIND_IOMMUFD) {
		err = check_hostmem_iommufd(aspace, config);
		if (err) {
			return err;
		}
	}
	if (!(fcntl(dev->config_fd, F_GETFD) & FD_CLOEXEC)) {
		fprintf(stderr, "FAIL: the configuration space is open without FD_CLOEXEC\n");
		return -EINVAL;
	}
	err = check_info_and_reset(dev);
	if (err) {
		return err;
	}
	if (aspace->kind != UPCIE_ASPACE_KIND_NONE) {
		err = check_req_irq_eventfd(dev);
		if (err) {
			return err;
		}
	}

	err = dmamem_heap_init(&heap, &aspace->mem.dmem, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_heap_init() err(%d)\n", err);
		return err;
	}
	err = nvme_min_open(&ctrlr, dev, &heap);
	if (err) {
		fprintf(stderr, "FAIL: nvme_min_open() err(%d)\n", err);
		goto out_heap;
	}
	err = check_bar0_info(dev);
	if (!err) {
		err = identify(&ctrlr, &heap, "the memory of the open");
	}
	if (!err) {
		err = identify_in_more_memory(aspace, &ctrlr, (size_t)config->hugepgsz);
	}
	if (!err && (aspace->kind == UPCIE_ASPACE_KIND_IOMMUFD)) {
		err = check_cmb_dmabuf_map(aspace, dev);
	}
	nvme_min_close(&ctrlr);
out_heap:
	dmamem_heap_term(&heap);

	return err;
}

/**
 * Open an address space that maps the memory of its open at iova_base, and have the controller
 * write into it
 */
static int
check_iova_base(uint8_t kind, const char *bdf, const struct hostmem_config *config)
{
	// Aligned to any hugepage size, above the 4 GiB of the MSI range, below a 39-bit aperture
	const uint64_t iova_base = 16ULL << 30;
	struct dmamem_heap heap = {0};
	struct nvme_min ctrlr = {0};
	struct upcie_aspace aspace;
	struct upcie_device dev;
	int err;

	err = upcie_aspace_open(&aspace, &(struct upcie_aspace_opts){
						 .kind = kind,
						 .nbytes = (size_t)config->hugepgsz,
						 .iova_where = UPCIE_ASPACE_IOVA_BASE,
						 .iova_base = iova_base,
					 });
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_open(iova_base) err(%d)\n", err);
		return err;
	}
	err = upcie_aspace_device_open(&aspace, &dev, bdf);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_device_open(iova_base) err(%d)\n", err);
		goto out_aspace;
	}
	if ((aspace.mem.dmem.base_iova != iova_base) || upcie_aspace_mem_at_va(&aspace)) {
		fprintf(stderr,
			"FAIL: the memory of the open at IOVA 0x%" PRIx64 ", not 0x%" PRIx64 "\n",
			aspace.mem.dmem.base_iova, iova_base);
		err = -EINVAL;
		goto out_dev;
	}
	err = dmamem_heap_init(&heap, &aspace.mem.dmem, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_heap_init(iova_base) err(%d)\n", err);
		goto out_dev;
	}
	err = nvme_min_open(&ctrlr, &dev, &heap);
	if (err) {
		fprintf(stderr, "FAIL: nvme_min_open(iova_base) err(%d)\n", err);
	} else {
		err = identify(&ctrlr, &heap, "memory at iova_base");
		nvme_min_close(&ctrlr);
	}
	dmamem_heap_term(&heap);
out_dev:
	upcie_aspace_device_close(&aspace, &dev);
out_aspace:
	upcie_aspace_close(&aspace);

	return err;
}

int
main(int argc, char *argv[])
{
	struct hostmem_config config;
	struct upcie_aspace aspace;
	struct upcie_device dev;
	uint8_t kind;
	int err;

	kind = (argc == 3) ? kind_of(argv[1]) : 0;
	if (!kind) {
		fprintf(stderr, "usage: %s <iommufd|type1|none> <bdf>\n", argv[0]);
		return 2;
	}
	if ((kind == UPCIE_ASPACE_KIND_TYPE1) && access("/dev/vfio/vfio", R_OK | W_OK)) {
		printf("SKIP: no type1 container: /dev/vfio/vfio: %s\n", strerror(errno));
		return 77;
	}
	err = hostmem_config_init(&config);
	if (err) {
		fprintf(stderr, "FAIL: hostmem_config_init() err(%d)\n", err);
		return 1;
	}

	err = (kind == UPCIE_ASPACE_KIND_NONE) ? check_refused_with_iommu(argv[2])
					       : check_refused_without_iommu(argv[2]);
	if (err) {
		return 1;
	}

	err = upcie_aspace_open(
		&aspace,
		&(struct upcie_aspace_opts){.kind = kind, .nbytes = 4 * (size_t)config.hugepgsz});
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_open(%s) err(%d)\n", argv[1], err);
		return 1;
	}
	err = (kind == UPCIE_ASPACE_KIND_TYPE1) ? check_open_bdf_type1(&aspace, argv[2])
						: check_open_bdf(&aspace, argv[2]);
	if (err) {
		goto out_aspace;
	}
	err = upcie_aspace_device_open(&aspace, &dev, argv[2]);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_device_open(%s) err(%d)\n", argv[2], err);
		goto out_aspace;
	}
	err = run(&aspace, &dev, &config);
	upcie_aspace_device_close(&aspace, &dev);
out_aspace:
	upcie_aspace_close(&aspace);
	if (!err && (kind != UPCIE_ASPACE_KIND_NONE)) {
		err = check_iova_base(kind, argv[2], &config);
	}
	if (err) {
		return 1;
	}

	printf("OK\n");
	return 0;
}
