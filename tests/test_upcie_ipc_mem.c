// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Register a client's memory through a server with upcie_ipc_mem.h
 * ================================================================
 *
 * A server is forked that serves one device with no hardware and no IOMMU
 * behind it. Its heap is a memfd described by a table of 64 KiB granules in
 * reverse order. Its mapper places a memfd at an IOVA of its own and describes
 * a dma-buf by a table of the client's pages in reverse order, so each of the
 * three ways a translation reaches the registry gives addresses a test can
 * tell apart. Its domain reports how often it mapped and unmapped.
 *
 * The first two devices are in the server's address space, and the third in
 * one of its own, without the heap.
 *
 * A second server takes UPCIE_IPC_IOVA_POLICY_VA and describes its heap by a
 * base address, as a server with an IOMMU does, for the tests of where a
 * client maps the heap.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <sys/wait.h>

#define SERVER_MSG_NBYTES_MAX (16 * 1024)
#define SERVER_HEAP_NBYTES (8 * 1024 * 1024)
#define SERVER_HEAP_GRAN_SHIFT 16
#define SERVER_HEAP_PHYS 0x100000000ULL
#define SERVER_MEMFD_IOVA 0x200000000ULL
#define SERVER_DMABUF_PHYS 0x300000000ULL
// Application memory in the layouts of ASan and TSan too, below where mmap() places memory
#define SERVER_HEAP_VA 0x40000000ULL
#define SERVER_REFUSE_NBYTES (1024 * 1024)
#define SERVER_SHORT_DESC_NPAGES 3
#define DOMAIN_QUIT 'Q'
#define DOMAIN_HOLD 'H' ///< Followed by a struct upcie_ipc_ring_buf, whose region the domain holds
#define DOMAIN_UNHOLD 'U' ///< The domain lets go of what it holds
#define PAGE_NBYTES 4096

struct counts {
	int maps;
	int unmaps;
	uint32_t last_dev;   ///< The dev_index of the last DMA_MAP
	uint32_t last_flags; ///< The flags of the last DMA_MAP
};

static struct upcie_server g_srv;
static struct dmamem_heap g_heap;
static struct counts g_counts;
static int g_quit;
static char g_path[108];
static char g_va_path[108];

static uint64_t
heap_phys(uint64_t offset)
{
	const uint64_t ngran = SERVER_HEAP_NBYTES >> SERVER_HEAP_GRAN_SHIFT;
	const uint64_t gran = offset >> SERVER_HEAP_GRAN_SHIFT;

	return SERVER_HEAP_PHYS + ((ngran - 1 - gran) << SERVER_HEAP_GRAN_SHIFT) +
	       (offset & ((1ULL << SERVER_HEAP_GRAN_SHIFT) - 1));
}

static uint64_t
dmabuf_phys(uint64_t npages, uint64_t offset)
{
	return SERVER_DMABUF_PHYS + ((npages - 1 - (offset / PAGE_NBYTES)) * PAGE_NBYTES) +
	       (offset % PAGE_NBYTES);
}

/**
 * A memfd goes at an IOVA of the server's choosing, with no description. A
 * dma-buf is described by a table, one entry short when it is
 * SERVER_SHORT_DESC_NPAGES long.
 */
static int
test_dma_map(void *UPCIE_UNUSED(arg), int UPCIE_UNUSED(fd), const struct upcie_ipc_dma_map *cmd,
	     uint8_t UPCIE_UNUSED(aspace), enum upcie_ipc_iova_policy UPCIE_UNUSED(policy),
	     uint64_t *iova, uint64_t *desc_offset, uint64_t *UPCIE_UNUSED(cookie))
{
	const uint64_t npages = cmd->size / PAGE_NBYTES;
	struct hostmem_shared_desc *desc;
	size_t offset;

	g_counts.last_dev = cmd->hdr.dev_index;
	g_counts.last_flags = cmd->flags;

	if (cmd->size > SERVER_REFUSE_NBYTES) {
		return -ENOMEM;
	}
	if (!(cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF)) {
		*iova = SERVER_MEMFD_IOVA + ((uint64_t)g_counts.maps << 24);
		*desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;
		g_counts.maps += 1;
		return 0;
	}
	if ((cmd->page_size != PAGE_NBYTES) ||
	    dmamem_heap_alloc(&g_heap, hostmem_shared_desc_nbytes(npages), &offset)) {
		return -EINVAL;
	}

	desc = dmamem_heap_at_va(&g_heap, offset);
	desc->version = HOSTMEM_SHARED_DESC_VERSION;
	desc->kind = HOSTMEM_SHARED_LUT;
	desc->nbytes = cmd->size;
	desc->base_addr = 0;
	desc->gran_shift = 12;
	desc->nphys = (uint32_t)npages - ((npages == SERVER_SHORT_DESC_NPAGES) ? 1 : 0);
	for (uint64_t i = 0; i < npages; ++i) {
		desc->phys[i] = dmabuf_phys(npages, i * PAGE_NBYTES);
	}

	*iova = SERVER_DMABUF_PHYS;
	*desc_offset = offset;
	g_counts.maps += 1;

	return 0;
}

static int
test_dma_unmap(void *UPCIE_UNUSED(arg), const struct upcie_server_map *UPCIE_UNUSED(map))
{
	g_counts.unmaps += 1;

	return 0;
}

static struct upcie_server_map *g_held; ///< The region DOMAIN_HOLD holds, or NULL

static int
test_handle(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	    size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds), uint32_t UPCIE_UNUSED(nfds),
	    int *UPCIE_UNUSED(reply_fds), uint32_t *UPCIE_UNUSED(reply_nfds))
{
	const uint8_t *what = (const uint8_t *)msg + sizeof(*msg);
	struct upcie_ipc_ring_buf buf;
	uint64_t iova;
	int err;

	if (msg->nbytes <= sizeof(*msg)) {
		return (int)msg->nbytes;
	}
	switch (what[0]) {
	case DOMAIN_QUIT:
		g_quit = 1;
		break;
	case DOMAIN_HOLD:
		if (g_held || (msg->nbytes != sizeof(*msg) + 1 + sizeof(buf))) {
			return -EINVAL;
		}
		memcpy(&buf, what + 1, sizeof(buf));
		err = upcie_server_region_get(conn, &buf, UPCIE_IPC_DMA_MAP_FLAG_READ, &iova,
					      &g_held);
		if (err) {
			return err;
		}
		break;
	case DOMAIN_UNHOLD:
		if (g_held) {
			upcie_server_region_put(g_held);
			g_held = NULL;
		}
		break;
	}

	return (int)msg->nbytes;
}

static int
test_status(void *UPCIE_UNUSED(arg), void *buf, size_t nbytes)
{
	if (nbytes < sizeof(g_counts)) {
		return -EMSGSIZE;
	}
	memcpy(buf, &g_counts, sizeof(g_counts));

	return sizeof(g_counts);
}

/**
 * Set up a server and serve until a client sends DOMAIN_QUIT; never returns
 */
static void
serve(const char *path, enum upcie_ipc_iova_policy policy)
{
	const uint32_t ngran = SERVER_HEAP_NBYTES >> SERVER_HEAP_GRAN_SHIFT;
	static struct dmamem dmem;
	struct upcie_server *srv = &g_srv;
	struct hostmem_shared_desc *desc;
	size_t desc_offset = 0;
	uint8_t own;

	if (upcie_server_init(srv)) {
		_exit(2);
	}
	srv->msg_nbytes_max = SERVER_MSG_NBYTES_MAX;

	if (dmamem_from_memfd(&dmem, NULL, SERVER_HEAP_NBYTES, PAGE_NBYTES) ||
	    dmamem_heap_init(&g_heap, &dmem, PAGE_NBYTES) ||
	    dmamem_heap_alloc(&g_heap, hostmem_shared_desc_nbytes(ngran), &desc_offset)) {
		_exit(2);
	}
	desc = dmamem_heap_at_va(&g_heap, desc_offset);
	desc->version = HOSTMEM_SHARED_DESC_VERSION;
	desc->kind = HOSTMEM_SHARED_LUT;
	desc->nbytes = SERVER_HEAP_NBYTES;
	desc->base_addr = 0;
	desc->gran_shift = SERVER_HEAP_GRAN_SHIFT;
	desc->nphys = ngran;
	for (uint32_t i = 0; i < ngran; ++i) {
		desc->phys[i] = heap_phys((uint64_t)i << SERVER_HEAP_GRAN_SHIFT);
	}
	if (policy == UPCIE_IPC_IOVA_POLICY_VA) {
		desc->kind = HOSTMEM_SHARED_ARITHMETIC;
		desc->base_addr = SERVER_HEAP_VA;
		desc->gran_shift = 0;
		desc->nphys = 0;
	}
	srv->heap = &g_heap;
	srv->heap_desc_offset = desc_offset;

	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_NONE;
	srv->aspaces[0].iova_policy = policy;
	snprintf(srv->devs[0].status.bdf, sizeof(srv->devs[0].status.bdf), "0000:00:00.0");
	snprintf(srv->devs[1].status.bdf, sizeof(srv->devs[1].status.bdf), "0000:00:01.0");
	snprintf(srv->devs[2].status.bdf, sizeof(srv->devs[2].status.bdf), "0000:00:02.0");
	snprintf(srv->devs[3].status.bdf, sizeof(srv->devs[3].status.bdf), "0000:00:03.0");
	snprintf(srv->devs[4].status.bdf, sizeof(srv->devs[4].status.bdf), "0000:00:04.0");
	srv->ndevs = 5;
	// Devices 3 and 4 are each in an address space of one kind, without the heap
	if (upcie_server_aspace_add(srv, UPCIE_IPC_ASPACE_KIND_DEVICE, policy, 0, 0, &own) ||
	    upcie_server_dev_aspace(srv, 2, own) ||
	    upcie_server_aspace_add(srv, UPCIE_IPC_ASPACE_KIND_TYPE1, policy, 0, 0, &own) ||
	    upcie_server_dev_aspace(srv, 3, own) ||
	    upcie_server_aspace_add(srv, UPCIE_IPC_ASPACE_KIND_TYPE1, policy, 0, 0, &own) ||
	    upcie_server_dev_aspace(srv, 4, own)) {
		_exit(2);
	}

	srv->ops = (struct upcie_server_aspace_ops){.dma_map = test_dma_map,
						    .dma_unmap = test_dma_unmap};
	srv->domain = (struct upcie_server_domain){
		.name = "upcie-test-mem 1",
		.handle = test_handle,
		.status = test_status,
	};

	if (upcie_server_listen(srv, path)) {
		_exit(2);
	}

	while (!g_quit) {
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 1];
		int n = upcie_server_pollfds(srv, pfds, UPCIE_SERVER_CONNS_MAX + 1);

		if (poll(pfds, n, -1) < 0) {
			_exit(errno == EINTR ? 0 : 3);
		}
		for (int i = 0; i < n; ++i) {
			if (pfds[i].revents &&
			    upcie_server_step(srv, pfds[i].fd, pfds[i].revents)) {
				_exit(4);
			}
		}
	}

	upcie_server_term(srv);
	_exit(0);
}

static struct counts g_seen;

/**
 * Read the server's counts into g_seen
 */
static int
counts_read(struct upcie_ipc_conn *conn)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_status *status;
	size_t status_nbytes;
	int err;

	err = upcie_ipc_conn_status(conn, buf, sizeof(buf), &status, &status_nbytes);
	if (err || (status->domain_nbytes < sizeof(g_seen))) {
		printf("# FAILED: upcie_ipc_conn_status(); err(%d)\n", err);
		return -1;
	}
	memcpy(&g_seen, (uint8_t *)status + status->nbytes, sizeof(g_seen));

	return 0;
}

/**
 * Whether the server's counts moved by maps and unmaps since g_seen was read
 */
static int
counts_moved(struct upcie_ipc_conn *conn, int maps, int unmaps)
{
	struct counts before = g_seen;

	if (counts_read(conn)) {
		return 0;
	}
	if (((g_seen.maps - before.maps) != maps) || ((g_seen.unmaps - before.unmaps) != unmaps)) {
		printf("# FAILED: maps moved by %d, unmaps by %d; expected %d and %d\n",
		       g_seen.maps - before.maps, g_seen.unmaps - before.unmaps, maps, unmaps);
		return 0;
	}

	return 1;
}

static void
mem_close(struct upcie_ipc_conn *conn, struct upcie_ipc_mem *mem);

static int
mem_open_dev(const char *path, uint32_t dev_index, struct upcie_ipc_conn *conn,
	     struct upcie_ipc_mem *mem)
{
	int err;

	err = upcie_ipc_conn_open(conn, path);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_open(); err(%d)\n", err);
		return err;
	}
	err = upcie_ipc_mem_init(mem, conn, PAGE_NBYTES, 0);
	if (err) {
		printf("# FAILED: upcie_ipc_mem_init(); err(%d)\n", err);
		upcie_ipc_conn_close(conn);
		return err;
	}
	err = upcie_ipc_mem_attach(mem, dev_index);
	if (err) {
		printf("# FAILED: upcie_ipc_mem_attach(%u); err(%d)\n", dev_index, err);
		mem_close(conn, mem);
		return err;
	}

	return counts_read(conn);
}

static int
mem_open_at(const char *path, struct upcie_ipc_conn *conn, struct upcie_ipc_mem *mem)
{
	return mem_open_dev(path, 0, conn, mem);
}

static int
mem_open(struct upcie_ipc_conn *conn, struct upcie_ipc_mem *mem)
{
	return mem_open_at(g_path, conn, mem);
}

static void
mem_close(struct upcie_ipc_conn *conn, struct upcie_ipc_mem *mem)
{
	upcie_ipc_mem_term(mem);
	upcie_ipc_conn_close(conn);
}

/**
 * A memfd of nbytes, mapped; NULL on failure
 */
static void *
memfd_map(size_t nbytes, int *fd)
{
	void *buf;

	*fd = memfd_create("upcie-test-mem", MFD_CLOEXEC);
	if ((*fd < 0) || ftruncate(*fd, (off_t)nbytes)) {
		printf("# FAILED: memfd_create(); errno(%d)\n", errno);
		return NULL;
	}
	buf = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
	if (buf == MAP_FAILED) {
		printf("# FAILED: mmap(); errno(%d)\n", errno);
		close(*fd);
		return NULL;
	}

	return buf;
}

static int
registered(struct upcie_ipc_mem *mem, void *vaddr)
{
	return dmamem_registry_contains(&mem->dmem.registry, vaddr, 1);
}

static int
test_heap_translates_through_its_description(void)
{
	const uint64_t offsets[] = {0, 4095, 65536 + 4096 + 5, SERVER_HEAP_NBYTES - 1};
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err;

	if (mem_open(&conn, &mem)) {
		return -1;
	}

	for (size_t i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i) {
		uint64_t iova = dmamem_va_to_iova(&mem.dmem, (uint8_t *)mem.heap + offsets[i]);

		if (iova != heap_phys(offsets[i])) {
			printf("# FAILED: heap offset(0x%" PRIx64 ") at 0x%" PRIx64
			       ", expected 0x%" PRIx64 "\n",
			       offsets[i], iova, heap_phys(offsets[i]));
			goto failed;
		}
	}

	buf = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, PAGE_NBYTES);
	if (!buf) {
		printf("# FAILED: upcie_ipc_mem_heap_alloc(); errno(%d)\n", errno);
		goto failed;
	}
	err = upcie_ipc_mem_register(&mem, buf, PAGE_NBYTES, -1, 0, rw);
	if (err || !counts_moved(&conn, 0, 0)) {
		printf("# FAILED: registering heap memory; err(%d)\n", err);
		goto failed;
	}
	err = upcie_ipc_mem_unregister(&mem, buf);
	if (err || !counts_moved(&conn, 0, 0) || !registered(&mem, buf)) {
		printf("# FAILED: unregistering heap memory; err(%d)\n", err);
		goto failed;
	}
	err = upcie_ipc_mem_unregister(&mem, mem.heap);
	if (err != -EINVAL) {
		printf("# FAILED: unregistering the heap gave err(%d)\n", err);
		goto failed;
	}
	err = upcie_ipc_mem_heap_free(&mem, buf);
	if (err) {
		printf("# FAILED: upcie_ipc_mem_heap_free(); err(%d)\n", err);
		goto failed;
	}

	mem_close(&conn, &mem);
	return 0;

failed:
	mem_close(&conn, &mem);
	return -1;
}

static int
test_memfd_is_mapped_once(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 16 * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf, *half;
	uint64_t iova;
	int err, fd;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}
	half = buf + (nbytes / 2);

	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, rw);
	iova = SERVER_MEMFD_IOVA + ((uint64_t)g_seen.maps << 24);
	if (err || !counts_moved(&conn, 1, 0)) {
		printf("# FAILED: registering the memfd; err(%d)\n", err);
		goto failed;
	}
	if (dmamem_va_to_iova(&mem.dmem, buf + 0x1234) != (iova + 0x1234)) {
		printf("# FAILED: memfd at 0x%" PRIx64 ", expected 0x%" PRIx64 "\n",
		       dmamem_va_to_iova(&mem.dmem, buf + 0x1234), iova + 0x1234);
		goto failed;
	}
	err = upcie_ipc_mem_register(&mem, half, nbytes / 2, fd, nbytes / 2, rw);
	if (err || !counts_moved(&conn, 0, 0)) {
		printf("# FAILED: registering inside the memfd; err(%d)\n", err);
		goto failed;
	}
	err = upcie_ipc_mem_unregister(&mem, buf);
	if (err || !counts_moved(&conn, 0, 0) ||
	    (dmamem_va_to_iova(&mem.dmem, half) != (iova + (nbytes / 2)))) {
		printf("# FAILED: the mapping went with its first registration; err(%d)\n", err);
		goto failed;
	}
	err = upcie_ipc_mem_unregister(&mem, half);
	if (err || !counts_moved(&conn, 0, 1) || registered(&mem, half) ||
	    mem.dmem.registry.lut_phys[(uint64_t)half >> mem.dmem.registry.gran_shift]) {
		printf("# FAILED: the mapping stayed after its last registration; err(%d)\n", err);
		goto failed;
	}

	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return 0;

failed:
	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return -1;
}

static int
test_dmabuf_takes_the_servers_table(void)
{
	const uint32_t flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE |
			       UPCIE_IPC_DMA_MAP_FLAG_DMABUF;
	const size_t npages = 4, nbytes = npages * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}

	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, flags);
	if (err || !counts_moved(&conn, 1, 0)) {
		printf("# FAILED: registering the dma-buf; err(%d)\n", err);
		goto failed;
	}
	for (size_t i = 0; i < npages; ++i) {
		uint64_t offset = (i * PAGE_NBYTES) + 7;
		uint64_t iova = dmamem_va_to_iova(&mem.dmem, buf + offset);

		if (iova != dmabuf_phys(npages, offset)) {
			printf("# FAILED: page(%zu) at 0x%" PRIx64 ", expected 0x%" PRIx64 "\n", i,
			       iova, dmabuf_phys(npages, offset));
			goto failed;
		}
	}
	err = upcie_ipc_mem_unregister(&mem, buf);
	if (err || !counts_moved(&conn, 0, 1)) {
		printf("# FAILED: unregistering the dma-buf; err(%d)\n", err);
		goto failed;
	}

	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return 0;

failed:
	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return -1;
}

static int
test_short_description_is_unmapped(void)
{
	const uint32_t flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE |
			       UPCIE_IPC_DMA_MAP_FLAG_DMABUF;
	const size_t nbytes = SERVER_SHORT_DESC_NPAGES * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd, rc = 0;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}

	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, flags);
	if ((err != -EPROTO) || !counts_moved(&conn, 1, 1) || registered(&mem, buf) || mem.maps) {
		printf("# FAILED: a short description gave err(%d)\n", err);
		rc = -1;
	}

	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return rc;
}

static int
test_refused_map_leaves_nothing(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 2 * SERVER_REFUSE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd, rc = 0;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}

	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, rw);
	if ((err != -ENOMEM) || !counts_moved(&conn, 0, 0) || registered(&mem, buf) || mem.maps) {
		printf("# FAILED: a refused map gave err(%d)\n", err);
		rc = -1;
	}

	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return rc;
}

static int
test_partial_overlap_is_refused(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 16 * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd, rc = 0;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}

	err = upcie_ipc_mem_register(&mem, buf, nbytes / 2, fd, 0, rw);
	if (err || !counts_moved(&conn, 1, 0)) {
		printf("# FAILED: registering the first half; err(%d)\n", err);
		rc = -1;
	}
	err = upcie_ipc_mem_register(&mem, buf + (nbytes / 4), nbytes / 2, fd, nbytes / 4, rw);
	if (!rc && ((err != -EEXIST) || !counts_moved(&conn, 0, 0))) {
		printf("# FAILED: a partial overlap gave err(%d)\n", err);
		rc = -1;
	}

	mem_close(&conn, &mem);
	munmap(buf, nbytes);
	close(fd);
	return rc;
}

static int
test_term_undoes_what_is_left(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 4 * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd, rc = 0;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}

	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, rw);
	if (err || !counts_moved(&conn, 1, 0)) {
		printf("# FAILED: registering the memfd; err(%d)\n", err);
		rc = -1;
	}
	upcie_ipc_mem_term(&mem);
	if (!rc && !counts_moved(&conn, 0, 1)) {
		printf("# FAILED: upcie_ipc_mem_term() left the mapping\n");
		rc = -1;
	}

	upcie_ipc_conn_close(&conn);
	munmap(buf, nbytes);
	close(fd);
	return rc;
}

/**
 * Without an IOMMU and without fd, memory is reported by its physical
 * addresses. A page that was never touched, or only read and so mapped to the
 * shared zero page, is faulted in for writing first and reported by its own
 * frame. Every page is refused when the kernel hides the addresses from this
 * process, which lacks CAP_SYS_ADMIN. With the addresses, the memory
 * translates to them and has a region handle. The server maps nothing either
 * way
 */
static int
test_memory_without_fd_is_reported_by_its_addresses(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 2 * PAGE_NBYTES;
	struct upcie_ipc_ring_buf rb;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint64_t phys[2] = {0}, zero = 0;
	uint8_t *buf;
	int err, rc = -1;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) {
		mem_close(&conn, &mem);
		return -1;
	}

	// The first page is only read, so it maps the shared zero page; the second is untouched
	if (*(volatile uint8_t *)buf || hostmem_pagemap_virt_to_phys(buf, &zero)) {
		printf("# FAILED: hostmem_pagemap_virt_to_phys() of the zero page\n");
		goto out;
	}
	err = upcie_ipc_mem_register(&mem, buf, nbytes, -1, 0, rw);
	if (!zero) {
		if ((err != -EPERM) || registered(&mem, buf)) {
			printf("# FAILED: hidden physical addresses gave err(%d)\n", err);
			goto out;
		}
		printf("# the kernel hides physical addresses; only the refusal is checked\n");
	} else if (err || hostmem_pagemap_virt_to_phys(buf, &phys[0]) ||
		   hostmem_pagemap_virt_to_phys(buf + PAGE_NBYTES, &phys[1]) ||
		   !registered(&mem, buf) || (phys[0] == zero) || (phys[1] == zero) ||
		   (dmamem_va_to_iova(&mem.dmem, buf + 5) != phys[0] + 5) ||
		   (dmamem_va_to_iova(&mem.dmem, buf + PAGE_NBYTES + 5) != phys[1] + 5) ||
		   upcie_ipc_mem_region(&mem, buf, 16, &rb) || !rb.region ||
		   upcie_ipc_mem_unregister(&mem, buf)) {
		printf("# FAILED: memory reported by its addresses; err(%d)\n", err);
		goto out;
	}
	if (!counts_moved(&conn, 0, 0)) {
		goto out;
	}
	rc = 0;
out:
	munmap(buf, nbytes);
	mem_close(&conn, &mem);
	return rc;
}

/**
 * How many times this process maps the heap, by its inode in /proc/self/maps
 */
static int
heap_mappings(struct upcie_ipc_mem *mem)
{
	unsigned long long inode;
	char line[512];
	struct stat st;
	int n = 0;
	FILE *maps;

	if (fstat(mem->heap_fd, &st)) {
		return -1;
	}
	maps = fopen("/proc/self/maps", "r");
	if (!maps) {
		return -1;
	}
	while (fgets(line, sizeof(line), maps)) {
		if ((sscanf(line, "%*s %*s %*s %*s %llu", &inode) == 1) && (inode == st.st_ino)) {
			n += 1;
		}
	}
	fclose(maps);

	return n;
}

/**
 * Whether the heap translates to SERVER_HEAP_VA plus the offset
 */
static int
heap_at_server_va(struct upcie_ipc_mem *mem)
{
	const uint64_t offsets[] = {0, 4095, 65536 + 4096 + 5, SERVER_HEAP_NBYTES - 1};

	for (size_t i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i) {
		uint64_t iova = dmamem_va_to_iova(&mem->dmem, (uint8_t *)mem->heap + offsets[i]);

		if (iova != SERVER_HEAP_VA + offsets[i]) {
			printf("# FAILED: heap offset(0x%" PRIx64 ") at 0x%" PRIx64 "\n",
			       offsets[i], iova);
			return 0;
		}
	}

	return 1;
}

static int
test_heap_is_mapped_at_the_servers_address(void)
{
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	int rc = 0;

	if (mem_open_at(g_va_path, &conn, &mem)) {
		return -1;
	}
	if (((uint64_t)mem.heap != SERVER_HEAP_VA) || (heap_mappings(&mem) != 1)) {
		printf("# FAILED: the heap is at %p, mapped %d times\n", mem.heap,
		       heap_mappings(&mem));
		rc = -1;
	}
	if (!heap_at_server_va(&mem)) {
		rc = -1;
	}

	mem_close(&conn, &mem);
	return rc;
}

/**
 * A registration maps for the device the memory was set up for, and requests
 * name it, and heap memory, by region handle
 */
static int
test_registrations_name_their_device_and_region(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 4 * PAGE_NBYTES;
	struct upcie_ipc_ring_buf named = {0};
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	void *heap_buf;
	int err, fd, rc = -1;

	if (mem_open_dev(g_path, 1, &conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}
	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, rw | UPCIE_IPC_MEM_FLAG_REGION);
	if (err || !counts_moved(&conn, 1, 0) || (g_seen.last_dev != 1) ||
	    (g_seen.last_flags & UPCIE_IPC_MEM_FLAG_REGION)) {
		printf("# FAILED: register for device 1; err(%d) dev(%u) flags(0x%x)\n", err,
		       g_seen.last_dev, g_seen.last_flags);
		goto out;
	}
	err = upcie_ipc_mem_region(&mem, buf + PAGE_NBYTES, PAGE_NBYTES, &named);
	if (err || !named.region || (named.offset != PAGE_NBYTES) ||
	    (named.nbytes != PAGE_NBYTES) ||
	    (upcie_ipc_mem_region(&mem, buf + PAGE_NBYTES, nbytes, &named) != -ENOENT)) {
		printf("# FAILED: the region of a registration; err(%d)\n", err);
		goto out;
	}
	heap_buf = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0);
	if (!heap_buf || upcie_ipc_mem_region(&mem, heap_buf, PAGE_NBYTES, &named) ||
	    !named.region || upcie_ipc_mem_heap_free(&mem, heap_buf)) {
		printf("# FAILED: the region of a heap allocation; errno(%d)\n", errno);
		goto out;
	}
	if (upcie_ipc_mem_unregister(&mem, buf)) {
		goto out;
	}
	rc = 0;
out:
	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return rc;
}

/**
 * Two devices in one address space share the heap and the registrations,
 * which outlive the device they were made through; a device in another
 * address space is refused
 */
static int
test_devices_share_the_heap_and_registrations(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	const size_t nbytes = 4 * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	void *heap;
	uint8_t *buf;
	int err, fd, rc = -1;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}
	heap = mem.heap;

	err = upcie_ipc_mem_attach(&mem, 1);
	if (err || (mem.heap != heap) || (mem.ndevs != 2) || upcie_ipc_mem_attach(&mem, 1) ||
	    (mem.ndevs != 2)) {
		printf("# FAILED: a second device; err(%d) ndevs(%u)\n", err, mem.ndevs);
		goto out;
	}
	err = upcie_ipc_mem_detach(&mem, 0);
	if (err || (upcie_ipc_mem_detach(&mem, 0) != -ENOENT)) {
		printf("# FAILED: detaching the first device; err(%d)\n", err);
		goto out;
	}
	if (dmamem_va_to_iova(&mem.dmem, heap) != heap_phys(0)) {
		printf("# FAILED: the heap went with the first device\n");
		goto out;
	}
	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, rw);
	if (err || !counts_moved(&conn, 1, 0) || (g_seen.last_dev != 1)) {
		printf("# FAILED: registering after the first device; err(%d) dev(%u)\n", err,
		       g_seen.last_dev);
		goto out;
	}
	err = upcie_ipc_mem_attach(&mem, 2);
	if ((err != -EXDEV) || (mem.ndevs != 1)) {
		printf("# FAILED: a device in another address space; err(%d) ndevs(%u)\n", err,
		       mem.ndevs);
		goto out;
	}
	if (upcie_ipc_mem_unregister(&mem, buf) || !counts_moved(&conn, 0, 1)) {
		goto out;
	}
	rc = 0;
out:
	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return rc;
}

/**
 * Two address spaces that differ only in which they are are told apart
 */
static int
test_a_device_in_another_address_space_of_one_kind_is_refused(void)
{
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint32_t ndevs;
	int err;

	if (mem_open_dev(g_path, 3, &conn, &mem)) {
		return -1;
	}
	err = upcie_ipc_mem_attach(&mem, 4);
	ndevs = mem.ndevs;
	mem_close(&conn, &mem);
	if ((err != -EXDEV) || (ndevs != 1)) {
		printf("# FAILED: devices 3 and 4; err(%d) ndevs(%u)\n", err, ndevs);
		return -1;
	}
	return 0;
}

/**
 * Nothing is registered before a device is attached, as no request can name one
 */
static int
test_register_needs_a_device(void)
{
	const uint32_t rw = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd;

	if (upcie_ipc_conn_open(&conn, g_path)) {
		return -1;
	}
	if (upcie_ipc_mem_init(&mem, &conn, PAGE_NBYTES, 0)) {
		upcie_ipc_conn_close(&conn);
		return -1;
	}
	buf = memfd_map(PAGE_NBYTES, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}
	err = upcie_ipc_mem_register(&mem, buf, PAGE_NBYTES, fd, 0, rw);
	if (err != -ENODEV) {
		printf("# FAILED: registering without a device; err(%d)\n", err);
	}
	munmap(buf, PAGE_NBYTES);
	close(fd);
	mem_close(&conn, &mem);

	return (err == -ENODEV) ? 0 : -1;
}

/**
 * Under UPCIE_IPC_IOVA_POLICY_VA a dma-buf goes at an IOVA of the server's
 * choosing, so that the server can map it for more than one device
 */
static int
test_a_dmabuf_goes_where_the_server_puts_it(void)
{
	const uint32_t flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE |
			       UPCIE_IPC_DMA_MAP_FLAG_DMABUF;
	const size_t nbytes = 4 * PAGE_NBYTES;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *buf;
	int err, fd, rc = 0;

	if (mem_open_at(g_va_path, &conn, &mem)) {
		return -1;
	}
	buf = memfd_map(nbytes, &fd);
	if (!buf) {
		mem_close(&conn, &mem);
		return -1;
	}
	err = upcie_ipc_mem_register(&mem, buf, nbytes, fd, 0, flags);
	if (err || !counts_moved(&conn, 1, 0) ||
	    !(g_seen.last_flags & UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA) ||
	    (dmamem_va_to_iova(&mem.dmem, buf) != dmabuf_phys(4, 0))) {
		printf("# FAILED: a dma-buf under VA; err(%d) flags(0x%x)\n", err,
		       g_seen.last_flags);
		rc = -1;
	}
	if (!err && upcie_ipc_mem_unregister(&mem, buf)) {
		rc = -1;
	}
	munmap(buf, nbytes);
	close(fd);
	mem_close(&conn, &mem);
	return rc;
}

static int
test_heap_stays_when_the_address_is_taken(void)
{
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	void *taken;
	int rc = 0;

	taken = mmap((void *)SERVER_HEAP_VA, PAGE_NBYTES, PROT_READ,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if ((uint64_t)taken != SERVER_HEAP_VA) {
		printf("# FAILED: mmap(SERVER_HEAP_VA); errno(%d)\n", errno);
		return -1;
	}
	if (mem_open_at(g_va_path, &conn, &mem)) {
		munmap(taken, PAGE_NBYTES);
		return -1;
	}
	if (!mem.heap || (mem.heap == taken) || (heap_mappings(&mem) != 1)) {
		printf("# FAILED: the heap is at %p, mapped %d times\n", mem.heap,
		       heap_mappings(&mem));
		rc = -1;
	}
	if (!heap_at_server_va(&mem)) {
		rc = -1;
	}

	mem_close(&conn, &mem);
	munmap(taken, PAGE_NBYTES);
	return rc;
}

/**
 * Fork a server at path, and wait for its socket
 */
static pid_t
server_start(const char *path, enum upcie_ipc_iova_policy policy)
{
	pid_t pid = fork();

	assert(pid >= 0);
	if (!pid) {
		serve(path, policy);
	}
	for (int i = 0; (i < 1000) && access(path, F_OK); ++i) {
		usleep(1000);
	}

	return pid;
}

/**
 * Send DOMAIN_QUIT to the server at path, and reap it
 *
 * @return 0 when it exited cleanly
 */
static int
server_stop(const char *path, pid_t pid)
{
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;
	struct upcie_ipc_conn conn = {.sock = -1};
	int status = 0;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_QUIT;
	if (upcie_ipc_conn_open(&conn, path) ||
	    upcie_ipc_conn_request(&conn, msg, sizeof(cmd), NULL, 0, NULL, NULL)) {
		kill(pid, SIGTERM);
	}
	upcie_ipc_conn_close(&conn);
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("# FAILED: the server at %s exited with status(0x%x)\n", path, status);
		return -1;
	}

	return 0;
}

/**
 * The bytes of the server's heap that are allocated, or UINT64_MAX
 */
static uint64_t
heap_used(struct upcie_ipc_conn *conn)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	const struct upcie_ipc_status_aspace *aspace;
	struct upcie_ipc_status *status;
	size_t status_nbytes;

	if (upcie_ipc_conn_status(conn, buf, sizeof(buf), &status, &status_nbytes) ||
	    !status->naspaces) {
		return UINT64_MAX;
	}
	aspace = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_ASPACE, 0);

	return aspace->heap_used;
}

/**
 * Small allocations are carved from chunks of the heap, so a client holds more
 * of them than the server's limit of regions; they translate and are named by
 * the chunk's region. A large allocation, and a small one where the server has
 * no whole chunk left, is a chunk of its own size. An empty chunk goes back,
 * except the only whole one.
 */
static int
test_heap_allocations_are_carved_from_chunks(void)
{
	enum { NBUFS_MAX = 4096 };
	const uint64_t chunk = UPCIE_IPC_MEM_CHUNK_NBYTES;
	const int per_chunk = (int)(chunk / PAGE_NBYTES);
	struct upcie_ipc_ring_buf named[2];
	static uint8_t *bufs[NBUFS_MAX];
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *large = NULL;
	int nbufs = 0, rc = -1;
	uint64_t base;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	// What the server holds of its heap for itself
	base = heap_used(&conn);

	for (; nbufs < per_chunk + 1; ++nbufs) {
		bufs[nbufs] = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0);
		if (!bufs[nbufs]) {
			printf("# FAILED: allocation %d; errno(%d)\n", nbufs, errno);
			goto out;
		}
	}
	if (heap_used(&conn) != base + 2 * chunk) {
		printf("# FAILED: %d pages took %" PRIu64 " bytes of the heap\n", nbufs,
		       heap_used(&conn));
		goto out;
	}
	for (int i = 0; i < 2; ++i) {
		uint8_t *b = bufs[i * (nbufs - 1)];

		if (dmamem_va_to_iova(&mem.dmem, b + 5) !=
		    heap_phys((uint64_t)(b - (uint8_t *)mem.heap)) + 5) {
			printf("# FAILED: a carved buffer translates wrongly\n");
			goto out;
		}
		if (upcie_ipc_mem_region(&mem, b, PAGE_NBYTES, &named[i]) || !named[i].region) {
			printf("# FAILED: a carved buffer has no region\n");
			goto out;
		}
	}
	if ((named[0].region == named[1].region) ||
	    upcie_ipc_mem_region(&mem, bufs[1], PAGE_NBYTES, &named[1]) ||
	    (named[1].region != named[0].region) ||
	    (named[1].offset != named[0].offset + PAGE_NBYTES)) {
		printf("# FAILED: buffers of one chunk are not named by its region\n");
		goto out;
	}

	while (nbufs) {
		if (upcie_ipc_mem_heap_free(&mem, bufs[--nbufs])) {
			goto out;
		}
	}
	if (heap_used(&conn) != base + chunk) {
		printf("# FAILED: emptied, the chunks hold %" PRIu64 " bytes\n", heap_used(&conn));
		goto out;
	}

	large = upcie_ipc_mem_heap_alloc(&mem, chunk / 2 + PAGE_NBYTES, 0);
	if (!large || (heap_used(&conn) != base + chunk + chunk / 2 + PAGE_NBYTES)) {
		printf("# FAILED: a large allocation; errno(%d)\n", errno);
		goto out;
	}
	for (; nbufs < NBUFS_MAX; ++nbufs) {
		bufs[nbufs] = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0);
		if (!bufs[nbufs]) {
			break;
		}
	}
	// The whole chunks, and the pages beside the large allocation
	if (nbufs != (int)((SERVER_HEAP_NBYTES - base - chunk / 2) / PAGE_NBYTES) - 1) {
		printf("# FAILED: the heap held %d pages beside a large allocation\n", nbufs);
		goto out;
	}
	rc = 0;
out:
	while (nbufs) {
		upcie_ipc_mem_heap_free(&mem, bufs[--nbufs]);
	}
	if (large) {
		upcie_ipc_mem_heap_free(&mem, large);
	}
	mem_close(&conn, &mem);
	return rc;
}

/**
 * An allocation is aligned in the heap, also when a chunk of its own size,
 * which the server placed at a page, has been freed before it
 */
static int
test_an_allocation_is_aligned_in_the_heap(void)
{
	const uint64_t chunk = UPCIE_IPC_MEM_CHUNK_NBYTES, align = 65536;
	uint8_t *large = NULL, *bufs[2] = {NULL, NULL};
	uint64_t raw = 0, region;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	int rc = -1;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	// A page the client holds outside its chunks moves the next chunk off a chunk boundary
	if (upcie_ipc_conn_heap_alloc(&conn, PAGE_NBYTES, 0, &raw, &region)) {
		goto out;
	}
	large = upcie_ipc_mem_heap_alloc(&mem, chunk, 0);
	if (!large || upcie_ipc_mem_heap_free(&mem, large)) {
		printf("# FAILED: a chunk-sized allocation; errno(%d)\n", errno);
		goto out;
	}
	large = NULL;
	bufs[0] = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, align);
	bufs[1] = upcie_ipc_mem_heap_alloc(&mem, chunk, align);
	for (int i = 0; i < 2; ++i) {
		if (!bufs[i]) {
			printf("# FAILED: allocation %d; errno(%d)\n", i, errno);
			goto out;
		}
		if ((uint64_t)(bufs[i] - (uint8_t *)mem.heap) % align) {
			printf("# FAILED: allocation %d at heap offset 0x%" PRIx64 "\n", i,
			       (uint64_t)(bufs[i] - (uint8_t *)mem.heap));
			goto out;
		}
	}
	rc = 0;
out:
	for (int i = 0; i < 2; ++i) {
		if (bufs[i]) {
			upcie_ipc_mem_heap_free(&mem, bufs[i]);
		}
	}
	if (large) {
		upcie_ipc_mem_heap_free(&mem, large);
	}
	upcie_ipc_conn_heap_free(&conn, raw);
	mem_close(&conn, &mem);
	return rc;
}

/**
 * A chunk goes back once every allocation carved from it is freed, also when
 * it is not the only chunk, and so does a chunk-sized allocation that is the
 * only chunk; upcie_ipc_mem_term() gives back the chunks still held; and an
 * attachment without the heap allocates nothing
 */
static int
test_chunks_go_back_when_emptied_and_at_term(void)
{
	enum { NBUFS_MAX = 1024 };
	const uint64_t chunk = UPCIE_IPC_MEM_CHUNK_NBYTES;
	const int per_chunk = (int)(chunk / PAGE_NBYTES);
	static uint8_t *bufs[NBUFS_MAX];
	struct upcie_ipc_conn conn, other;
	struct upcie_ipc_mem mem;
	uint64_t base;

	if (mem_open_dev(g_path, 3, &conn, &mem)) {
		return -1;
	}
	errno = 0;
	if (upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0) || (errno != EOPNOTSUPP)) {
		printf("# FAILED: allocation without the heap; errno(%d)\n", errno);
		mem_close(&conn, &mem);
		return -1;
	}
	mem_close(&conn, &mem);

	if (upcie_ipc_conn_open(&other, g_path)) {
		return -1;
	}
	if (mem_open(&conn, &mem)) {
		upcie_ipc_conn_close(&other);
		return -1;
	}
	base = heap_used(&other);
	// A chunk-sized allocation is a chunk of its own, which nothing is carved from
	bufs[0] = upcie_ipc_mem_heap_alloc(&mem, chunk, 0);
	if (!bufs[0] || upcie_ipc_mem_heap_free(&mem, bufs[0]) || (heap_used(&other) != base)) {
		printf("# FAILED: a freed chunk-sized allocation left %" PRIu64 " bytes held\n",
		       heap_used(&other) - base);
		goto failed;
	}
	for (int i = 0; i < per_chunk + 1; ++i) {
		bufs[i] = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0);
		if (!bufs[i]) {
			printf("# FAILED: allocation %d; errno(%d)\n", i, errno);
			goto failed;
		}
	}
	// The first chunk is full, so the last page is in a second chunk
	for (int i = 0; i < per_chunk; ++i) {
		if (upcie_ipc_mem_heap_free(&mem, bufs[i])) {
			goto failed;
		}
	}
	if (heap_used(&other) != base + chunk) {
		printf("# FAILED: the emptied chunk left %" PRIu64 " bytes held\n",
		       heap_used(&other) - base);
		goto failed;
	}
	upcie_ipc_mem_term(&mem);
	if (heap_used(&other) != base) {
		printf("# FAILED: after term, %" PRIu64 " bytes held\n", heap_used(&other) - base);
		upcie_ipc_conn_close(&conn);
		upcie_ipc_conn_close(&other);
		return -1;
	}
	upcie_ipc_conn_close(&conn);
	upcie_ipc_conn_close(&other);
	return 0;

failed:
	mem_close(&conn, &mem);
	upcie_ipc_conn_close(&other);
	return -1;
}

static int
domain_say(struct upcie_ipc_conn *conn, uint8_t what, const struct upcie_ipc_ring_buf *buf)
{
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1 + sizeof(*buf)] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = buf ? sizeof(cmd) : sizeof(*msg) + 1;
	cmd[sizeof(*msg)] = what;
	if (buf) {
		memcpy(&cmd[sizeof(*msg) + 1], buf, sizeof(*buf));
	}
	return upcie_ipc_conn_request(conn, msg, sizeof(cmd), NULL, 0, NULL, NULL);
}

/**
 * A chunk the server does not take back, as the domain holds it, stays with
 * its allocation, which a later free gives back
 */
static int
test_a_refused_chunk_stays_allocated(void)
{
	const uint64_t chunk = UPCIE_IPC_MEM_CHUNK_NBYTES;
	struct upcie_ipc_ring_buf named;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	uint8_t *small, *large = NULL;
	uint64_t used;
	int err, rc = -1;

	if (mem_open(&conn, &mem)) {
		return -1;
	}
	small = upcie_ipc_mem_heap_alloc(&mem, PAGE_NBYTES, 0);
	large = small ? upcie_ipc_mem_heap_alloc(&mem, chunk, 0) : NULL;
	if (!large || upcie_ipc_mem_region(&mem, large, PAGE_NBYTES, &named) ||
	    domain_say(&conn, DOMAIN_HOLD, &named)) {
		printf("# FAILED: allocating and holding a chunk; errno(%d)\n", errno);
		goto out;
	}
	used = heap_used(&conn);
	err = upcie_ipc_mem_heap_free(&mem, large);
	if ((err != -EBUSY) || (heap_used(&conn) != used)) {
		printf("# FAILED: free of a held chunk; err(%d)\n", err);
		goto out;
	}
	if (domain_say(&conn, DOMAIN_UNHOLD, NULL)) {
		goto out;
	}
	err = upcie_ipc_mem_heap_free(&mem, large);
	large = NULL;
	if (err || (heap_used(&conn) != used - chunk)) {
		printf("# FAILED: free after the hold; err(%d)\n", err);
		goto out;
	}
	rc = 0;
out:
	domain_say(&conn, DOMAIN_UNHOLD, NULL);
	if (large) {
		upcie_ipc_mem_heap_free(&mem, large);
	}
	if (small) {
		upcie_ipc_mem_heap_free(&mem, small);
	}
	mem_close(&conn, &mem);
	return rc;
}

/**
 * The server seals the heap's memfd before it passes it, so that no client can
 * change its size, and refuses to pass a heap it cannot seal
 */
static int
test_the_heap_is_passed_sealed(void)
{
	const int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	static struct upcie_server srv;
	struct dmamem_heap heap = {0};
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	struct dmamem dmem;
	int heap_fd, aspace_fd, err, ret = -1;

	// A memfd that takes the seals, one made without MFD_ALLOW_SEALING, and a file that
	// is no memfd, where F_GET_SEALS fails
	for (int c = 0; c < 3; ++c) {
		const char *const dirs[] = {".", "/var/tmp"};
		int sealable = (c == 0), fd = -1;

		if (c < 2) {
			fd = memfd_create("upcie-test-heap",
					  MFD_CLOEXEC | (sealable ? MFD_ALLOW_SEALING : 0));
		}
		for (size_t i = 0; (c == 2) && (i < 2) && (fd < 0); ++i) {
			fd = open(dirs[i], O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
			if ((fd >= 0) && (fcntl(fd, F_GET_SEALS) >= 0)) {
				close(fd);
				fd = -1;
			}
		}
		if ((c == 2) && (fd < 0)) {
			printf("# SKIP: no file system without seals for a file that is no "
			       "memfd\n");
			break;
		}
		assert((fd >= 0) && !ftruncate(fd, PAGE_NBYTES));
		assert(!dmamem_from_memfd_fd(&dmem, fd, PAGE_NBYTES) && !upcie_server_init(&srv));
		heap.dmem = &dmem;
		srv.heap = &heap;
		srv.aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_NONE;
		srv.aspace_flags[0] = UPCIE_SERVER_ASPACE_HEAP;
		snprintf(srv.devs[0].status.bdf, sizeof(srv.devs[0].status.bdf), "0000:00:00.0");
		srv.ndevs = 1;
		if (upcie_server_connect_local(&srv, &conn, 0)) {
			goto out;
		}
		heap_fd = aspace_fd = -1;
		err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
		if (sealable && (err || (heap_fd < 0) || !ftruncate(heap_fd, 0) ||
				 ((fcntl(heap_fd, F_GET_SEALS) & seals) != seals))) {
			printf("# FAILED: a sealable heap; err(%d) heap_fd(%d)\n", err, heap_fd);
			goto out;
		}
		if (!sealable && ((err != -EPERM) || (heap_fd >= 0))) {
			printf("# FAILED: a heap that cannot be sealed, %d; err(%d)\n", c, err);
			goto out;
		}
		if (heap_fd >= 0) {
			close(heap_fd);
		}
		upcie_server_disconnect_local(&srv, &conn);
		upcie_server_term(&srv);
		close(fd);
	}
	return 0;
out:
	upcie_server_disconnect_local(&srv, &conn);
	upcie_server_term(&srv);
	return ret;
}

/**
 * A client maps no heap whose memfd is shorter than the reply says, or could
 * shrink or grow under it, and maps one that is neither
 */
static int
test_a_heap_that_could_fault_is_not_mapped(void)
{
	const int both = F_SEAL_SHRINK | F_SEAL_GROW;
	const struct {
		const char *name;
		uint64_t heap_nbytes;
		int seals, want;
	} cases[] = {
		{"shorter than heap_nbytes", 2 * PAGE_NBYTES, both, -EPROTO},
		{"without F_SEAL_SHRINK", PAGE_NBYTES, F_SEAL_GROW, -EPROTO},
		{"without F_SEAL_GROW", PAGE_NBYTES, F_SEAL_SHRINK, -EPROTO},
		{"sealed and as long as heap_nbytes", PAGE_NBYTES, both, 0},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int fd = memfd_create("upcie-test-heap", MFD_CLOEXEC | MFD_ALLOW_SEALING), err;
		struct hostmem_shared_desc desc;
		struct upcie_ipc_mem mem;

		hostmem_shared_desc_fill_arithmetic(&desc, cases[i].heap_nbytes, 0);
		assert((fd >= 0) && !ftruncate(fd, PAGE_NBYTES) &&
		       (pwrite(fd, &desc, sizeof(desc), 0) == sizeof(desc)) &&
		       !fcntl(fd, F_ADD_SEALS, cases[i].seals));
		assert(!upcie_ipc_mem_init(&mem, NULL, PAGE_NBYTES, 0));
		mem.heap_fd = fd;
		mem.attach.heap_nbytes = cases[i].heap_nbytes;
		mem.attach.iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
		err = upcie_ipc_mem_heap_map(&mem);
		if ((err != cases[i].want) || (!err != !!mem.heap)) {
			printf("# FAILED: a heap %s; err(%d)\n", cases[i].name, err);
			upcie_ipc_mem_term(&mem);
			return -1;
		}
		upcie_ipc_mem_term(&mem);
	}

	// A file that is no memfd has no seals, and F_GET_SEALS fails for it; on tmpfs it
	// has F_SEAL_SEAL alone
	{
		const char *const dirs[] = {".", "/var/tmp"};
		struct hostmem_shared_desc desc;
		struct upcie_ipc_mem mem;
		int fd = -1, err;

		for (size_t i = 0; (i < 2) && (fd < 0); ++i) {
			fd = open(dirs[i], O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
			if ((fd >= 0) && (fcntl(fd, F_GET_SEALS) >= 0)) {
				close(fd);
				fd = -1;
			}
		}
		if (fd < 0) {
			printf("# SKIP: no file system without seals for a file that is no "
			       "memfd\n");
			return 0;
		}
		hostmem_shared_desc_fill_arithmetic(&desc, PAGE_NBYTES, 0);
		assert(!ftruncate(fd, PAGE_NBYTES) &&
		       (pwrite(fd, &desc, sizeof(desc), 0) == sizeof(desc)) &&
		       !upcie_ipc_mem_init(&mem, NULL, PAGE_NBYTES, 0));
		mem.heap_fd = fd;
		mem.attach.heap_nbytes = PAGE_NBYTES;
		mem.attach.iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
		err = upcie_ipc_mem_heap_map(&mem);
		upcie_ipc_mem_term(&mem);
		if (err != -EPROTO) {
			printf("# FAILED: a heap that is no memfd; err(%d)\n", err);
			return -1;
		}
	}

	return 0;
}

/**
 * The description of memory is read from the shared heap once: what another
 * client writes there after the check changes nothing of the copy
 */
static int
test_a_description_is_read_once(void)
{
	static uint64_t heap[512];
	struct hostmem_shared_desc *shared = (void *)heap, *copy;
	struct upcie_ipc_mem mem = {0};

	shared->version = HOSTMEM_SHARED_DESC_VERSION;
	shared->kind = HOSTMEM_SHARED_LUT;
	shared->nbytes = 4 * 4096;
	shared->gran_shift = 12;
	shared->nphys = 4;
	for (uint32_t i = 0; i < 4; ++i) {
		shared->phys[i] = 0x100000 + i * 0x10000;
	}
	mem.heap = heap;
	mem.attach.heap_nbytes = sizeof(heap);

	copy = upcie_ipc_mem_desc_copy(&mem, 0, 2 * 4096);
	if (!copy) {
		printf("# FAILED: upcie_ipc_mem_desc_copy(); errno(%d)\n", errno);
		return -1;
	}
	shared->gran_shift = 0;
	shared->nphys = 512;
	shared->phys[1] = 0;
	if ((copy->gran_shift != 12) || (copy->nphys != 2) || (copy->nbytes != 2 * 4096) ||
	    (copy->phys[0] != 0x100000) || (copy->phys[1] != 0x110000)) {
		printf("# FAILED: the copy changed with the heap; gran_shift(%u) nphys(%u)\n",
		       copy->gran_shift, copy->nphys);
		free(copy);
		return -1;
	}
	free(copy);

	errno = 0;
	if (upcie_ipc_mem_desc_copy(&mem, 0, 2 * 4096) || (errno != EPROTO)) {
		printf("# FAILED: a description with gran_shift 0 was copied\n");
		return -1;
	}
	for (uint32_t kind = 0; kind <= 3; kind += 3) {
		shared->kind = kind;
		errno = 0;
		if (upcie_ipc_mem_desc_copy(&mem, 0, 2 * 4096) || (errno != EPROTO)) {
			printf("# FAILED: a description of kind %u was copied\n", kind);
			return -1;
		}
	}

	// Each description below is good but for the one field the case names
	for (int i = 0; i < 5; ++i) {
		static const char *const what[] = {
			"a version of its own",
			"fewer bytes than asked for",
			"gran_shift 64",
			"an offset not a multiple of 8",
			"more entries than the heap holds",
		};
		uint64_t offset = (i == 3) ? 4 : ((i == 4) ? sizeof(heap) - sizeof(*shared) : 0);
		struct hostmem_shared_desc desc = {
			.version = HOSTMEM_SHARED_DESC_VERSION,
			.kind = HOSTMEM_SHARED_LUT,
			.nbytes = 4 * 4096,
			.gran_shift = 12,
			.nphys = 4,
		};

		memset(heap, 0, sizeof(heap));
		desc.version += (i == 0);
		desc.nbytes = (i == 1) ? 4096 : desc.nbytes;
		desc.gran_shift = (i == 2) ? 64 : desc.gran_shift;
		desc.nphys = (i == 2) ? 8 : desc.nphys;
		memcpy((uint8_t *)heap + offset, &desc, sizeof(desc));
		errno = 0;
		copy = upcie_ipc_mem_desc_copy(&mem, offset, (i == 2) ? 8 : 2 * 4096);
		if (copy || (errno != EPROTO)) {
			printf("# FAILED: a description with %s was copied\n", what[i]);
			free(copy);
			return -1;
		}
	}

	return 0;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"heap_translates_through_its_description",
		 test_heap_translates_through_its_description},
		{"memfd_is_mapped_once", test_memfd_is_mapped_once},
		{"dmabuf_takes_the_servers_table", test_dmabuf_takes_the_servers_table},
		{"short_description_is_unmapped", test_short_description_is_unmapped},
		{"refused_map_leaves_nothing", test_refused_map_leaves_nothing},
		{"partial_overlap_is_refused", test_partial_overlap_is_refused},
		{"term_undoes_what_is_left", test_term_undoes_what_is_left},
		{"memory_without_fd_is_reported_by_its_addresses",
		 test_memory_without_fd_is_reported_by_its_addresses},
		{"heap_is_mapped_at_the_servers_address",
		 test_heap_is_mapped_at_the_servers_address},
		{"heap_stays_when_the_address_is_taken",
		 test_heap_stays_when_the_address_is_taken},
		{"registrations_name_their_device_and_region",
		 test_registrations_name_their_device_and_region},
		{"a_dmabuf_goes_where_the_server_puts_it",
		 test_a_dmabuf_goes_where_the_server_puts_it},
		{"devices_share_the_heap_and_registrations",
		 test_devices_share_the_heap_and_registrations},
		{"a_device_in_another_address_space_of_one_kind_is_refused",
		 test_a_device_in_another_address_space_of_one_kind_is_refused},
		{"register_needs_a_device", test_register_needs_a_device},
		{"a_refused_chunk_stays_allocated", test_a_refused_chunk_stays_allocated},
		{"heap_allocations_are_carved_from_chunks",
		 test_heap_allocations_are_carved_from_chunks},
		{"an_allocation_is_aligned_in_the_heap",
		 test_an_allocation_is_aligned_in_the_heap},
		{"chunks_go_back_when_emptied_and_at_term",
		 test_chunks_go_back_when_emptied_and_at_term},
		{"the_heap_is_passed_sealed", test_the_heap_is_passed_sealed},
		{"a_heap_that_could_fault_is_not_mapped",
		 test_a_heap_that_could_fault_is_not_mapped},
		{"a_description_is_read_once", test_a_description_is_read_once},
	};
	char dir[] = "/tmp/upcie-test-ipc-mem-XXXXXX";
	int nfailed = 0;
	pid_t pid, va_pid;

	assert(mkdtemp(dir));
	snprintf(g_path, sizeof(g_path), "%s/server.sock", dir);
	snprintf(g_va_path, sizeof(g_va_path), "%s/server-va.sock", dir);

	pid = server_start(g_path, UPCIE_IPC_IOVA_POLICY_PHYS);
	va_pid = server_start(g_va_path, UPCIE_IPC_IOVA_POLICY_VA);

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int err = tests[i].fn();

		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		nfailed += err ? 1 : 0;
	}

	nfailed += server_stop(g_path, pid) ? 1 : 0;
	nfailed += server_stop(g_va_path, va_pid) ? 1 : 0;
	rmdir(dir);

	return nfailed ? 1 : 0;
}
