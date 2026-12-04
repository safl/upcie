// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Serve an NVMe controller with the server base, with and without an IOMMU
 * =========================================================================
 *
 * A server opens a controller, under uio_pci_generic or under vfio-pci with
 * an iommufd, and serves it with the server base of upcie_server.h. Its
 * domain, "upcie-test-nvme 1", submits an admin command a client sends on the
 * controller's admin queue and returns the completion, and stops the server
 * on an empty message. The client is a separate process, so it reaches the
 * controller only through what it is handed. It has the controller write an
 * identify into each kind of memory the address space gives it, and checks
 * that the data arrived there:
 *
 * - memory from the server's heap, at the address the heap's description
 *   gives, which without an IOMMU is a physical address;
 * - a memfd of its own passed in UPCIE_IPC_OP_DMA_MAP, behind an IOMMU, where
 *   without one the server refuses it;
 * - memory of its own that it maps through the iommufd passed in
 *   UPCIE_IPC_OP_ATTACH and reports with UPCIE_IPC_OP_MAP_REPORT.
 *
 * It also maps BAR0 from the descriptor of UPCIE_IPC_OP_DEVICE_GET_REGION_INFO
 * and reads the version register, and checks that the status lists what a
 * second client held and drops it when that client goes.
 *
 * Usage:
 *   test_upcie_server_nvme server <bdf> <socket> [vfio]
 *   test_upcie_server_nvme client <socket>
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#include <linux/limits.h>

#define HEAP_NBYTES (64ULL * 1024 * 1024)
#define HUGEPGSZ (2ULL * 1024 * 1024)
#define OWN_NBYTES (2ULL * 1024 * 1024)
#define PAYLOAD_NBYTES 4096
#define DOMAIN_NAME "upcie-test-nvme 1"

static int
resolve_vfio_cdev(const char *bdf, char *cdev_path, size_t cdev_path_len)
{
	char sysfs_path[PATH_MAX] = {0};
	struct dirent *ent;
	int found = 0;
	DIR *dir;

	snprintf(sysfs_path, sizeof(sysfs_path), "/sys/bus/pci/devices/%s/vfio-dev", bdf);
	dir = opendir(sysfs_path);
	if (!dir) {
		return -errno;
	}
	while ((ent = readdir(dir))) {
		if (strncmp(ent->d_name, "vfio", 4) != 0) {
			continue;
		}
		snprintf(cdev_path, cdev_path_len, "/dev/vfio/devices/%s", ent->d_name);
		found = 1;
		break;
	}
	closedir(dir);

	return found ? 0 : -ENOENT;
}

/**
 * What the server holds: the heap, the controller and the heap's description
 */
struct runtime {
	int vfio;
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct iommufd iommufd;
	struct dmamem dmem;
	struct dmamem_heap heap;
	struct nvme_controller ctrlr;
	union {
		struct nvme_dmamem_uio_ctx uio;
		struct nvme_dmamem_vfio_ctx vfio;
	} attach;
	size_t desc_off;
	int hp_alive, iommufd_alive, ioas_alive, dmem_alive, heap_alive, ctrlr_alive, desc_alive;
	int quit;
};

static void
runtime_term(struct runtime *rt)
{
	if (rt->desc_alive) {
		dmamem_heap_free(&rt->heap, rt->desc_off);
	}
	if (rt->ctrlr_alive) {
		if (rt->vfio) {
			nvme_controller_close_dmamem_vfio(&rt->ctrlr, &rt->attach.vfio, &rt->heap);
		} else {
			nvme_controller_close_dmamem_uio(&rt->ctrlr, &rt->attach.uio, &rt->heap);
		}
	}
	if (rt->heap_alive) {
		dmamem_heap_term(&rt->heap);
	}
	if (rt->dmem_alive) {
		dmamem_destroy(&rt->dmem);
	}
	if (rt->hp_alive) {
		hostmem_hugepage_free(&rt->hp);
	}
	if (rt->ioas_alive) {
		iommufd_destroy(&rt->iommufd, rt->iommufd.ioas_id);
	}
	if (rt->iommufd_alive) {
		iommufd_close(&rt->iommufd);
	}
}

/**
 * Open the controller, and leave a description of the heap in the heap
 *
 * Behind an IOMMU the heap is a memfd in an IOAS at an IOVA equal to its
 * address. Without one it is hugepages, described by a table of physical
 * addresses.
 */
static int
runtime_init(struct runtime *rt, const char *bdf, int vfio)
{
	struct hostmem_shared_desc *desc;
	int err;

	rt->vfio = vfio;

	if (vfio) {
		char cdev[PATH_MAX] = {0};

		err = resolve_vfio_cdev(bdf, cdev, sizeof(cdev));
		if (err) {
			printf("# FAILED: resolve_vfio_cdev(%s); err(%d)\n", bdf, err);
			return err;
		}
		if (iommufd_open(&rt->iommufd)) {
			printf("# FAILED: iommufd_open(); errno(%d)\n", errno);
			return -errno;
		}
		rt->iommufd_alive = 1;
		if (iommufd_ioas_alloc(&rt->iommufd)) {
			printf("# FAILED: iommufd_ioas_alloc(); errno(%d)\n", errno);
			return -errno;
		}
		rt->ioas_alive = 1;

		err = dmamem_from_memfd_at_va(&rt->dmem, &rt->iommufd, HEAP_NBYTES, HUGEPGSZ);
		if (err) {
			printf("# FAILED: dmamem_from_memfd_at_va(); err(%d)\n", err);
			return err;
		}
		rt->dmem_alive = 1;
		err = dmamem_heap_init(&rt->heap, &rt->dmem, 4096);
		if (err) {
			printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
			return err;
		}
		rt->heap_alive = 1;

		nvme_dmamem_vfio_ctx_init(&rt->attach.vfio);
		err = nvme_controller_open_dmamem_vfio(&rt->ctrlr, &rt->attach.vfio, &rt->iommufd,
						       &rt->heap, cdev);
		if (err) {
			printf("# FAILED: nvme_controller_open_dmamem_vfio(%s); err(%d)\n", cdev,
			       err);
			return err;
		}
		rt->ctrlr_alive = 1;
		snprintf(rt->ctrlr.func.bdf, sizeof(rt->ctrlr.func.bdf), "%.12s", bdf);
	} else {
		if (hostmem_config_init(&rt->config) ||
		    hostmem_hugepage_alloc(HEAP_NBYTES, &rt->hp, &rt->config)) {
			printf("# FAILED: hostmem_hugepage_alloc(); are hugepages reserved?\n");
			return -ENOMEM;
		}
		rt->hp_alive = 1;

		err = dmamem_from_hostmem_registry(&rt->dmem, &rt->hp, 0);
		if (err) {
			printf("# FAILED: dmamem_from_hostmem_registry(); err(%d)\n", err);
			return err;
		}
		rt->dmem_alive = 1;
		rt->dmem.fd = rt->hp.fd;
		err = dmamem_heap_init(&rt->heap, &rt->dmem, 4096);
		if (err) {
			printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
			return err;
		}
		rt->heap_alive = 1;

		nvme_dmamem_uio_ctx_init(&rt->attach.uio);
		err = nvme_controller_open_dmamem_uio(&rt->ctrlr, &rt->attach.uio, &rt->heap, bdf);
		if (err) {
			printf("# FAILED: nvme_controller_open_dmamem_uio(%s); err(%d)\n", bdf,
			       err);
			return err;
		}
		rt->ctrlr_alive = 1;
	}

	err = dmamem_heap_alloc(&rt->heap,
				vfio ? sizeof(*desc) : hostmem_shared_desc_nbytes(rt->hp.nphys),
				&rt->desc_off);
	if (err) {
		printf("# FAILED: dmamem_heap_alloc(desc); err(%d)\n", err);
		return err;
	}
	rt->desc_alive = 1;

	desc = dmamem_heap_at_va(&rt->heap, rt->desc_off);
	err = vfio ? hostmem_shared_desc_fill_arithmetic(desc, rt->dmem.size, rt->dmem.base_iova)
		   : hostmem_shared_desc_fill(desc, &rt->hp);
	if (err) {
		printf("# FAILED: filling the heap's description; err(%d)\n", err);
		return err;
	}

	return 0;
}

/**
 * Submit the admin command in the message, and reply with its completion;
 * stop the server on a message with no command
 */
static int
domain_handle(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn), struct upcie_ipc_hdr *msg,
	      size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds), uint32_t UPCIE_UNUSED(nfds),
	      int *UPCIE_UNUSED(reply_fds), uint32_t *UPCIE_UNUSED(reply_nfds))
{
	struct runtime *rt = arg;
	struct nvme_completion cpl = {0};
	struct nvme_command cmd;
	int err;

	if (msg->nbytes == sizeof(*msg)) {
		rt->quit = 1;
		return sizeof(*msg);
	}
	if (msg->nbytes != sizeof(*msg) + sizeof(cmd)) {
		return -EINVAL;
	}

	memcpy(&cmd, (uint8_t *)msg + sizeof(*msg), sizeof(cmd));
	err = nvme_qpair_submit_sync(&rt->ctrlr.aq, &cmd, rt->ctrlr.base.admin_timeout_ms, &cpl);
	printf("server: admin opc(0x%x) err(%d) status(0x%x)\n", cmd.opc, err, cpl.status);
	if (err) {
		return err;
	}
	memcpy((uint8_t *)msg + sizeof(*msg), &cpl, sizeof(cpl));

	return sizeof(*msg) + sizeof(cpl);
}

/**
 * BAR0: under vfio as vfio reports it, through the device's descriptor; under
 * uio through the sysfs resource file, which holds BAR0 alone
 */
static int
domain_region_info(void *arg, uint32_t UPCIE_UNUSED(dev_index), struct vfio_region_info *info,
		   size_t info_nbytes, int *fd)
{
	struct runtime *rt = arg;

	if (info->index != VFIO_PCI_BAR0_REGION_INDEX) {
		return -EINVAL;
	}
	*fd = rt->ctrlr.func.bars[0].fd;

	if (rt->vfio) {
		info->argsz = (uint32_t)info_nbytes;
		if (ioctl(*fd, VFIO_DEVICE_GET_REGION_INFO, info)) {
			*fd = -1;
			return -errno;
		}
		return (info->argsz > info_nbytes) ? (int)sizeof(*info) : (int)info->argsz;
	}

	memset(info, 0, sizeof(*info));
	info->argsz = sizeof(*info);
	info->index = VFIO_PCI_BAR0_REGION_INDEX;
	info->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
		      VFIO_REGION_INFO_FLAG_MMAP;
	info->size = rt->ctrlr.func.bars[0].size;

	return sizeof(*info);
}

static int
server(const char *bdf, const char *path, int vfio)
{
	static struct upcie_server srv;
	static struct runtime rt;
	struct upcie_server_dev *dev;
	int err;

	err = runtime_init(&rt, bdf, vfio);
	if (err) {
		runtime_term(&rt);
		return err;
	}

	if (upcie_server_init(&srv)) {
		printf("# FAILED: upcie_server_init()\n");
		runtime_term(&rt);
		return -EIO;
	}
	dev = &srv.devs[0];
	snprintf(dev->status.bdf, sizeof(dev->status.bdf), "%s", bdf);
	dev->status.vendor_id = rt.ctrlr.func.ident.vendor_id;
	dev->status.device_id = rt.ctrlr.func.ident.device_id;
	dev->status.iommu_group = -1;
	dev->status.backend = vfio ? UPCIE_IPC_BACKEND_VFIO_CDEV : UPCIE_IPC_BACKEND_UIO;
	dev->status.bars[0].nbytes = rt.ctrlr.func.bars[0].size;
	dev->status.bars[0].mapped = 1;
	dev->info.argsz = sizeof(dev->info);
	if (vfio) {
		if (ioctl(rt.ctrlr.func.bars[0].fd, VFIO_DEVICE_GET_INFO, &dev->info)) {
			printf("# FAILED: VFIO_DEVICE_GET_INFO; errno(%d)\n", errno);
			runtime_term(&rt);
			return -errno;
		}
	} else {
		dev->info.flags = VFIO_DEVICE_FLAGS_PCI;
		dev->info.num_regions = VFIO_PCI_NUM_REGIONS;
	}
	srv.ndevs = 1;

	srv.heap = &rt.heap;
	srv.heap_desc_offset = rt.desc_off;
	if (vfio) {
		upcie_server_use_iommufd(&srv, &rt.iommufd, UPCIE_IPC_IOVA_POLICY_VA, 1);
	}
	srv.domain = (struct upcie_server_domain){
		.name = DOMAIN_NAME,
		.arg = &rt,
		.handle = domain_handle,
		.region_info = domain_region_info,
	};

	err = upcie_server_listen(&srv, path);
	if (err) {
		printf("# FAILED: upcie_server_listen(%s); err(%d)\n", path, err);
		runtime_term(&rt);
		return err;
	}
	printf("server: serving %s (%s)\n", bdf, vfio ? "vfio" : "uio");
	fflush(stdout);

	while (!rt.quit) {
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 1];
		int n = upcie_server_pollfds(&srv, pfds, UPCIE_SERVER_CONNS_MAX + 1);

		if (poll(pfds, n, -1) < 0) {
			err = -errno;
			break;
		}
		for (int i = 0; i < n; ++i) {
			if (pfds[i].revents) {
				upcie_server_step(&srv, pfds[i].fd, pfds[i].revents);
			}
		}
	}

	upcie_server_term(&srv);
	runtime_term(&rt);
	printf("server: done; err(%d)\n", err);

	return err;
}

/**
 * Have the server identify the controller into the address addr, and check
 * that the data arrived at va
 */
static int
client_identify(struct upcie_ipc_conn *conn, uint64_t addr, void *va, const char *what)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + sizeof(struct nvme_command)] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct nvme_command *cmd = (void *)(buf + sizeof(*msg));
	struct nvme_completion cpl;
	uint16_t vid = 0;
	int err;

	memset(va, 0, PAYLOAD_NBYTES);
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	cmd->opc = 0x6;
	cmd->cdw10 = 0x1;
	cmd->prp1 = addr;

	err = upcie_ipc_conn_request(conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
	if (err || (msg->nbytes != sizeof(*msg) + sizeof(cpl))) {
		printf("# FAILED: identify into %s; err(%d) nbytes(%u)\n", what, err, msg->nbytes);
		return err ? err : -EPROTO;
	}
	memcpy(&cpl, buf + sizeof(*msg), sizeof(cpl));
	if (cpl.status & 0xFFFE) {
		printf("# FAILED: identify into %s; status(0x%x)\n", what, cpl.status);
		return -EIO;
	}
	memcpy(&vid, va, sizeof(vid));
	if (!vid) {
		printf("# FAILED: identify into %s completed, but nothing landed there\n", what);
		return -EIO;
	}
	printf("# LGTM: identify landed in %s at 0x%" PRIx64 "; vid(0x%04x)\n", what, addr, vid);

	return 0;
}

static int
client_quit(const char *path)
{
	struct upcie_ipc_hdr msg = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(msg)};
	struct upcie_ipc_conn conn;
	int err;

	err = upcie_ipc_conn_open(&conn, path);
	if (!err) {
		err = upcie_ipc_conn_request(&conn, &msg, sizeof(msg), NULL, 0, NULL, NULL);
		upcie_ipc_conn_close(&conn);
	}

	return err;
}

/**
 * Map BAR0 from the region's descriptor and read the version register
 */
static int
client_bar0(struct upcie_ipc_conn *conn)
{
	uint8_t buf[256] = {0};
	struct vfio_region_info *info = (void *)buf;
	volatile uint32_t *regs;
	uint32_t vs;
	void *bar;
	int err, fd;

	err = upcie_ipc_conn_region_info(conn, 0, VFIO_PCI_BAR0_REGION_INDEX, info, sizeof(buf),
					 &fd);
	if (err || (fd < 0) || !(info->flags & VFIO_REGION_INFO_FLAG_MMAP)) {
		printf("# FAILED: region info of BAR0; err(%d) fd(%d) flags(0x%x)\n", err, fd,
		       info->flags);
		return err ? err : -EIO;
	}
	bar = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)info->offset);
	if (bar == MAP_FAILED) {
		err = -errno;
		printf("# FAILED: mmap() of BAR0 at offset 0x%llx; err(%d)\n",
		       (unsigned long long)info->offset, err);
		close(fd);
		return err;
	}
	regs = bar;
	vs = regs[0x08 / 4];
	munmap(bar, 4096);
	close(fd);
	if (!vs) {
		printf("# FAILED: the version register read 0 through the passed BAR0\n");
		return -EIO;
	}
	printf("# LGTM: BAR0 from its descriptor; vs(0x%08x)\n", vs);

	return 0;
}

/**
 * Wait until the server lists nclients clients, since it sees a disconnect
 * only when it next polls
 */
static struct upcie_ipc_status *
client_status(struct upcie_ipc_conn *conn, uint8_t *buf, size_t nbytes, uint16_t nclients)
{
	for (int i = 0; i < 1000; ++i) {
		struct upcie_ipc_status *status = NULL;
		size_t status_nbytes = 0;
		int err;

		err = upcie_ipc_conn_status(conn, buf, nbytes, &status, &status_nbytes);
		if (err) {
			printf("# FAILED: upcie_ipc_conn_status(); err(%d)\n", err);
			return NULL;
		}
		if (status->nclients == nclients) {
			return status;
		}
		usleep(1000);
	}

	printf("# FAILED: the server did not come to %u clients\n", nclients);
	return NULL;
}

/**
 * A second client allocates, maps and goes; the status lists what it held,
 * and then nothing of it
 */
static int
client_release(struct upcie_ipc_conn *conn, const char *path, int iommu)
{
	static uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn other;
	struct upcie_ipc_attach attach;
	uint32_t other_id = 0;
	uint64_t offset;
	int err, heap_fd, aspace_fd, memfd = -1, held = 0;

	err = upcie_ipc_conn_open(&other, path);
	if (!err) {
		err = upcie_ipc_conn_attach(&other, 0, &attach, &heap_fd, &aspace_fd);
	}
	if (err) {
		printf("# FAILED: a second client; err(%d)\n", err);
		return err;
	}
	close(heap_fd);
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
	err = upcie_ipc_conn_heap_alloc(&other, PAYLOAD_NBYTES, 0, &offset, NULL);
	if (!err && iommu) {
		struct upcie_ipc_dma_map map = {.flags = UPCIE_IPC_DMA_MAP_FLAG_READ |
							 UPCIE_IPC_DMA_MAP_FLAG_WRITE,
						.address = 0x7e0000000000ULL,
						.size = OWN_NBYTES,
						.page_size = 4096};

		memfd = memfd_create("upcie-test-other", MFD_CLOEXEC);
		err = ((memfd < 0) || ftruncate(memfd, OWN_NBYTES))
			      ? -errno
			      : upcie_ipc_conn_dma_map(&other, &map, memfd);
	}
	if (err) {
		printf("# FAILED: the second client's memory; err(%d)\n", err);
		return err;
	}
	if (memfd >= 0) {
		close(memfd);
	}

	status = client_status(conn, buf, sizeof(buf), 2);
	if (!status) {
		return -EIO;
	}
	for (uint16_t i = 0; i < status->nclients; ++i) {
		struct upcie_ipc_status_client *c =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, i);

		if (c->id > other_id) {
			other_id = c->id;
		}
	}
	for (uint16_t i = 0; i < status->nmaps; ++i) {
		struct upcie_ipc_status_map *m =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, i);

		held += (m->client == other_id) ? 1 : 0;
	}
	if (held != (iommu ? 2 : 1)) {
		printf("# FAILED: the status lists %d mappings of the second client\n", held);
		return -EIO;
	}

	upcie_ipc_conn_close(&other);
	status = client_status(conn, buf, sizeof(buf), 1);
	if (!status) {
		return -EIO;
	}
	for (uint16_t i = 0; i < status->nmaps; ++i) {
		struct upcie_ipc_status_map *m =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, i);

		if (m->client == other_id) {
			printf("# FAILED: a mapping of a client that went is still listed\n");
			return -EIO;
		}
	}
	printf("# LGTM: the second client's %d mappings went with it\n", held);

	return 0;
}

/**
 * Memory of the client's own, as a memfd the server maps; and, through the
 * passed iommufd, mapped by the client and reported
 */
static int
client_own(struct upcie_ipc_conn *conn, const struct upcie_ipc_attach *attach, int aspace_fd)
{
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.size = OWN_NBYTES,
		.page_size = 4096,
	};
	struct upcie_ipc_map_report rep = {.kind = UPCIE_IPC_MAP_KIND_HOST, .nbytes = OWN_NBYTES};
	struct iommufd ctx = {.fd = aspace_fd, .ioas_id = attach->ioas_id};
	uint64_t iova, region;
	void *va, *own;
	int err, memfd;

	memfd = memfd_create("upcie-test-own", MFD_CLOEXEC);
	if ((memfd < 0) || ftruncate(memfd, OWN_NBYTES)) {
		printf("# FAILED: memfd_create(); errno(%d)\n", errno);
		return -errno;
	}
	va = mmap(NULL, OWN_NBYTES, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	if (va == MAP_FAILED) {
		printf("# FAILED: mmap() of the memfd; errno(%d)\n", errno);
		return -errno;
	}

	map.address = (uint64_t)va;
	err = upcie_ipc_conn_dma_map(conn, &map, memfd);
	if (attach->aspace_kind != UPCIE_IPC_ASPACE_KIND_IOMMUFD) {
		munmap(va, OWN_NBYTES);
		close(memfd);
		if (err != -EOPNOTSUPP) {
			printf("# FAILED: DMA_MAP without an IOMMU; err(%d)\n", err);
			return -EIO;
		}
		printf("# LGTM: DMA_MAP without an IOMMU is refused\n");
		return 0;
	}
	if (err || (map.address != (uint64_t)va) ||
	    (map.desc_offset != UPCIE_IPC_DMA_MAP_NO_DESC)) {
		printf("# FAILED: DMA_MAP; err(%d) address(0x%" PRIx64 ")\n", err, map.address);
		return err ? err : -EIO;
	}
	region = map.region;
	err = client_identify(conn, (uint64_t)va, va, "a memfd the server mapped");
	if (err) {
		return err;
	}
	map.address = (uint64_t)va + 4096;
	map.size = 4096;
	err = upcie_ipc_conn_dma_map(conn, &map, memfd);
	if (err != -EEXIST) {
		printf("# FAILED: an overlapping DMA_MAP; err(%d)\n", err);
		return -EIO;
	}
	err = upcie_ipc_conn_dma_unmap(conn, region);
	if (err) {
		printf("# FAILED: DMA_UNMAP; err(%d)\n", err);
		return err;
	}
	munmap(va, OWN_NBYTES);
	close(memfd);

	if (aspace_fd < 0) {
		printf("# FAILED: no iommufd was passed\n");
		return -EIO;
	}
	own = mmap(NULL, OWN_NBYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (own == MAP_FAILED) {
		return -errno;
	}
	memset(own, 0, OWN_NBYTES);
	iova = (uint64_t)own;
	err = iommufd_ioas_map(&ctx, (uint64_t)own, OWN_NBYTES,
			       IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE |
				       IOMMU_IOAS_MAP_FIXED_IOVA,
			       &iova);
	if (err) {
		printf("# FAILED: mapping through the passed iommufd; err(%d)\n", err);
		return err;
	}
	rep.iova = iova;
	err = upcie_ipc_conn_map_report(conn, &rep);
	if (!err) {
		err = client_identify(conn, iova, own, "memory mapped through the passed iommufd");
	}
	if (!err) {
		rep.removed = 1;
		err = upcie_ipc_conn_map_report(conn, &rep);
	}
	if (!err && (iommufd_ioas_unmap(&ctx, iova, OWN_NBYTES) != -ENOENT)) {
		printf("# FAILED: the server did not unmap a mapping reported removed\n");
		err = -EIO;
	}
	munmap(own, OWN_NBYTES);
	if (err) {
		printf("# FAILED: memory mapped through the passed iommufd; err(%d)\n", err);
	}

	return err;
}

static int
client(const char *path)
{
	const struct hostmem_shared_desc *desc;
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	int err, heap_fd = -1, aspace_fd = -1;
	uint64_t offset = 0, addr = 0;
	uint8_t *heap = MAP_FAILED;

	err = upcie_ipc_conn_open(&conn, path);
	if (err || strcmp(conn.domain_name, DOMAIN_NAME)) {
		printf("# FAILED: upcie_ipc_conn_open(%s); err(%d) domain(%s)\n", path, err,
		       err ? "" : conn.domain_name);
		return err ? err : -EPROTO;
	}

	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err || (heap_fd < 0)) {
		printf("# FAILED: attach; err(%d) heap_fd(%d)\n", err, heap_fd);
		goto exit;
	}
	printf("client: attached to %s; aspace kind(%u) policy(%u) heap(%" PRIu64 ")\n",
	       attach.bdf, attach.aspace_kind, attach.iova_policy, attach.heap_nbytes);

	heap = mmap(NULL, attach.heap_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, heap_fd, 0);
	if (heap == MAP_FAILED) {
		err = -errno;
		printf("# FAILED: mmap() of the heap; err(%d)\n", err);
		goto exit;
	}
	desc = (const void *)(heap + attach.heap_desc_offset);

	err = upcie_ipc_conn_heap_alloc(&conn, PAYLOAD_NBYTES, PAYLOAD_NBYTES, &offset, NULL);
	if (!err) {
		err = hostmem_shared_desc_addr(desc, offset, PAYLOAD_NBYTES, &addr);
	}
	if (err) {
		printf("# FAILED: memory from the heap; err(%d)\n", err);
		goto exit;
	}
	err = client_identify(&conn, addr, heap + offset, "the server's heap");
	if (!err) {
		err = upcie_ipc_conn_heap_free(&conn, offset);
	}
	if (!err) {
		err = client_bar0(&conn);
	}
	if (!err) {
		err = client_own(&conn, &attach, aspace_fd);
	}
	if (!err) {
		err = client_release(&conn, path,
				     attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD);
	}

exit:
	if (heap != MAP_FAILED) {
		munmap(heap, attach.heap_nbytes);
	}
	if (heap_fd >= 0) {
		close(heap_fd);
	}
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
	upcie_ipc_conn_close(&conn);
	if (client_quit(path)) {
		printf("# FAILED: stopping the server\n");
		err = err ? err : -EIO;
	}

	return err;
}

int
main(int argc, char *argv[])
{
	int err;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if ((argc >= 4) && !strcmp(argv[1], "server")) {
		err = server(argv[2], argv[3], (argc >= 5) && !strcmp(argv[4], "vfio"));
	} else if ((argc == 3) && !strcmp(argv[1], "client")) {
		err = client(argv[2]);
	} else {
		printf("usage: %s server <bdf> <socket> [vfio] | client <socket>\n", argv[0]);
		return EXIT_FAILURE;
	}

	return err ? EXIT_FAILURE : EXIT_SUCCESS;
}
