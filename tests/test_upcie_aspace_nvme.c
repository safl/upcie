// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * An NVMe controller opened through an address space
 * ===================================================
 *
 * The test opens an address space of the kind in its first argument, with
 * hugepage memory, opens the function at the BDF in its second argument with
 * upcie_aspace_device_open(), and
 * has the controller write its Identify Controller data, through nvme_min.h,
 * into the memory of the address space and into memory of
 * upcie_aspace_mem_alloc(). For iommufd and type1, the function is bound to
 * vfio-pci, and opening it in an address space without an IOMMU must return
 * -EINVAL; for none, the function is bound to uio_pci_generic, and opening it
 * in an address space with an IOMMU must return -EINVAL.
 * upcie_device_open_bdf() must open the function through the driver that it is
 * bound to; for type1, through the group of the address space, and with
 * -EINVAL without a group. upcie_device_info() and upcie_device_region_info()
 * must describe the device and BAR 0 as vfio-pci does, and upcie_device_reset()
 * must succeed, or return -EINVAL or -ENOSYS when the kernel has no reset
 * method for the device. Memory that upcie_aspace_mem_free() frees must not be
 * mapped in the IOMMU after the free. For iommufd and type1, a second address
 * space maps the memory of its open at iova_base, and the controller writes
 * its Identify Controller data there too. For iommufd, a controller
 * memory buffer in BAR 2 is exported as a dma-buf and mapped with
 * upcie_aspace_dmabuf_map(). The dmamem of a hugepage stores the hugepage's
 * file descriptor, for the memory of a type1 or none address space and for a
 * hugepage that dmamem_from_hostmem_iommufd() maps into the IOAS. With
 * 'udmabuf' and kind none, the test maps a udmabuf of a hugetlb memfd with
 * upcie_aspace_dmabuf_map(), which needs /dev/udmabuf and the dmabuf_import
 * module, and the controller writes its Identify Controller data into the
 * udmabuf.
 * upcie_aspace_dmabuf_map() of twice the size of the udmabuf must return
 * -EINVAL after the import succeeds, and leave the udmabuf open.
 * Through vfio-pci, upcie_device_irq_eventfd() returns an eventfd for the
 * request interrupt, and -ENOTSUP for VFIO_PCI_NUM_IRQS, and
 * upcie_device_irq_disable() returns 0, and -EINVAL when called again, since
 * vfio-pci then has no eventfd for the interrupt. When a child process unbinds
 * the open function from vfio-pci, vfio-pci must signal the eventfd within 10
 * seconds, and the unbind must complete once the test closes the function. The
 * function is unbound when the test exits.
 * upcie_device_present() must return 1 for the open function.
 *
 * Usage: test_upcie_aspace_nvme <iommufd|type1|none> <bdf> [udmabuf]
 *
 * The test exits with 77 for type1 without /dev/vfio/vfio. On success, it
 * prints "OK" and exits with 0.
 */
#include "nvme_min.h"
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>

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
check_einval_without_iommu(const char *bdf)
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
		fprintf(stderr, "FAIL: upcie_aspace_device_open() without an IOMMU err(%d)\n", err);
		return -EINVAL;
	}

	return 0;
}

static int
check_einval_with_iommu(const char *bdf)
{
	const uint8_t kinds[] = {UPCIE_ASPACE_KIND_IOMMUFD, UPCIE_ASPACE_KIND_TYPE1};
	struct upcie_aspace other;
	struct upcie_device dev;

	for (size_t i = 0; i < sizeof(kinds); ++i) {
		int err;

		// Set the kind directly; the guest has no IOMMU, so upcie_aspace_open() would fail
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
 * Return 0 when the IOMMU of the address space has nothing mapped at [iova, iova + nbytes), and
 * -EINVAL otherwise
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

	// dev->func has no size for a BAR that is not mapped, so read the size from vfio
	err = upcie_device_region_info(dev, &info, sizeof(info), &fd);
	if (err < 0) {
		fprintf(stderr, "FAIL: upcie_device_region_info(BAR 2) err(%d)\n", err);
		return err;
	}
	nbytes = info.size;
	if (!nbytes) {
		printf("# no controller memory buffer in BAR 2; upcie_aspace_dmabuf_map() skipped\n");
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
			"FAIL: the dma-buf is mapped with size(%zu) at IOVA 0x%" PRIx64
			", not at %p\n",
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
	if (err) {
		return err;
	}
	err = upcie_device_irq_disable(dev, VFIO_PCI_REQ_IRQ_INDEX);
	if (err != -EINVAL) {
		fprintf(stderr, "FAIL: a second upcie_device_irq_disable(REQ) returned %d\n", err);
		return -EINVAL;
	}

	efd = upcie_device_irq_eventfd(dev, VFIO_PCI_NUM_IRQS);
	if (efd != -ENOTSUP) {
		fprintf(stderr, "FAIL: upcie_device_irq_eventfd(VFIO_PCI_NUM_IRQS) returned %d\n",
			efd);
		if (efd >= 0) {
			close(efd);
		}
		return -EINVAL;
	}

	return 0;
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
			fprintf(stderr, "FAIL: the dmamem of the hugepage has fd(%d), not %d\n",
				dmem.fd, hp.fd);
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

/**
 * Map a udmabuf of a hugetlb memfd into the address space and have the controller write its
 * Identify Controller data into it, at the bus addresses of dmabuf_import
 */
static int
identify_in_udmabuf(struct upcie_aspace *aspace, struct nvme_min *ctrlr, size_t nbytes)
{
	struct dmamem_heap heap = {0};
	struct upcie_aspace_mem mem;
	struct dmamem src = {0};
	int fd = -1;
	int err;

	err = dmamem_from_memfd(&src, NULL, nbytes, nbytes);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_memfd() err(%d)\n", err);
		return err;
	}
	err = dmamem_export_udmabuf(&src, 0, nbytes, &fd);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_export_udmabuf() err(%d)\n", err);
		goto out;
	}
	err = upcie_aspace_dmabuf_map(aspace, &mem, fd, 2 * nbytes);
	if (err != -EINVAL) {
		fprintf(stderr, "FAIL: upcie_aspace_dmabuf_map() of twice the udmabuf err(%d)\n", err);
		if (!err) {
			upcie_aspace_mem_free(&mem);
		} else {
			close(fd);
		}
		err = -EINVAL;
		goto out;
	}
	if ((fcntl(fd, F_GETFD) < 0) || mem.import.pages) {
		fprintf(stderr, "FAIL: the failed upcie_aspace_dmabuf_map() closed the udmabuf or "
				"kept the pages of its import\n");
		err = -EINVAL;
		goto out;
	}
	err = upcie_aspace_dmabuf_map(aspace, &mem, fd, nbytes);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_dmabuf_map(udmabuf) err(%d)\n", err);
		close(fd);
		goto out;
	}
	if ((mem.dmem.translator != DMAMEM_XLATE_LUT) || (mem.dmem.cpu_va != mem.va)) {
		fprintf(stderr, "FAIL: the udmabuf has translator(%d) cpu_va(%p), not a LUT at %p\n",
			(int)mem.dmem.translator, mem.dmem.cpu_va, mem.va);
		err = -EINVAL;
	}
	if (!err) {
		err = dmamem_heap_init(&heap, &mem.dmem, 4096);
		if (err) {
			fprintf(stderr, "FAIL: dmamem_heap_init(udmabuf) err(%d)\n", err);
		}
	}
	if (!err) {
		err = identify(ctrlr, &heap, "a udmabuf of upcie_aspace_dmabuf_map()");
		dmamem_heap_term(&heap);
	}
	upcie_aspace_mem_free(&mem);
out:
	dmamem_destroy(&src);

	return err;
}

static int
run(struct upcie_aspace *aspace, struct upcie_device *dev, struct hostmem_config *config,
    int udmabuf)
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
	err = upcie_device_present(dev);
	if (err != 1) {
		fprintf(stderr, "FAIL: upcie_device_present() returned %d for the open function\n",
			err);
		return (err < 0) ? err : -EINVAL;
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
	if (!err && udmabuf) {
		err = identify_in_udmabuf(aspace, &ctrlr, (size_t)config->hugepgsz);
	}
	nvme_min_close(&ctrlr);
out_heap:
	dmamem_heap_term(&heap);

	return err;
}

/**
 * Fork a child that waits on a pipe before the parent opens the device, so that the child has no
 * descriptor or mapping of the device open; vfio-pci completes the unbind only when no process
 * has one open.
 * The child unbinds the function from vfio-pci once the parent has registered an eventfd for the
 * request interrupt; vfio-pci must signal the eventfd, and the unbind must complete once the
 * parent closes the function.
 */
static int
check_req_irq_on_unbind(uint8_t kind, const char *bdf, const struct hostmem_config *config)
{
	struct pollfd pfd = {.fd = -1, .events = POLLIN};
	struct upcie_aspace aspace;
	struct upcie_device dev;
	int err, status, go[2];
	pid_t child, waited = 0;
	char path[128];

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver/unbind", bdf);
	if (pipe(go)) {
		err = -errno;
		fprintf(stderr, "FAIL: pipe() err(%d)\n", err);
		return err;
	}
	child = fork();
	if (child < 0) {
		err = -errno;
		fprintf(stderr, "FAIL: fork() err(%d)\n", err);
		close(go[0]);
		close(go[1]);
		return err;
	}
	if (!child) {
		FILE *fp;
		char c;

		close(go[1]);
		if (read(go[0], &c, 1) != 1) {
			_exit(2);
		}
		fp = fopen(path, "w");
		_exit((fp && (fputs(bdf, fp) >= 0) && !fclose(fp)) ? 0 : 1);
	}
	close(go[0]);

	err = upcie_aspace_open(&aspace, &(struct upcie_aspace_opts){
						 .kind = kind,
						 .nbytes = (size_t)config->hugepgsz,
					 });
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_open(unbind) err(%d)\n", err);
		goto out_child;
	}
	err = upcie_aspace_device_open(&aspace, &dev, bdf);
	if (err) {
		fprintf(stderr, "FAIL: upcie_aspace_device_open(unbind) err(%d)\n", err);
		goto out_aspace;
	}
	pfd.fd = upcie_device_irq_eventfd(&dev, VFIO_PCI_REQ_IRQ_INDEX);
	if (pfd.fd < 0) {
		err = pfd.fd;
		fprintf(stderr, "FAIL: upcie_device_irq_eventfd(REQ, unbind) err(%d)\n", err);
		goto out_dev;
	}
	if (write(go[1], "u", 1) != 1) {
		err = -errno;
		fprintf(stderr, "FAIL: write() to the child err(%d)\n", err);
		goto out_efd;
	}
	err = poll(&pfd, 1, 10000);
	if ((err != 1) || !(pfd.revents & POLLIN)) {
		fprintf(stderr, "FAIL: the eventfd of the REQ interrupt is not signalled: poll() %d\n",
			err);
		err = -ETIMEDOUT;
	} else {
		err = 0;
	}
out_efd:
	close(pfd.fd);
out_dev:
	upcie_aspace_device_close(&aspace, &dev);
out_aspace:
	upcie_aspace_close(&aspace);
out_child:
	close(go[1]);

	for (int i = 0; (i < 100) && !(waited = waitpid(child, &status, WNOHANG)); ++i) {
		usleep(100 * 1000);
	}
	if (waited != child) {
		fprintf(stderr, "FAIL: the write of '%s' to %s did not return within 10 seconds\n",
			bdf, path);
		kill(child, SIGKILL);
		return err ? err : -ETIMEDOUT;
	}
	if (!err && (!WIFEXITED(status) || WEXITSTATUS(status))) {
		fprintf(stderr, "FAIL: the write of '%s' to %s failed\n", bdf, path);
		err = -EIO;
	}

	return err;
}

/**
 * Open an address space that maps the memory of its open at iova_base, and have the controller
 * write into it
 */
static int
check_iova_base(uint8_t kind, const char *bdf, const struct hostmem_config *config)
{
	// A multiple of each hugepage size, above the MSI range below 4 GiB, below a 39-bit aperture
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
	int udmabuf = (argc == 4) && !strcmp(argv[3], "udmabuf");
	uint8_t kind;
	int err;

	kind = ((argc == 3) || udmabuf) ? kind_of(argv[1]) : 0;
	if (!kind || (udmabuf && (kind != UPCIE_ASPACE_KIND_NONE))) {
		fprintf(stderr, "usage: %s <iommufd|type1|none> <bdf> [udmabuf]\n", argv[0]);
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

	err = (kind == UPCIE_ASPACE_KIND_NONE) ? check_einval_with_iommu(argv[2])
					       : check_einval_without_iommu(argv[2]);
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
	err = run(&aspace, &dev, &config, udmabuf);
	upcie_aspace_device_close(&aspace, &dev);
out_aspace:
	upcie_aspace_close(&aspace);
	if (!err && (kind != UPCIE_ASPACE_KIND_NONE)) {
		err = check_iova_base(kind, argv[2], &config);
	}
	if (!err && (kind != UPCIE_ASPACE_KIND_NONE)) {
		err = check_req_irq_on_unbind(kind, argv[2], &config);
	}
	if (err) {
		return 1;
	}

	printf("OK\n");
	return 0;
}
