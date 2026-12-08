// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Name and hold the mappings a client reports
 * ===========================================
 *
 * A reported mapping gets a region handle, which the domain holds as it holds
 * a DMA_MAP mapping, and a held one is not removed. In an address space
 * without an IOMMU the client reports physical addresses, which the server
 * keeps and translates a held range by. The server runs in the test's own
 * process, with its client connected by upcie_server_connect_local(), and its
 * device is a uio device with no hardware behind it.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>

#define RW (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE)

struct report_test {
	struct upcie_server srv;
	struct upcie_device dev;
	uint32_t unmaps;
};

static struct report_test g_rt;

static int
rt_dma_unmap(void *arg, const struct upcie_server_map *UPCIE_UNUSED(map))
{
	((struct report_test *)arg)->unmaps += 1;

	return 0;
}

/**
 * Start a server whose device is in an address space of kind, attach a client
 * to it, and return the client's connection on the server's side
 */
static struct upcie_server_conn *
rt_open(struct report_test *rt, struct upcie_ipc_conn *conn, enum upcie_ipc_aspace_kind kind)
{
	struct upcie_ipc_attach attach;
	int heap_fd, aspace_fd, err;

	memset(rt, 0, sizeof(*rt));
	if (upcie_server_init(&rt->srv)) {
		return NULL;
	}
	rt->srv.aspaces[0].kind = kind;
	rt->srv.aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
	if (kind != UPCIE_IPC_ASPACE_KIND_NONE) {
		rt->srv.aspace_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	}
	rt->srv.ops = (struct upcie_server_aspace_ops){.dma_unmap = rt_dma_unmap, .arg = rt};
	rt->srv.domain = (struct upcie_server_domain){.name = "report 1"};
	rt->dev.backend = UPCIE_IPC_BACKEND_UIO;
	snprintf(rt->dev.func.bdf, sizeof(rt->dev.func.bdf), "0000:00:00.0");

	if ((upcie_server_dev_add(&rt->srv, &rt->dev) != 0) ||
	    upcie_server_connect_local(&rt->srv, conn, 0)) {
		printf("# FAILED: the server and its client\n");
		upcie_server_term(&rt->srv);
		return NULL;
	}
	err = upcie_ipc_conn_attach(conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_attach(); err(%d)\n", err);
		upcie_server_disconnect_local(&rt->srv, conn);
		upcie_server_term(&rt->srv);
		return NULL;
	}
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (rt->srv.conns[i].sock >= 0) {
			return &rt->srv.conns[i];
		}
	}

	return NULL;
}

static void
rt_close(struct report_test *rt, struct upcie_ipc_conn *conn)
{
	upcie_server_disconnect_local(&rt->srv, conn);
	if (rt->srv.aspace_fd >= 0) {
		close(rt->srv.aspace_fd);
		rt->srv.aspace_fd = -1;
	}
	upcie_server_term(&rt->srv);
}

/**
 * A report by physical addresses, with room for them after it
 */
struct paged_report {
	struct upcie_ipc_map_report rep;
	uint64_t pages[4];
};

static int
report_pages(struct upcie_ipc_conn *conn, struct paged_report *pr, uint64_t nbytes,
	     uint64_t page_nbytes, const uint64_t *pages, uint32_t npages, uint32_t kind)
{
	memset(pr, 0, sizeof(*pr));
	pr->rep.nbytes = nbytes;
	pr->rep.kind = kind;
	pr->rep.npages = npages;
	pr->rep.page_nbytes = page_nbytes;
	memcpy(pr->pages, pages, npages * sizeof(*pages));

	return upcie_ipc_conn_map_report(conn, &pr->rep);
}



/**
 * A report by physical addresses is checked, and only made where there is no
 * IOMMU, as a report by IOVA only where there is one
 */
static int
test_reports_are_checked(void)
{
	const uint64_t good[2] = {0x200000, 0x300000};
	const uint64_t unaligned[2] = {0x200000, 0x300800};
	const uint64_t zero[2] = {0x200000, 0};
	const uint64_t wraps[2] = {UINT64_MAX & ~0xfffULL, 0x200000};
	struct report_test *rt = &g_rt;
	struct upcie_ipc_map_report rep;
	struct upcie_ipc_conn conn;
	struct paged_report pr;
	const struct {
		const char *what;
		uint64_t nbytes, page_nbytes;
		const uint64_t *pages;
		uint32_t npages, kind;
	} bad[] = {
		{"an unaligned address", 8192, 4096, unaligned, 2, UPCIE_IPC_MAP_KIND_HOST},
		{"a zero address", 8192, 4096, zero, 2, UPCIE_IPC_MAP_KIND_HOST},
		{"a range past the end of addresses", 8192, 4096, wraps, 2,
		 UPCIE_IPC_MAP_KIND_HOST},
		{"too few addresses", 8193, 4096, good, 2, UPCIE_IPC_MAP_KIND_HOST},
		{"too many addresses", 4096, 4096, good, 2, UPCIE_IPC_MAP_KIND_HOST},
		{"a page that is no power of two", 2 * 6144, 6144, good, 2,
		 UPCIE_IPC_MAP_KIND_HOST},
		{"a page below 4096", 2048, 1024, good, 2, UPCIE_IPC_MAP_KIND_HOST},
		{"a dma-buf", 8192, 4096, good, 2, UPCIE_IPC_MAP_KIND_DMABUF},
	};
	int ret = -1, err;

	if (!rt_open(rt, &conn, UPCIE_IPC_ASPACE_KIND_NONE)) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
		err = report_pages(&conn, &pr, bad[i].nbytes, bad[i].page_nbytes, bad[i].pages,
				   bad[i].npages, bad[i].kind);
		if (err != -EINVAL) {
			printf("# FAILED: %s; err(%d)\n", bad[i].what, err);
			goto out;
		}
	}
	// Shorter than the addresses it counts
	memset(&pr, 0, sizeof(pr));
	pr.rep.hdr = (struct upcie_ipc_hdr){.op = UPCIE_IPC_OP_MAP_REPORT,
					    .nbytes = sizeof(pr.rep) + sizeof(uint64_t)};
	pr.rep.nbytes = 8192;
	pr.rep.kind = UPCIE_IPC_MAP_KIND_HOST;
	pr.rep.npages = 2;
	pr.rep.page_nbytes = 4096;
	memcpy(pr.pages, good, sizeof(good));
	err = upcie_ipc_conn_request(&conn, &pr.rep.hdr, sizeof(pr), NULL, 0, NULL, NULL);
	if (err != -EINVAL) {
		printf("# FAILED: a command short of its addresses; err(%d)\n", err);
		goto out;
	}
	// The report's iova is not read, and its removal names the first address
	memset(&pr, 0, sizeof(pr));
	pr.rep.iova = UINT64_MAX;
	pr.rep.nbytes = 8192;
	pr.rep.kind = UPCIE_IPC_MAP_KIND_HOST;
	pr.rep.npages = 2;
	pr.rep.page_nbytes = 4096;
	memcpy(pr.pages, good, sizeof(good));
	err = upcie_ipc_conn_map_report(&conn, &pr.rep);
	if (err) {
		printf("# FAILED: a report by physical addresses with an iova; err(%d)\n", err);
		goto out;
	}
	rep = (struct upcie_ipc_map_report){
		.iova = good[0], .nbytes = 8192, .kind = UPCIE_IPC_MAP_KIND_HOST, .removed = 1};
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err) {
		printf("# FAILED: the removal of a report by physical addresses; err(%d)\n", err);
		goto out;
	}
	rep = (struct upcie_ipc_map_report){
		.iova = 0x100000, .nbytes = 0x1000, .kind = UPCIE_IPC_MAP_KIND_HOST};
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err != -EOPNOTSUPP) {
		printf("# FAILED: a report by IOVA without an IOMMU; err(%d)\n", err);
		goto out;
	}
	rt_close(rt, &conn);

	if (!rt_open(rt, &conn, UPCIE_IPC_ASPACE_KIND_IOMMUFD)) {
		return -1;
	}
	err = report_pages(&conn, &pr, 8192, 4096, good, 2, UPCIE_IPC_MAP_KIND_HOST);
	if (err != -EOPNOTSUPP) {
		printf("# FAILED: a report by physical addresses with an IOMMU; err(%d)\n", err);
		goto out;
	}
	rep = (struct upcie_ipc_map_report){
		.iova = 0x100000, .nbytes = 0x1000, .kind = UPCIE_IPC_MAP_KIND_HOST, .flags = 0x4};
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err != -EINVAL) {
		printf("# FAILED: unknown flags; err(%d)\n", err);
		goto out;
	}
	ret = 0;
out:
	rt_close(rt, &conn);
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"reports_are_checked", test_reports_are_checked},
	};
	int nfailed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(*tests));
	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int err = tests[i].fn();

		printf("%s %zu - %s\n", err ? "not ok" : "ok", i + 1, tests[i].name);
		nfailed += err ? 1 : 0;
	}

	return nfailed ? 1 : 0;
}
