// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Serve an NVMe controller with the server base, with and without an IOMMU
 * =========================================================================
 *
 * A server opens an address space, a controller in it, under uio_pci_generic,
 * or under vfio-pci with an iommufd or a type1 container, and serves both with
 * the server base of upcie_server.h and the NVMe domain of nvme_server.h. An
 * empty UPCIE_IPC_OP_DOMAIN message, which the domain does not define, stops
 * the server. The client is a separate process, so it reaches the controller
 * only through what it is handed. It has the controller identify, through
 * NVME_IPC_OP_ADMIN_CMD, into each kind of memory the address space gives it,
 * and checks that the data arrived there:
 *
 * - memory from the server's heap, at the address the heap's description
 *   gives, which without an IOMMU is a physical address;
 * - a memfd of its own passed in UPCIE_IPC_OP_DMA_MAP, behind an IOMMU, where
 *   without one the server refuses it;
 * - behind an IOMMU, anonymous memory of its own that upcie_ipc_mem.h maps
 *   through the iommufd or type1 container passed in UPCIE_IPC_OP_ATTACH and
 *   reports with UPCIE_IPC_OP_MAP_REPORT.
 *
 * It maps BAR0 from the descriptor of UPCIE_IPC_OP_DEVICE_GET_REGION_INFO,
 * checks CAP against NVME_IPC_OP_CTRLR, and reads LBA 0 of namespace 1 on I/O
 * queue pairs it drives itself through that mapping: one in the heap, and,
 * behind an IOMMU, one placed in its memfd with NVME_IPC_OP_QPAIR_ALLOC. It
 * also checks that the status lists what a second client held and drops it
 * when that client goes.
 *
 * Usage:
 *   test_upcie_server_nvme server <bdf> <socket> [vfio|type1]
 *   test_upcie_server_nvme client <socket>
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#define HEAP_NBYTES (64ULL * 1024 * 1024)
/** Where the modes ending in "-base" place the heap, as xNVMe's default does */
#define HEAP_IOVA_BASE (4ULL << 30)
#define OWN_NBYTES (2ULL * 1024 * 1024)
#define PAYLOAD_NBYTES 4096
#define DOMAIN_NAME NVME_IPC_DOMAIN_NAME " 1"
#define QDEPTH 32
#define OWN_SQ_OFFSET (1ULL << 20)
#define OWN_CQ_OFFSET (OWN_SQ_OFFSET + (64ULL << 10))

/**
 * What the server holds: the address space with the heap's memory, the heap,
 * the controller and the heap's description
 */
struct runtime {
	struct upcie_aspace aspace;
	struct dmamem_heap heap;
	struct nvme_controller ctrlr;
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
		nvme_controller_close(&rt->ctrlr, &rt->heap);
	}
	if (rt->heap_alive) {
		dmamem_heap_term(&rt->heap);
	}
	if (rt->dev_alive) {
		upcie_aspace_device_close(&rt->aspace, &rt->ctrlr.dev);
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
	err = upcie_aspace_device_open(&rt->aspace, &rt->ctrlr.dev, bdf);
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
	err = nvme_controller_open(&rt->ctrlr, &rt->heap);
	if (err) {
		printf("# FAILED: nvme_controller_open(%s); err(%d)\n", bdf, err);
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

/**
 * The NVMe domain's handle; an empty message, which the domain does not
 * define, stops the server
 */
static int
domain_handle(void *arg, struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	      size_t buf_nbytes, int *fds, uint32_t nfds, int *reply_fds, uint32_t *reply_nfds)
{
	if (msg->nbytes == sizeof(*msg)) {
		g_quit = 1;
		return sizeof(*msg);
	}

	return nvme_server_handle(arg, conn, msg, buf_nbytes, fds, nfds, reply_fds, reply_nfds);
}

static int
server(const char *bdf, const char *path, uint8_t kind, uint8_t where)
{
	static struct upcie_server srv;
	static struct nvme_server ns;
	static struct runtime rt;
	int err;

	err = runtime_init(&rt, bdf, kind, where);
	if (err) {
		runtime_term(&rt);
		return err;
	}

	if (upcie_server_init(&srv)) {
		printf("# FAILED: upcie_server_init()\n");
		runtime_term(&rt);
		return -EIO;
	}
	nvme_server_init(&ns, &srv, &rt.heap);
	srv.domain.handle = domain_handle;
	err = nvme_server_ctrlr_add(&ns, &rt.ctrlr);
	if (err) {
		printf("# FAILED: nvme_server_ctrlr_add(); err(%d)\n", err);
		nvme_server_term(&ns);
		runtime_term(&rt);
		return err;
	}
	srv.heap = &rt.heap;
	srv.heap_desc_offset = rt.desc_off;
	upcie_server_use_aspace(&srv, &rt.aspace, UPCIE_IPC_IOVA_POLICY_VA, 1);

	err = upcie_server_listen(&srv, path);
	if (err) {
		printf("# FAILED: upcie_server_listen(%s); err(%d)\n", path, err);
		runtime_term(&rt);
		return err;
	}
	printf("server: serving %s; aspace kind(%u)\n", bdf, kind);
	fflush(stdout);

	while (!g_quit) {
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
	nvme_server_term(&ns);
	runtime_term(&rt);
	printf("server: done; err(%d)\n", err);

	return err;
}

/**
 * Send a command of the NVMe domain, of nbytes, and take its reply in place
 */
static int
client_nvme(struct upcie_ipc_conn *conn, struct nvme_ipc_hdr *h, uint32_t op, uint32_t nbytes)
{
	h->hdr.op = UPCIE_IPC_OP_DOMAIN;
	h->hdr.nbytes = nbytes;
	h->hdr.dev_index = 0;
	h->op = op;

	return upcie_ipc_conn_request(conn, &h->hdr, nbytes, NULL, 0, NULL, NULL);
}

/**
 * Have the server identify the controller into the address addr, and check
 * that the data arrived at va
 */
static int
client_identify(struct upcie_ipc_conn *conn, uint64_t addr, void *va, const char *what)
{
	struct nvme_ipc_admin_cmd a = {0};
	uint16_t vid = 0;
	int err;

	memset(va, 0, PAYLOAD_NBYTES);
	a.cmd.opc = 0x6;
	a.cmd.cdw10 = 0x1;
	a.cmd.prp1 = addr;

	err = client_nvme(conn, &a.hdr, NVME_IPC_OP_ADMIN_CMD, sizeof(a));
	if (err || (a.hdr.hdr.nbytes != sizeof(a))) {
		printf("# FAILED: identify into %s; err(%d) nbytes(%u)\n", what, err,
		       a.hdr.hdr.nbytes);
		return err ? err : -EPROTO;
	}
	if (a.cpl.status & 0xFFFE) {
		printf("# FAILED: identify into %s; status(0x%x)\n", what, a.cpl.status);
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

/**
 * Read LBA 0 of namespace 1 into addr, on a queue pair the server created, at
 * sq and cq in the client's view, ringing its doorbells through the client's
 * mapping of BAR0; check that the data arrived at va
 */
static int
client_read(uint8_t *bar0, const struct nvme_ioqpair *q, void *sq, void *cq, uint64_t addr,
	    void *va, const char *what)
{
	const uint64_t cap = nvme_mmio_cap_read(bar0);
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_qpair qp = {
		.sq = sq,
		.cq = cq,
		.sqdb = bar0 + nvme_reg_sqtdbl(cap, q->qid),
		.cqdb = bar0 + nvme_reg_cqhdbl(cap, q->qid),
		.qid = q->qid,
		.depth = q->depth,
		.tail_last_written = UINT16_MAX,
		.phase = 1,
	};
	const uint8_t *data = va;
	size_t poisoned = 0;
	int err;

	qp.rpool = nvme_request_pool_alloc();
	if (!qp.rpool) {
		return -ENOMEM;
	}
	nvme_request_pool_init(qp.rpool);
	memset(va, 0xA5, PAYLOAD_NBYTES);
	cmd.opc = 0x2;
	cmd.nsid = 1;
	cmd.prp1 = addr;
	err = nvme_qpair_submit_sync(&qp, &cmd, 5000, &cpl);
	free(qp.rpool);
	if (err) {
		printf("# FAILED: read into %s on qid(%u); err(%d) status(0x%x)\n", what, q->qid,
		       err, cpl.status);
		return err;
	}
	for (size_t i = 0; i < 512; ++i) {
		poisoned += (data[i] == 0xA5) ? 1 : 0;
	}
	if (poisoned == 512) {
		printf("# FAILED: read into %s completed, but nothing landed there\n", what);
		return -EIO;
	}
	printf("# LGTM: read on qid(%u) landed in %s at 0x%" PRIx64 "\n", q->qid, what, addr);

	return 0;
}

static int
client_qpair_free(struct upcie_ipc_conn *conn, uint32_t qid)
{
	struct nvme_ipc_qpair_free f = {.qid = qid};
	int err;

	err = client_nvme(conn, &f.hdr, NVME_IPC_OP_QPAIR_FREE, sizeof(f));
	if (err) {
		printf("# FAILED: QPAIR_FREE(%u); err(%d)\n", qid, err);
	}

	return err;
}

/**
 * An I/O queue pair in the heap, driven by the client
 */
static int
client_heap_io(struct upcie_ipc_conn *conn, uint8_t *bar0, uint8_t *heap,
	       const struct hostmem_shared_desc *desc)
{
	struct nvme_ipc_qpair_alloc q = {.depth = QDEPTH};
	uint64_t offset = 0, addr = 0;
	int err;

	err = client_nvme(conn, &q.hdr, NVME_IPC_OP_QPAIR_ALLOC, sizeof(q));
	if (err) {
		printf("# FAILED: QPAIR_ALLOC; err(%d)\n", err);
		return err;
	}
	err = upcie_ipc_conn_heap_alloc(conn, PAYLOAD_NBYTES, PAYLOAD_NBYTES, &offset, NULL);
	if (!err) {
		err = hostmem_shared_desc_addr(desc, offset, PAYLOAD_NBYTES, &addr);
	}
	if (!err) {
		err = client_read(bar0, &q.qpair, heap + q.qpair.sq_offset,
				  heap + q.qpair.cq_offset, addr, heap + offset,
				  "the server's heap");
		upcie_ipc_conn_heap_free(conn, offset);
	}
	if (client_qpair_free(conn, q.qpair.qid)) {
		err = err ? err : -EIO;
	}

	return err;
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
 * CAP against what NVME_IPC_OP_CTRLR says the controller was opened with
 */
static int
client_bar0(struct upcie_ipc_conn *conn, uint8_t **bar0, size_t *bar0_nbytes)
{
	uint8_t buf[256] = {0};
	struct vfio_region_info *info = (void *)buf;
	struct nvme_ipc_ctrlr c = {0};
	volatile uint32_t *regs;
	uint64_t cap;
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
	cap = nvme_mmio_cap_read(bar);
	err = client_nvme(conn, &c.hdr, NVME_IPC_OP_CTRLR, sizeof(c));
	if (err || !vs || (c.base.cap != cap) || !c.base.nsqa) {
		printf("# FAILED: BAR0 and the controller; err(%d) vs(0x%08x) cap(0x%" PRIx64
		       ") base.cap(0x%" PRIx64 ") nsqa(%u)\n",
		       err, vs, cap, c.base.cap, c.base.nsqa);
		munmap(bar, info->size);
		return err ? err : -EIO;
	}
	printf("# LGTM: BAR0 from its descriptor; vs(0x%08x), CAP as the server opened it\n", vs);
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
	if (!mem.maps || !mem.maps->reported || (iova != mem.maps->iova)) {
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
	if (!err && (mem.attach.aspace_kind == UPCIE_IPC_ASPACE_KIND_TYPE1)) {
		struct vfio_container container = {.fd = mem.aspace.fd};
		struct vfio_iommu_type1_dma_unmap unmap = {
			.argsz = sizeof(unmap), .iova = iova, .size = OWN_NBYTES};

		if ((vfio_iommu_unmap_dma(&container, &unmap) < 0) || unmap.size) {
			printf("# FAILED: the server did not unmap a mapping reported removed\n");
			err = -EIO;
		}
	} else if (!err && (iommufd_ioas_unmap(&mem.aspace, iova, OWN_NBYTES) != -ENOENT)) {
		printf("# FAILED: the server did not unmap a mapping reported removed\n");
		err = -EIO;
	}

out:
	upcie_ipc_mem_term(&mem);
	munmap(own, OWN_NBYTES);

	return err;
}

/**
 * Memory of the client's own, as a memfd the server maps; and, through the
 * passed iommufd or type1 container, mapped by the client and reported
 */
static int
client_own(struct upcie_ipc_conn *conn, const struct upcie_ipc_attach *attach, int aspace_fd,
	   uint8_t *bar0)
{
	struct nvme_ipc_qpair_alloc at = {
		.sq = {.offset = OWN_SQ_OFFSET}, .cq = {.offset = OWN_CQ_OFFSET}, .depth = QDEPTH};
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
		return 0;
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
	at.sq.region = region;
	at.cq.region = region;
	err = client_nvme(conn, &at.hdr, NVME_IPC_OP_QPAIR_ALLOC, sizeof(at));
	if (err) {
		printf("# FAILED: QPAIR_ALLOC in the memfd; err(%d)\n", err);
		return err;
	}
	err = upcie_ipc_conn_dma_unmap(conn, region);
	if (err != -EBUSY) {
		printf("# FAILED: DMA_UNMAP under a queue pair; err(%d)\n", err);
		return -EIO;
	}
	err = client_read(bar0, &at.qpair, (uint8_t *)va + OWN_SQ_OFFSET,
			  (uint8_t *)va + OWN_CQ_OFFSET, map.address, va,
			  "a memfd the server mapped, from queues placed there");
	if (client_qpair_free(conn, at.qpair.qid)) {
		err = err ? err : -EIO;
	}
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
		err = client_heap_io(&conn, bar0, heap, desc);
	}
	if (!err) {
		err = client_own(&conn, &attach, aspace_fd, bar0);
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
		err = server(argv[2], argv[3], kind, where);
	} else if ((argc == 3) && !strcmp(argv[1], "client")) {
		err = client(argv[2]);
	} else {
		printf("usage: %s server <bdf> <socket> [vfio|type1|vfio-base|type1-base] | "
		       "client "
		       "<socket>\n",
		       argv[0]);
		return EXIT_FAILURE;
	}

	return err ? EXIT_FAILURE : EXIT_SUCCESS;
}
