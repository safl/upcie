// Cost per I/O of mediating NVMe reads through a server, against clients submitting directly
//
// Opens each controller on vfio-pci with one iommufd and one IOAS for all of them, since
// controllers in one IOMMU group cannot be bound to different iommufds, then runs one of two
// modes for a number of seconds. In direct mode each client thread owns an I/O queue pair and
// submits reads of random LBAs to it. In mediated mode each client thread places the same reads
// as requests in a ring, and one server thread checks and translates them with mediate() into
// submissions on the client's queue pair, and turns the completions into completions in the
// client's ring. Client i uses controller i modulo the number of controllers. The server's busy
// share is the share of its time spent in passes that submitted or completed I/O.
//
// MEDIATE_IO_NBYTES sets the read size, 4096 by default. MEDIATE_PACE_NS makes the server, or
// each client in direct mode, wait that long after a pass that did work, so that completions
// collect into larger batches. The format mode formats namespace 1 of each controller with its
// current LBA format and no secure erase, erasing it, so that reads find deallocated LBAs; the
// other modes only read.
//
//   gcc -O2 -Iinclude -o mediate_nvme docs/design/bench/mediate_nvme.c
//   ./mediate_nvme <direct|mediate> <nclients> <qdepth> <seconds> <server-cpu>
//       <client-cpu,...> <BDF> [BDF...]
//   ./mediate_nvme format <BDF> [BDF...]
#define _GNU_SOURCE
#define HEAP_NBYTES (64ULL << 20)
#define main upcie_nvme_driver_main
#include "../../../example/upcie_nvme_driver.c"
#undef main
#include "mediate.h"
#include <pthread.h>

#define MAX_CTRLRS 4
#define MAX_CLIENTS 16

struct ctrlr {
	struct nvme nvme;
	uint32_t lbads;
	uint64_t nlba;
	uint64_t nuse;
	uint8_t flbas;
	uint8_t dps;
	int celsius[2];
};

struct client {
	int index;
	int cpu;
	struct ctrlr *ctrlr;
	struct nvme_qpair qp;
	size_t sq_off, cq_off, prp_off, buf_off;
	uint64_t buf_iova;
	struct reqring *req;
	struct cplring *cpl;
	_Alignas(64) _Atomic uint64_t ncpl;
	_Atomic uint64_t nerr;
	_Atomic uint64_t busy;
	_Atomic int drained;
};

static struct iommufd g_iommufd;
static struct ctrlr g_ctrlrs[MAX_CTRLRS];
static struct client g_clients[MAX_CLIENTS];
static int g_nclients, g_qdepth;
static uint32_t g_io_nbytes = 4096;
static _Atomic int g_stop;
static _Atomic uint64_t g_server_busy;
static uint64_t g_pace_tsc;

// Per thread: doorbell writes and the cycles they took, passes that did work and the entries
static __thread uint64_t tl_db_cycles, tl_ndb, tl_passes, tl_entries;
static _Atomic uint64_t g_db_cycles, g_ndb, g_passes, g_entries;

static void
db_write(void *db, uint32_t value)
{
	uint64_t t = __rdtsc();

	mmio_write32(db, 0, value);
	tl_db_cycles += __rdtsc() - t;
	tl_ndb += 1;
}

static void
sqdb_update(struct nvme_qpair *qp)
{
	if (qp->tail == qp->tail_last_written) {
		return;
	}
	dma_wmb();
	db_write(qp->sqdb, qp->tail);
	qp->tail_last_written = qp->tail;
}

static void
stats_publish(void)
{
	atomic_fetch_add(&g_db_cycles, tl_db_cycles);
	atomic_fetch_add(&g_ndb, tl_ndb);
	atomic_fetch_add(&g_passes, tl_passes);
	atomic_fetch_add(&g_entries, tl_entries);
}

static uint64_t
xorshift(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

static uint64_t
random_slba(struct client *c, uint64_t *seed)
{
	uint64_t nlb = g_io_nbytes >> c->ctrlr->lbads;

	return (xorshift(seed) % (c->ctrlr->nlba / nlb)) * nlb;
}

// As nvme_open_iommufd() of the example, on the IOAS all controllers share
static int
ctrlr_open(struct nvme *nvme, const char *bdf)
{
	char cdev_path[PATH_MAX] = {0};
	int err;

	nvme->backend = NVME_BACKEND_VFIO_IOMMUFD;
	err = resolve_vfio_cdev(bdf, cdev_path, sizeof(cdev_path));
	if (err) {
		printf("FAILED: resolve_vfio_cdev(%s); err(%d)\n", bdf, err);
		return err;
	}
	err = dmamem_from_memfd(&nvme->dmem, &g_iommufd, HEAP_NBYTES, HUGEPGSZ);
	if (err) {
		printf("FAILED: dmamem_from_memfd(); err(%d)\n", err);
		return err;
	}
	nvme->dmem_alive = 1;
	err = dmamem_heap_init(&nvme->heap, &nvme->dmem, 4096);
	if (err) {
		printf("FAILED: dmamem_heap_init(); err(%d)\n", err);
		return err;
	}
	nvme->heap_alive = 1;
	nvme_dmamem_vfio_ctx_init(&nvme->attach.iommufd);
	err = nvme_controller_open_dmamem_vfio(&nvme->ctrlr, &nvme->attach.iommufd, &g_iommufd,
					       &nvme->heap, cdev_path);
	if (err) {
		printf("FAILED: nvme_controller_open_dmamem_vfio(%s); err(%d)\n", cdev_path, err);
		return err;
	}
	nvme->ctrlr_alive = 1;
	return 0;
}

// The composite temperature in degrees Celsius, from the SMART / Health Information log page
static int
ctrlr_temperature(struct ctrlr *ctrlr)
{
	struct nvme *nvme = &ctrlr->nvme;
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	size_t off = 0;
	uint8_t *buf;
	int celsius = -273;

	if (dmamem_heap_alloc_aligned(&nvme->heap, 4096, 4096, &off)) {
		return celsius;
	}
	buf = dmamem_heap_at_va(&nvme->heap, off);
	cmd.opc = 0x02;
	cmd.nsid = 0xFFFFFFFF;
	cmd.prp1 = dmamem_heap_at_iova(&nvme->heap, off);
	cmd.cdw10 = (127u << 16) | 0x02;
	if (!nvme_qpair_submit_sync(&nvme->ctrlr.aq, &cmd, nvme->ctrlr.base.admin_timeout_ms,
				    &cpl)) {
		celsius = (buf[1] | (buf[2] << 8)) - 273;
	}
	dmamem_heap_free(&nvme->heap, off);
	return celsius;
}

// Format NVM of namespace 1 with its current LBA format and protection, without a secure erase,
// so that every LBA reads as deallocated
static int
ns_format(struct ctrlr *ctrlr)
{
	struct nvme *nvme = &ctrlr->nvme;
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};

	cmd.opc = 0x80;
	cmd.nsid = 1;
	cmd.cdw10 = (ctrlr->flbas & 0x1F) | ((uint32_t)(ctrlr->dps & 0x7) << 5) |
		    ((uint32_t)((ctrlr->dps >> 3) & 1) << 8) |
		    ((uint32_t)((ctrlr->flbas >> 5) & 0x3) << 12);
	return nvme_qpair_submit_sync(&nvme->ctrlr.aq, &cmd, 600000, &cpl);
}

static void
print_temperatures(int nctrlrs, int after)
{
	printf("# temperature %s:", after ? "after" : "before");
	for (int i = 0; i < nctrlrs; ++i) {
		g_ctrlrs[i].celsius[after] = ctrlr_temperature(&g_ctrlrs[i]);
		printf(" %d C", g_ctrlrs[i].celsius[after]);
	}
	printf("\n");
}

// Identify Namespace 1: its size and LBA data size
static int
ns_identify(struct ctrlr *ctrlr)
{
	struct nvme *nvme = &ctrlr->nvme;
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	uint8_t *buf, flbas;
	size_t off = 0;
	int err;

	err = dmamem_heap_alloc_aligned(&nvme->heap, 4096, 4096, &off);
	if (err) {
		return err;
	}
	buf = dmamem_heap_at_va(&nvme->heap, off);
	memset(buf, 0, 4096);
	cmd.opc = 0x6;
	cmd.nsid = 1;
	cmd.prp1 = dmamem_heap_at_iova(&nvme->heap, off);
	err = nvme_qpair_submit_sync(&nvme->ctrlr.aq, &cmd, nvme->ctrlr.base.admin_timeout_ms,
				     &cpl);
	if (!err) {
		memcpy(&ctrlr->nlba, buf, sizeof(ctrlr->nlba));
		memcpy(&ctrlr->nuse, buf + 16, sizeof(ctrlr->nuse));
		ctrlr->flbas = buf[26];
		ctrlr->dps = buf[29];
		flbas = (buf[26] & 0xF) | ((buf[26] >> 1) & 0x30);
		ctrlr->lbads = buf[128 + 4 * flbas + 2];
	}
	dmamem_heap_free(&nvme->heap, off);
	return err;
}

static void
sq_put(struct nvme_qpair *qp, const struct sqe *sqe)
{
	struct nvme_command cmd;

	memcpy(&cmd, sqe, sizeof(cmd));
	nvme_qpair_enqueue(qp, &cmd);
}

// Reaps what the controller completed and returns the count; the CQ doorbell is written once
static uint32_t
cq_reap(struct nvme_qpair *qp, void (*fn)(void *, const struct nvme_completion *), void *arg)
{
	volatile struct nvme_completion *cq = qp->cq;
	uint32_t n = 0;

	for (;;) {
		struct nvme_completion cpl;

		if ((cq[qp->head].status & 1) != qp->phase) {
			break;
		}
		dma_rmb();
		cpl = *(struct nvme_completion *)&cq[qp->head];
		qp->head += 1;
		if (qp->head == qp->depth) {
			qp->head = 0;
			qp->phase ^= 1;
		}
		fn(arg, &cpl);
		n += 1;
	}
	if (n) {
		db_write(qp->cqdb, qp->head);
	}
	return n;
}

static void
direct_cpl(void *arg, const struct nvme_completion *cpl)
{
	struct client *c = arg;

	if ((cpl->status >> 1) & 0x7FF) {
		atomic_fetch_add_explicit(&c->nerr, 1, memory_order_relaxed);
	}
	nvme_request_free(c->qp.rpool, cpl->cid);
}

static void *
direct_run(void *arg)
{
	struct client *c = arg;
	uint64_t seed = 0x9E3779B97F4A7C15ULL * (c->index + 1), busy = 0, ncpl = 0;
	uint32_t nlb = g_io_nbytes >> c->ctrlr->lbads, outstanding = 0;

	pin(c->cpu);
	for (;;) {
		uint64_t t0 = __rdtsc();
		int stop = atomic_load_explicit(&g_stop, memory_order_relaxed);
		uint32_t nsub = 0, n;

		while (!stop && outstanding < (uint32_t)g_qdepth) {
			struct nvme_request *req = nvme_request_alloc(c->qp.rpool);
			struct nvme_command cmd = {0};
			uint64_t slba = random_slba(c, &seed);

			cmd.opc = 0x02;
			cmd.cid = req->cid;
			cmd.nsid = 1;
			cmd.prp1 = c->buf_iova + (uint64_t)(req->cid % g_qdepth) * g_io_nbytes;
			cmd.cdw10 = (uint32_t)slba;
			cmd.cdw11 = (uint32_t)(slba >> 32);
			cmd.cdw12 = nlb - 1;
			nvme_qpair_enqueue(&c->qp, &cmd);
			outstanding += 1;
			nsub += 1;
		}
		if (nsub) {
			sqdb_update(&c->qp);
		}
		n = cq_reap(&c->qp, direct_cpl, c);
		outstanding -= n;
		ncpl += n;
		if (n || nsub) {
			busy += __rdtsc() - t0;
			tl_passes += 1;
			tl_entries += n;
			atomic_store_explicit(&c->ncpl, ncpl, memory_order_relaxed);
			atomic_store_explicit(&c->busy, busy, memory_order_relaxed);
			while (__rdtsc() - t0 < g_pace_tsc) {
			}
		}
		if (stop && !outstanding) {
			break;
		}
	}
	stats_publish();
	return NULL;
}

static void *
mclient_run(void *arg)
{
	struct client *c = arg;
	uint64_t seed = 0x9E3779B97F4A7C15ULL * (c->index + 1), tail = 0, chead = 0;
	uint32_t nlb = g_io_nbytes >> c->ctrlr->lbads;

	pin(c->cpu);
	for (;;) {
		int stop = atomic_load_explicit(&g_stop, memory_order_relaxed);
		uint64_t ctail;

		while (!stop && (tail - chead < (uint64_t)g_qdepth)) {
			struct mreq *r = &c->req->slots[tail % SLOTS];

			*r = (struct mreq){
				.tag = (uint16_t)(tail % g_qdepth),
				.opc = 0x02,
				.nsid = 1,
				.slba = random_slba(c, &seed),
				.nlb = nlb,
				.region = 0,
				.gen = 1,
				.nbytes = g_io_nbytes,
				.offset = (tail % g_qdepth) * g_io_nbytes,
			};
			tail += 1;
		}
		atomic_store_explicit(&c->req->tail, tail, memory_order_release);
		ctail = atomic_load_explicit(&c->cpl->tail, memory_order_acquire);
		for (; chead < ctail; ++chead) {
			if (c->cpl->slots[chead % SLOTS].status) {
				atomic_fetch_add_explicit(&c->nerr, 1, memory_order_relaxed);
			}
		}
		atomic_store_explicit(&c->cpl->head, chead, memory_order_release);
		atomic_store_explicit(&c->ncpl, chead, memory_order_relaxed);
		if (stop && chead == tail) {
			atomic_store_explicit(&c->drained, 1, memory_order_release);
			break;
		}
	}
	return NULL;
}

// What the server keeps per client
struct sclient {
	struct client *c;
	struct server srv;
	uint64_t rhead, ctail;
};

struct reap_arg {
	struct sclient *s;
	uint32_t n;
};

static void
mediated_cpl(void *arg, const struct nvme_completion *cpl)
{
	struct sclient *s = arg;
	struct server *srv = &s->srv;
	struct cplring *ring = s->c->cpl;

	while (s->ctail - atomic_load_explicit(&ring->head, memory_order_acquire) >= SLOTS) {
	}
	ring->slots[s->ctail % SLOTS] =
		(struct mcpl){.tag = srv->cid_tag[cpl->cid], .status = (cpl->status >> 1) & 0x7FF};
	s->ctail += 1;
	srv->g.regions[srv->cid_region[cpl->cid]].inflight -= 1;
	srv->free_cids[srv->nfree++] = cpl->cid;
}

static void
sclient_init(struct sclient *s, struct client *c)
{
	struct server *srv = &s->srv;

	memset(s, 0, sizeof(*s));
	s->c = c;
	srv->prplists = c->qp.rpool->prps;
	srv->prplists_iova = c->qp.rpool->reqs[0].prp_addr;
	srv->g.opc_allowed[0] = (1ULL << 0x00) | (1ULL << 0x01) | (1ULL << 0x02);
	srv->g.nsid = 1;
	srv->g.lbads = c->ctrlr->lbads;
	srv->g.nlba = c->ctrlr->nlba;
	srv->g.nregions = 1;
	srv->g.regions[0] = (struct region){
		.iova = c->buf_iova, .nbytes = (uint64_t)g_qdepth * g_io_nbytes, .gen = 1};
	for (int i = 0; i < c->qp.depth - 1; ++i) {
		srv->free_cids[srv->nfree++] = (uint16_t)i;
	}
}

static uint32_t
sclient_step(struct sclient *s)
{
	struct client *c = s->c;
	struct server *srv = &s->srv;
	uint64_t rtail = atomic_load_explicit(&c->req->tail, memory_order_acquire);
	uint32_t nsub = 0, n;

	while ((s->rhead < rtail) && srv->nfree) {
		uint16_t cid = srv->free_cids[srv->nfree - 1];
		struct mreq r;
		struct sqe sqe;
		int status;

		memcpy(&r, &c->req->slots[s->rhead % SLOTS], sizeof(r));
		s->rhead += 1;
		status = mediate(srv, &r, cid, &sqe);
		if (status) {
			while (s->ctail -
				       atomic_load_explicit(&c->cpl->head, memory_order_acquire) >=
			       SLOTS) {
			}
			c->cpl->slots[s->ctail % SLOTS] =
				(struct mcpl){.tag = r.tag, .status = (uint16_t)status};
			s->ctail += 1;
			continue;
		}
		srv->nfree -= 1;
		srv->cid_tag[cid] = r.tag;
		srv->cid_region[cid] = r.region;
		srv->g.regions[r.region].inflight += 1;
		sq_put(&c->qp, &sqe);
		nsub += 1;
	}
	atomic_store_explicit(&c->req->head, s->rhead, memory_order_release);
	if (nsub) {
		sqdb_update(&c->qp);
	}
	n = cq_reap(&c->qp, mediated_cpl, s);
	if (n || nsub) {
		atomic_store_explicit(&c->cpl->tail, s->ctail, memory_order_release);
	}
	tl_entries += n;
	return n + nsub;
}

static void *
server_run(void *arg)
{
	struct sclient *ss = calloc(g_nclients, sizeof(*ss));
	uint64_t busy = 0;

	pin(*(int *)arg);
	for (int i = 0; i < g_nclients; ++i) {
		sclient_init(&ss[i], &g_clients[i]);
	}
	for (;;) {
		uint64_t t0 = __rdtsc();
		uint32_t work = 0;
		int drained = 1;

		for (int i = 0; i < g_nclients; ++i) {
			work += sclient_step(&ss[i]);
		}
		if (work) {
			busy += __rdtsc() - t0;
			tl_passes += 1;
			atomic_store_explicit(&g_server_busy, busy, memory_order_relaxed);
			while (__rdtsc() - t0 < g_pace_tsc) {
			}
		}
		for (int i = 0; i < g_nclients; ++i) {
			drained &=
				atomic_load_explicit(&g_clients[i].drained, memory_order_acquire);
		}
		if (drained) {
			break;
		}
	}
	free(ss);
	stats_publish();
	return NULL;
}

static uint64_t
sum_ncpl(void)
{
	uint64_t n = 0;

	for (int i = 0; i < g_nclients; ++i) {
		n += atomic_load_explicit(&g_clients[i].ncpl, memory_order_relaxed);
	}
	return n;
}

static uint64_t
sum_client_busy(void)
{
	uint64_t n = 0;

	for (int i = 0; i < g_nclients; ++i) {
		n += atomic_load_explicit(&g_clients[i].busy, memory_order_relaxed);
	}
	return n;
}

static int
iommufd_setup(void)
{
	int err;

	err = iommufd_open(&g_iommufd);
	if (!err) {
		err = iommufd_ioas_alloc(&g_iommufd);
		if (err) {
			iommufd_close(&g_iommufd);
		}
	}
	if (err) {
		printf("FAILED: iommufd; err(%d)\n", err);
	}
	return err;
}

static void
iommufd_teardown(void)
{
	iommufd_destroy(&g_iommufd, g_iommufd.ioas_id);
	iommufd_close(&g_iommufd);
}

static int
do_format(int nbdfs, char **bdfs)
{
	int err;

	if ((nbdfs > MAX_CTRLRS) || iommufd_setup()) {
		return 1;
	}
	for (int i = 0; i < nbdfs; ++i) {
		struct ctrlr *ctrlr = &g_ctrlrs[i];

		err = ctrlr_open(&ctrlr->nvme, bdfs[i]);
		if (!err) {
			err = ns_identify(ctrlr);
		}
		if (!err) {
			err = ns_format(ctrlr);
			printf("# %s: format, flbas 0x%x, dps 0x%x: err(%d)\n", bdfs[i],
			       ctrlr->flbas, ctrlr->dps, err);
		}
		nvme_term(&ctrlr->nvme);
		if (err) {
			break;
		}
	}
	iommufd_teardown();
	return err ? 1 : 0;
}

int
main(int argc, char **argv)
{
	pthread_t threads[MAX_CLIENTS + 1];
	int mediated, seconds, server_cpu, nctrlrs, nthreads = 0, err = 0;
	uint64_t n0, n1, b0, b1, cb0, cb1, tsc0, tsc1, nerr = 0;
	double t0, t1, iops = 0, ns_per_io = 0, busy = 0, ns_per_tsc = 0;
	char *cpus;

	if ((argc >= 3) && !strcmp(argv[1], "format")) {
		return do_format(argc - 2, argv + 2);
	}
	if (argc < 8) {
		printf("Usage: %s <direct|mediate> <nclients> <qdepth> <seconds> <server-cpu> "
		       "<client-cpu,...> <BDF> [BDF...]\n"
		       "       %s format <BDF> [BDF...]\n",
		       argv[0], argv[0]);
		return 1;
	}
	if (getenv("MEDIATE_IO_NBYTES")) {
		g_io_nbytes = (uint32_t)atoi(getenv("MEDIATE_IO_NBYTES"));
	}
	mediated = !strcmp(argv[1], "mediate");
	g_nclients = atoi(argv[2]);
	g_qdepth = atoi(argv[3]);
	seconds = atoi(argv[4]);
	server_cpu = atoi(argv[5]);
	cpus = argv[6];
	nctrlrs = argc - 7;
	if (g_nclients < 1 || g_nclients > MAX_CLIENTS || g_qdepth < 1 || g_qdepth > CREDITS ||
	    nctrlrs > MAX_CTRLRS) {
		printf("FAILED: nclients 1..%d, qdepth 1..%d, at most %d controllers\n",
		       MAX_CLIENTS, CREDITS, MAX_CTRLRS);
		return 1;
	}

	if (iommufd_setup()) {
		return 1;
	}
	for (int i = 0; i < nctrlrs && !err; ++i) {
		err = ctrlr_open(&g_ctrlrs[i].nvme, argv[7 + i]);
		if (!err) {
			err = ns_identify(&g_ctrlrs[i]);
			printf("# %s: nlba %lu, nuse %lu, lbads %u\n", argv[7 + i],
			       (unsigned long)g_ctrlrs[i].nlba, (unsigned long)g_ctrlrs[i].nuse,
			       g_ctrlrs[i].lbads);
		}
	}
	for (int i = 0; i < g_nclients && !err; ++i) {
		struct client *c = &g_clients[i];
		struct nvme *nvme;

		c->index = i;
		c->cpu = atoi(cpus);
		cpus = strchr(cpus, ',') ? strchr(cpus, ',') + 1 : cpus;
		c->ctrlr = &g_ctrlrs[i % nctrlrs];
		nvme = &c->ctrlr->nvme;
		err = nvme_controller_create_io_qpair_dmamem(&nvme->ctrlr, &c->qp, NVME_QD,
							     &nvme->heap, &c->sq_off, &c->cq_off,
							     &c->prp_off);
		if (err) {
			printf("FAILED: create_io_qpair(client %d); err(%d)\n", i, err);
			break;
		}
		err = dmamem_heap_alloc_aligned(&nvme->heap, (size_t)g_qdepth * g_io_nbytes, 4096,
						&c->buf_off);
		if (err) {
			printf("FAILED: buffer(client %d); err(%d)\n", i, err);
			break;
		}
		c->buf_iova = dmamem_heap_at_iova(&nvme->heap, c->buf_off);
		c->req = aligned_alloc(64, sizeof(*c->req));
		c->cpl = aligned_alloc(64, sizeof(*c->cpl));
		memset(c->req, 0, sizeof(*c->req));
		memset(c->cpl, 0, sizeof(*c->cpl));
	}

	if (!err) {
		print_temperatures(nctrlrs, 0);
	}
	if (!err && getenv("MEDIATE_PACE_NS")) {
		double c0 = now_s();
		uint64_t k0 = __rdtsc();

		usleep(100000);
		g_pace_tsc = (uint64_t)(atof(getenv("MEDIATE_PACE_NS")) * 1e-9 * (__rdtsc() - k0) /
					(now_s() - c0));
	}
	if (!err) {
		if (mediated) {
			pthread_create(&threads[nthreads++], NULL, server_run, &server_cpu);
		}
		for (int i = 0; i < g_nclients; ++i) {
			pthread_create(&threads[nthreads++], NULL,
				       mediated ? mclient_run : direct_run, &g_clients[i]);
		}
		sleep(1);
		n0 = sum_ncpl();
		b0 = atomic_load(&g_server_busy);
		cb0 = sum_client_busy();
		tsc0 = __rdtsc();
		t0 = now_s();
		sleep(seconds);
		n1 = sum_ncpl();
		b1 = atomic_load(&g_server_busy);
		cb1 = sum_client_busy();
		tsc1 = __rdtsc();
		t1 = now_s();
		atomic_store(&g_stop, 1);
		for (int i = 0; i < nthreads; ++i) {
			pthread_join(threads[i], NULL);
		}
		for (int i = 0; i < g_nclients; ++i) {
			nerr += atomic_load(&g_clients[i].nerr);
		}
		{
			iops = (n1 - n0) / (t1 - t0);
			ns_per_tsc = (t1 - t0) * 1e9 / (tsc1 - tsc0);
			busy = mediated ? (double)(b1 - b0) / (tsc1 - tsc0) : 0;
			ns_per_io = (mediated ? (b1 - b0) : (cb1 - cb0)) * ns_per_tsc / (n1 - n0);

			printf("%s, %d client(s), qdepth %d, %d controller(s): %.0f IOPS", argv[1],
			       g_nclients, g_qdepth, nctrlrs, iops);
			if (mediated) {
				printf(", server busy %.0f%%, %.0f ns per I/O on the server",
				       100.0 * (b1 - b0) / (tsc1 - tsc0),
				       (b1 - b0) * ns_per_tsc / (n1 - n0));
			} else {
				printf(", %.0f ns per I/O on the clients",
				       (cb1 - cb0) * ns_per_tsc / (n1 - n0));
			}
			printf(", %.1f completions per pass, %.2f doorbell writes per I/O of %.0f "
			       "ns "
			       "each, %lu errors\n",
			       (double)g_entries / g_passes, (double)g_ndb / g_entries,
			       g_db_cycles * ns_per_tsc / g_ndb, (unsigned long)nerr);
		}
	}

	if (!err) {
		print_temperatures(nctrlrs, 1);
		printf("json: {\"mode\": \"%s\", \"nclients\": %d, \"qdepth\": %d, "
		       "\"nctrlrs\": %d, \"io_nbytes\": %u, \"pace_ns\": %.0f, \"seconds\": %.3f, "
		       "\"iops\": %.0f, \"ns_per_io\": %.1f, \"server_busy\": %.3f, "
		       "\"cpl_per_pass\": %.2f, \"db_per_io\": %.4f, \"db_ns\": %.1f, "
		       "\"errors\": %lu, \"celsius\": [",
		       argv[1], g_nclients, g_qdepth, nctrlrs, g_io_nbytes,
		       getenv("MEDIATE_PACE_NS") ? atof(getenv("MEDIATE_PACE_NS")) : 0.0, t1 - t0,
		       iops, ns_per_io, busy, (double)g_entries / g_passes,
		       (double)g_ndb / g_entries, g_db_cycles * ns_per_tsc / g_ndb,
		       (unsigned long)nerr);
		for (int i = 0; i < nctrlrs; ++i) {
			printf("%s[%d, %d]", i ? ", " : "", g_ctrlrs[i].celsius[0],
			       g_ctrlrs[i].celsius[1]);
		}
		printf("], \"nuse\": [");
		for (int i = 0; i < nctrlrs; ++i) {
			printf("%s%lu", i ? ", " : "", (unsigned long)g_ctrlrs[i].nuse);
		}
		printf("]}\n");
	}
	for (int i = 0; i < g_nclients; ++i) {
		struct client *c = &g_clients[i];

		if (c->qp.rpool && c->ctrlr) {
			nvme_controller_delete_io_qpair_dmamem(&c->ctrlr->nvme.ctrlr, &c->qp,
							       &c->ctrlr->nvme.heap, c->sq_off,
							       c->cq_off, c->prp_off);
		}
		free(c->req);
		free(c->cpl);
	}
	for (int i = 0; i < nctrlrs; ++i) {
		nvme_term(&g_ctrlrs[i].nvme);
	}
	iommufd_teardown();
	return (err || nerr) ? 1 : 0;
}
