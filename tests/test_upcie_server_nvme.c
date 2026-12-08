// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Serve an NVMe controller with the server base, with and without an IOMMU
 * =========================================================================
 *
 * A server opens an address space, a controller in it, under uio_pci_generic,
 * or under vfio-pci with an iommufd or a type1 container, and serves both with
 * the server base of upcie_server.h. The test's own domain has one command,
 * struct test_cmd, which has the controller identify into an address and
 * replies with CAP; an empty UPCIE_IPC_OP_DOMAIN message stops the server.
 * The client is a separate process, so it reaches the controller only through
 * what it is handed. It has the controller identify into each kind of memory
 * the address space gives it, and checks that the data arrived there:
 *
 * - memory from the server's heap, at the address the heap's description
 *   gives, which without an IOMMU is a physical address;
 * - a memfd of its own passed in UPCIE_IPC_OP_DMA_MAP, behind an IOMMU, where
 *   without one the server refuses it;
 * - anonymous memory of its own that upcie_ipc_mem.h reports with
 *   UPCIE_IPC_OP_MAP_REPORT: behind an IOMMU it maps the memory through the
 *   iommufd or type1 container passed in UPCIE_IPC_OP_ATTACH, and without one
 *   it reports the physical address of each page.
 *
 * It maps BAR0 from the descriptor of UPCIE_IPC_OP_DEVICE_GET_REGION_INFO and
 * checks CAP against the server's. It also checks that the status lists what
 * a second client held and drops it when that client goes.
 *
 * With client-unplug, the client stays attached while it unbinds the device
 * from vfio-pci, which completes once the server closed the device on
 * vfio-pci's request interrupt, by the domain's dev_request of a mode ending
 * in "-domain". The base arms the request interrupt only for a domain with
 * dev_request, and the server checks that it did so in every vfio mode.
 *
 * Usage:
 *   test_upcie_server_nvme server <bdf> <socket> [vfio|type1][-base|-domain]
 *   test_upcie_server_nvme client <socket>
 *   test_upcie_server_nvme client-unplug <socket> <bdf>
 */
#include "nvme_min.h"

#define HEAP_NBYTES (64ULL * 1024 * 1024)
/** Where the modes ending in "-base" place the heap, as xNVMe's default does */
#define HEAP_IOVA_BASE (4ULL << 30)
#define OWN_NBYTES (2ULL * 1024 * 1024)
#define PAYLOAD_NBYTES 4096
#define DOMAIN_NAME "upcie-test 1"

/**
 * The test domain's command: identify the controller into addr, unless it is
 * zero, and reply with CAP
 */
struct test_cmd {
	struct upcie_ipc_hdr hdr;
	uint64_t addr;
	uint64_t cap;
};

/**
 * What the server holds: the address space with the heap's memory, the heap,
 * the controller and the heap's description
 */
struct runtime {
	struct upcie_aspace aspace;
	struct dmamem_heap heap;
	struct upcie_device dev;
	struct nvme_min ctrlr;
	size_t desc_off;
	int aspace_alive, dev_alive, heap_alive, ctrlr_alive, desc_alive;
};

static void
runtime_term(struct runtime *rt)
{
	if (rt->desc_alive) {
		dmamem_heap_free(&rt->heap, rt->desc_off);
	}
	if (rt->ctrlr_alive) {
		nvme_min_close(&rt->ctrlr);
	}
	if (rt->heap_alive) {
		dmamem_heap_term(&rt->heap);
	}
	if (rt->dev_alive) {
		upcie_aspace_device_close(&rt->aspace, &rt->dev);
	}
	if (rt->aspace_alive) {
		upcie_aspace_close(&rt->aspace);
	}
}

/**
 * Open the address space, the controller in it, and leave a description of
 * the heap in the heap
 *
 * Behind an IOMMU the heap is at an IOVA equal to its address, or at
 * HEAP_IOVA_BASE under UPCIE_ASPACE_IOVA_BASE, where the server serves the
 * address space under UPCIE_IPC_IOVA_POLICY_ALLOC. Without an IOMMU it
 * is hugepages, described by a table of physical addresses.
 */
static int
runtime_init(struct runtime *rt, const char *bdf, uint8_t kind, uint8_t where)
{
	const struct upcie_aspace_opts opts = {
		.kind = kind,
		.nbytes = HEAP_NBYTES,
		.iova_where = where,
		.iova_base = HEAP_IOVA_BASE,
	};
	struct hostmem_shared_desc *desc;
	int err;

	err = upcie_aspace_open(&rt->aspace, &opts);
	if (err) {
		printf("# FAILED: upcie_aspace_open(%u); err(%d); are hugepages reserved?\n", kind,
		       err);
		return err;
	}
	rt->aspace_alive = 1;
	err = upcie_aspace_device_open(&rt->aspace, &rt->dev, bdf);
	if (err) {
		printf("# FAILED: upcie_aspace_device_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	rt->dev_alive = 1;
	err = dmamem_heap_init(&rt->heap, &rt->aspace.mem.dmem, 4096);
	if (err) {
		printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}
	rt->heap_alive = 1;
	err = nvme_min_open(&rt->ctrlr, &rt->dev, &rt->heap);
	if (err) {
		printf("# FAILED: nvme_min_open(%s); err(%d)\n", bdf, err);
		return err;
	}
	rt->ctrlr_alive = 1;

	err = dmamem_heap_alloc(&rt->heap,
				(kind != UPCIE_IPC_ASPACE_KIND_NONE)
					? sizeof(*desc)
					: hostmem_shared_desc_nbytes(rt->aspace.mem.hp.nphys),
				&rt->desc_off);
	if (err) {
		printf("# FAILED: dmamem_heap_alloc(desc); err(%d)\n", err);
		return err;
	}
	rt->desc_alive = 1;

	desc = dmamem_heap_at_va(&rt->heap, rt->desc_off);
	err = (kind != UPCIE_IPC_ASPACE_KIND_NONE)
		      ? hostmem_shared_desc_fill_arithmetic(desc, rt->aspace.mem.dmem.size,
							    rt->aspace.mem.dmem.base_iova)
		      : hostmem_shared_desc_fill(desc, &rt->aspace.mem.hp);
	if (err) {
		printf("# FAILED: filling the heap's description; err(%d)\n", err);
		return err;
	}

	return 0;
}

static int g_quit; ///< Set by an empty UPCIE_IPC_OP_DOMAIN message

static struct upcie_server g_srv;
static struct runtime g_rt;

/**
 * The test domain's dev_request: stop the controller, then remove the device
 * and close it through the address space, which a type1 group needs
 */
static void
domain_dev_request(void *UPCIE_UNUSED(arg), uint32_t dev_index,
		   struct upcie_device *UPCIE_UNUSED(device))
{
	printf("server: the kernel asked for dev(%u)\n", dev_index);
	if (g_rt.ctrlr_alive) {
		nvme_min_close(&g_rt.ctrlr);
		g_rt.ctrlr_alive = 0;
	}
	upcie_server_dev_remove(&g_srv, dev_index);
	upcie_aspace_device_close(&g_rt.aspace, &g_rt.dev);
	g_rt.dev_alive = 0;
}

/**
 * The test domain's handle: an empty message stops the server, and a struct
 * test_cmd identifies into its address
 */
static int
domain_handle(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	      size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds), uint32_t UPCIE_UNUSED(nfds),
	      int *UPCIE_UNUSED(reply_fds), uint32_t *UPCIE_UNUSED(reply_nfds))
{
	struct test_cmd *cmd = (void *)msg;
	int err;

	if (msg->nbytes == sizeof(*msg)) {
		g_quit = 1;
		return sizeof(*msg);
	}
	if (msg->nbytes != sizeof(*cmd)) {
		return -EINVAL;
	}
	err = upcie_server_dev_check(&g_srv, conn, msg->dev_index);
	if (err) {
		return err;
	}
	if (cmd->addr) {
		err = nvme_min_identify(&g_rt.ctrlr, 0, 1, cmd->addr);
		if (err) {
			return err;
		}
	}
	cmd->cap = g_rt.ctrlr.cap;

	return sizeof(*cmd);
}

static int
server(const char *bdf, const char *path, uint8_t kind, uint8_t where, int dev_request)
{
	int err;

	err = runtime_init(&g_rt, bdf, kind, where);
	if (err) {
		runtime_term(&g_rt);
		return err;
	}

	if (upcie_server_init(&g_srv)) {
		printf("# FAILED: upcie_server_init()\n");
		runtime_term(&g_rt);
		return -EIO;
	}
	g_srv.domain.name = DOMAIN_NAME;
	g_srv.domain.handle = domain_handle;
	g_srv.domain.dev_request = dev_request ? domain_dev_request : NULL;
	err = upcie_server_dev_add(&g_srv, &g_rt.dev);
	if (err < 0) {
		printf("# FAILED: upcie_server_dev_add(); err(%d)\n", err);
		upcie_server_term(&g_srv);
		runtime_term(&g_rt);
		return err;
	}
	if ((kind != UPCIE_IPC_ASPACE_KIND_NONE) && ((g_srv.devs[0].req_fd >= 0) != dev_request)) {
		printf("# FAILED: request interrupt armed(%d) with dev_request(%d)\n",
		       g_srv.devs[0].req_fd >= 0, dev_request);
		upcie_server_term(&g_srv);
		runtime_term(&g_rt);
		return -EIO;
	}
	g_srv.heap = &g_rt.heap;
	g_srv.heap_desc_offset = g_rt.desc_off;
	upcie_server_use_aspace(&g_srv, &g_rt.aspace, UPCIE_IPC_IOVA_POLICY_VA, 1);

	err = upcie_server_listen(&g_srv, path);
	if (err) {
		printf("# FAILED: upcie_server_listen(%s); err(%d)\n", path, err);
		upcie_server_term(&g_srv);
		runtime_term(&g_rt);
		return err;
	}
	printf("server: serving %s; aspace kind(%u)\n", bdf, kind);
	fflush(stdout);

	while (!g_quit) {
		// The wake pipe, the listening socket, and the device's two interrupts
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 4];
		int n = upcie_server_pollfds(&g_srv, pfds, UPCIE_SERVER_CONNS_MAX + 4);

		if (poll(pfds, n, -1) < 0) {
			err = -errno;
			break;
		}
		for (int i = 0; i < n; ++i) {
			if (pfds[i].revents) {
				upcie_server_step(&g_srv, pfds[i].fd, pfds[i].revents);
			}
		}
	}

	upcie_server_term(&g_srv);
	runtime_term(&g_rt);
	printf("server: done; err(%d)\n", err);

	return err;
}

/**
 * Send the test domain's command for addr, and take CAP from its reply
 */
static int
client_cmd(struct upcie_ipc_conn *conn, uint64_t addr, uint64_t *cap)
{
	struct test_cmd cmd = {
		.hdr = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(cmd)},
		.addr = addr,
	};
	int err;

	err = upcie_ipc_conn_request(conn, &cmd.hdr, sizeof(cmd), NULL, 0, NULL, NULL);
	if (!err && (cmd.hdr.nbytes != sizeof(cmd))) {
		err = -EPROTO;
	}
	if (!err && cap) {
		*cap = cmd.cap;
	}

	return err;
}

/**
 * Have the server identify the controller into the address addr, and check
 * that the data arrived at va
 */
static int
client_identify(struct upcie_ipc_conn *conn, uint64_t addr, void *va, const char *what)
{
	uint16_t vid = 0;
	int err;

	memset(va, 0, PAYLOAD_NBYTES);
	err = client_cmd(conn, addr, NULL);
	if (err) {
		printf("# FAILED: identify into %s; err(%d)\n", what, err);
		return err;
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
 * Map BAR0 from the region's descriptor, read the version register, and check
 * CAP against the server's
 */
static int
client_bar0(struct upcie_ipc_conn *conn, uint8_t **bar0, size_t *bar0_nbytes)
{
	uint8_t buf[256] = {0};
	struct vfio_region_info *info = (void *)buf;
	volatile uint32_t *regs;
	uint64_t cap, server_cap = 0;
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
	bar = mmap(NULL, info->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)info->offset);
	close(fd);
	if (bar == MAP_FAILED) {
		err = -errno;
		printf("# FAILED: mmap() of BAR0 at offset 0x%llx; err(%d)\n",
		       (unsigned long long)info->offset, err);
		return err;
	}
	regs = bar;
	vs = regs[0x08 / 4];
	cap = mmio_read64(bar, NVME_MIN_REG_CAP);
	err = client_cmd(conn, 0, &server_cap);
	if (err || !vs || (server_cap != cap)) {
		printf("# FAILED: BAR0 and the controller; err(%d) vs(0x%08x) cap(0x%" PRIx64
		       ") server_cap(0x%" PRIx64 ")\n",
		       err, vs, cap, server_cap);
		munmap(bar, info->size);
		return err ? err : -EIO;
	}
	printf("# LGTM: BAR0 from its descriptor; vs(0x%08x), CAP as the server reads it\n", vs);
	*bar0 = bar;
	*bar0_nbytes = info->size;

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
 * Memory of the client's own, anonymous, which upcie_ipc_mem maps through the
 * passed iommufd or type1 container and reports
 */
static int
client_own_mapped(struct upcie_ipc_conn *conn)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	struct upcie_ipc_mem mem;
	uint64_t iova;
	void *own;
	int err;

	own = mmap(NULL, OWN_NBYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (own == MAP_FAILED) {
		return -errno;
	}
	memset(own, 0, OWN_NBYTES);

	err = upcie_ipc_mem_init(&mem, conn, 4096, 0);
	if (err) {
		munmap(own, OWN_NBYTES);
		return err;
	}
	err = upcie_ipc_mem_attach(&mem, 0);
	if (!err) {
		err = upcie_ipc_mem_register(&mem, own, OWN_NBYTES, -1, 0, rw);
	}
	if (err) {
		printf("# FAILED: registering memory of the client's own; err(%d)\n", err);
		goto out;
	}
	iova = dmamem_va_to_iova(&mem.dmem, own);
	if (!mem.maps || !mem.maps->reported || !mem.maps->region || (iova != mem.maps->iova)) {
		printf("# FAILED: memory of the client's own was not mapped by the client\n");
		err = -EIO;
		goto out;
	}
	err = client_identify(conn, iova, own, "memory the client mapped and reported");
	if (!err) {
		err = upcie_ipc_mem_unregister(&mem, own);
		if (err) {
			printf("# FAILED: the server did not take the removal; err(%d)\n", err);
		}
	}
	if (err || (mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_NONE)) {
		goto out;
	}
	if (mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_TYPE1) {
		struct vfio_container container = {.fd = mem.aspace.fd};
		struct vfio_iommu_type1_dma_unmap unmap = {
			.argsz = sizeof(unmap), .iova = iova, .size = OWN_NBYTES};

		if ((vfio_iommu_unmap_dma(&container, &unmap) < 0) || unmap.size) {
			printf("# FAILED: the server did not unmap a mapping reported removed\n");
			err = -EIO;
		}
	} else if ((iommufd_ioas_unmap(&mem.aspace, iova, OWN_NBYTES) != -ENOENT)) {
		printf("# FAILED: the server did not unmap a mapping reported removed\n");
		err = -EIO;
	}

out:
	upcie_ipc_mem_term(&mem);
	munmap(own, OWN_NBYTES);

	return err;
}

/**
 * Memory of the client's own, as a memfd the server maps behind an IOMMU; and
 * memory the client reports, mapped through the passed iommufd or type1
 * container, or by its physical addresses without an IOMMU
 */
static int
client_own(struct upcie_ipc_conn *conn, const struct upcie_ipc_attach *attach, int aspace_fd)
{
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.size = OWN_NBYTES,
		.page_size = 4096,
	};
	uint64_t region;
	void *va;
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
	if (attach->aspace_kind == UPCIE_IPC_ASPACE_KIND_NONE) {
		munmap(va, OWN_NBYTES);
		close(memfd);
		if (err != -EOPNOTSUPP) {
			printf("# FAILED: DMA_MAP without an IOMMU; err(%d)\n", err);
			return -EIO;
		}
		printf("# LGTM: DMA_MAP without an IOMMU is refused\n");
		return client_own_mapped(conn);
	}
	if (err ||
	    ((attach->iova_policy == UPCIE_IPC_IOVA_POLICY_VA) && (map.address != (uint64_t)va)) ||
	    (map.desc_offset != UPCIE_IPC_DMA_MAP_NO_DESC)) {
		printf("# FAILED: DMA_MAP; err(%d) address(0x%" PRIx64 ")\n", err, map.address);
		return err ? err : -EIO;
	}
	region = map.region;
	err = client_identify(conn, map.address, va, "a memfd the server mapped");
	if (err) {
		return err;
	}
	// Under ALLOC the server chooses the IOVA, so only VA can overlap
	if (attach->iova_policy == UPCIE_IPC_IOVA_POLICY_VA) {
		map.address = (uint64_t)va + 4096;
		map.size = 4096;
		err = upcie_ipc_conn_dma_map(conn, &map, memfd);
		if (err != -EEXIST) {
			printf("# FAILED: an overlapping DMA_MAP; err(%d)\n", err);
			return -EIO;
		}
	}
	err = upcie_ipc_conn_dma_unmap(conn, region);
	if (err) {
		printf("# FAILED: DMA_UNMAP; err(%d)\n", err);
		return err;
	}
	munmap(va, OWN_NBYTES);
	close(memfd);

	if (aspace_fd < 0) {
		printf("# FAILED: no address space was passed\n");
		return -EIO;
	}

	return client_own_mapped(conn);
}

static int
client(const char *path)
{
	const struct hostmem_shared_desc *desc;
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	int err, heap_fd = -1, aspace_fd = -1;
	uint64_t offset = 0, addr = 0;
	uint8_t *heap = MAP_FAILED, *bar0 = NULL;
	size_t bar0_nbytes = 0;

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
		err = client_bar0(&conn, &bar0, &bar0_nbytes);
	}
	if (!err) {
		err = client_own(&conn, &attach, aspace_fd);
	}
	if (!err) {
		err = client_release(&conn, path,
				     attach.aspace_kind != UPCIE_IPC_ASPACE_KIND_NONE);
	}

exit:
	if (bar0) {
		munmap(bar0, bar0_nbytes);
	}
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

static uint32_t g_removed; ///< UPCIE_IPC_DEVICE_EVENT_REMOVED notices the client took

static void
client_notice(void *UPCIE_UNUSED(arg), const struct upcie_ipc_hdr *msg)
{
	const struct upcie_ipc_device_event *ev = (const void *)msg;

	if ((msg->op == UPCIE_IPC_OP_DEVICE_EVENT) && (msg->nbytes >= sizeof(*ev)) &&
	    (ev->event == UPCIE_IPC_DEVICE_EVENT_REMOVED) && !msg->dev_index) {
		g_removed += 1;
	}
}

/**
 * Unbind the device from its driver, which for vfio-pci returns once the
 * server closed it
 */
static int
client_unbind(const char *bdf)
{
	struct timespec t0, t1;
	char path[256];
	long ms;
	int fd, err = 0;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/driver/unbind", bdf);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		printf("# FAILED: open(%s); errno(%d)\n", path, errno);
		return -errno;
	}
	if (write(fd, bdf, strlen(bdf)) != (ssize_t)strlen(bdf)) {
		err = -errno;
		printf("# FAILED: unbind; err(%d)\n", err);
	}
	close(fd);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	// vfio-pci repeats its request every 10 seconds until the device is closed
	if (!err && (ms >= 5000)) {
		printf("# FAILED: the unbind took %ld ms\n", ms);
		err = -ETIMEDOUT;
	}
	if (!err) {
		printf("# LGTM: the unbind completed in %ld ms\n", ms);
	}

	return err;
}

/**
 * Stay attached while the device is unbound; the client is told it was
 * removed, the domain's command answers ENODEV, and DETACH succeeds
 */
static int
client_unplug(const char *path, const char *bdf)
{
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	int heap_fd = -1, aspace_fd = -1, err;

	err = upcie_ipc_conn_open(&conn, path);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_open(%s); err(%d)\n", path, err);
		return err;
	}
	conn.notice = client_notice;
	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_attach(); err(%d)\n", err);
		goto exit;
	}
	err = client_unbind(bdf);
	if (err) {
		goto exit;
	}
	for (int i = 0; (i < 50) && !g_removed; ++i) {
		struct pollfd pfd = {.fd = conn.sock, .events = POLLIN};

		if (poll(&pfd, 1, 100) > 0) {
			err = upcie_ipc_conn_notice_take(&conn);
			if (err) {
				printf("# FAILED: upcie_ipc_conn_notice_take(); err(%d)\n", err);
				goto exit;
			}
		}
	}
	if (g_removed != 1) {
		printf("# FAILED: %u notices of the removal\n", g_removed);
		err = -EIO;
		goto exit;
	}
	err = client_cmd(&conn, 0, NULL);
	if (err != -ENODEV) {
		printf("# FAILED: the domain's command on the removed device; err(%d)\n", err);
		err = -EIO;
		goto exit;
	}
	err = upcie_ipc_conn_detach(&conn, 0);
	if (err) {
		printf("# FAILED: detach from the removed device; err(%d)\n", err);
		goto exit;
	}
	printf("# LGTM: told of the removal, and detached\n");
exit:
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
		const char *mode = (argc >= 5) ? argv[4] : "";
		uint8_t kind = UPCIE_IPC_ASPACE_KIND_NONE;
		uint8_t where = UPCIE_ASPACE_IOVA_VA;

		if (!strncmp(mode, "vfio", 4)) {
			kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
		} else if (!strncmp(mode, "type1", 5)) {
			kind = UPCIE_IPC_ASPACE_KIND_TYPE1;
		}
		if (strstr(mode, "-base")) {
			where = UPCIE_ASPACE_IOVA_BASE;
		}
		err = server(argv[2], argv[3], kind, where, strstr(mode, "-domain") != NULL);
	} else if ((argc == 3) && !strcmp(argv[1], "client")) {
		err = client(argv[2]);
	} else if ((argc == 4) && !strcmp(argv[1], "client-unplug")) {
		err = client_unplug(argv[2], argv[3]);
	} else {
		printf("usage: %s server <bdf> <socket> [vfio|type1][-base|-domain] | client "
		       "<socket> | client-unplug <socket> <bdf>\n",
		       argv[0]);
		return EXIT_FAILURE;
	}

	return err ? EXIT_FAILURE : EXIT_SUCCESS;
}
