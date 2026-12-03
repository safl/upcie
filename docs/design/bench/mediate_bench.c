// Cost per I/O of a server that mediates NVMe I/O between its clients' rings and a device's queues
//
// Times mediate(), the checks and translation of one request, alone in one thread. Then runs
// clients that fill request rings and reap completion rings, one server that copies, checks and
// translates each request into an NVMe submission entry and turns NVMe completions into client
// completions, and per client a stand-in for the device that fetches submission entries and
// writes completion entries with a phase bit. Each process runs on a physical core of its own,
// and no data moves. The stand-in does no DMA and the doorbells are ordinary memory.
//
//   gcc -O2 -o mediate_bench docs/design/bench/mediate_bench.c && ./mediate_bench
#define _GNU_SOURCE
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define SLOTS 1024   // client rings
#define CREDITS 512  // requests a client may have outstanding
#define NVME_QD 1024 // submission and completion queue entries
#define NREGIONS 64
#define REGION_NBYTES (2ULL << 20)
#define PAGE 4096ULL
#define LBADS 9
#define NLBA (1ULL << 40)
#define MDTS (512 * 1024)

enum mode { FORWARD, MEDIATE };

// A client's request: buffers named by region handle and offset, never by address
struct mreq {
	uint16_t tag;
	uint8_t opc;
	uint8_t flags;
	uint32_t nsid;
	uint64_t slba;
	uint32_t nlb;
	uint32_t region;
	uint32_t gen;
	uint32_t nbytes;
	uint64_t offset;
	uint8_t rsvd[24];
};
_Static_assert(sizeof(struct mreq) == 64, "mreq");

struct mcpl {
	uint16_t tag;
	uint16_t status;
	uint32_t rsvd;
};

struct sqe {
	uint8_t opc;
	uint8_t fuse;
	uint16_t cid;
	uint32_t nsid;
	uint64_t rsvd;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
_Static_assert(sizeof(struct sqe) == 64, "sqe");

struct cqe {
	uint32_t dw0;
	uint32_t dw1;
	uint16_t sqhd;
	uint16_t sqid;
	uint16_t cid;
	_Atomic uint16_t status; // bit 0 is the phase
};
_Static_assert(sizeof(struct cqe) == 16, "cqe");

struct reqring {
	_Alignas(64) _Atomic uint64_t head;
	_Alignas(64) _Atomic uint64_t tail;
	_Alignas(64) struct mreq slots[SLOTS];
};

struct cplring {
	_Alignas(64) _Atomic uint64_t head;
	_Alignas(64) _Atomic uint64_t tail;
	_Alignas(64) struct mcpl slots[SLOTS];
};

// Stands in for the device: queues in host memory and two doorbell registers
struct nvmeq {
	_Alignas(64) _Atomic uint32_t sq_tail_db;
	_Alignas(64) _Atomic uint32_t cq_head_db;
	_Alignas(64) _Atomic uint32_t stop;
	_Alignas(64) struct sqe sq[NVME_QD];
	_Alignas(64) struct cqe cq[NVME_QD];
};

struct shared {
	struct reqring req;
	struct cplring cpl;
	struct nvmeq q;
};

// Server-private state of one client, which the client cannot write
struct region {
	uint64_t iova;
	uint64_t nbytes;
	uint32_t gen;
	uint32_t inflight;
};

struct grant {
	uint64_t opc_allowed[4];
	uint32_t nsid;
	uint64_t nlba;
	struct region regions[NREGIONS];
	uint32_t nregions;
};

struct server {
	struct grant g;
	uint16_t cid_tag[NVME_QD];
	uint32_t cid_region[NVME_QD];
	uint16_t free_cids[NVME_QD];
	uint32_t nfree;
	uint64_t *prplists; // one page of PRP entries per cid
	uint64_t prplists_iova;
};

static double
now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	sched_setaffinity(0, sizeof(set), &set);
}

// Returns 0 and fills sqe, or an NVMe status for the client
static int
mediate(struct server *srv, const struct mreq *r, uint16_t cid, struct sqe *sqe)
{
	const struct grant *g = &srv->g;
	const struct region *reg;
	uint64_t addr, first;

	if (!(g->opc_allowed[r->opc >> 6] & (1ULL << (r->opc & 63))) || r->flags) {
		return 0x01; // Invalid Command Opcode
	}
	if (r->nsid != g->nsid) {
		return 0x0B; // Invalid Namespace or Format
	}
	if (!r->nlb || (r->nlb > g->nlba) || (r->slba > g->nlba - r->nlb)) {
		return 0x80; // LBA Out of Range
	}
	if ((r->nbytes != ((uint64_t)r->nlb << LBADS)) || (r->nbytes > MDTS)) {
		return 0x02; // Invalid Field in Command
	}
	if ((r->region >= g->nregions) || (g->regions[r->region].gen != r->gen)) {
		return 0x02;
	}
	reg = &g->regions[r->region];
	if ((r->offset > reg->nbytes) || (r->nbytes > reg->nbytes - r->offset) ||
	    (r->offset & 3)) {
		return 0x02;
	}

	memset(sqe, 0, sizeof(*sqe));
	sqe->opc = r->opc;
	sqe->cid = cid;
	sqe->nsid = r->nsid;
	sqe->cdw10 = (uint32_t)r->slba;
	sqe->cdw11 = (uint32_t)(r->slba >> 32);
	sqe->cdw12 = r->nlb - 1;

	addr = reg->iova + r->offset;
	first = PAGE - (addr & (PAGE - 1));
	sqe->prp1 = addr;
	if (r->nbytes <= first) {
		return 0;
	}
	if (r->nbytes - first <= PAGE) {
		sqe->prp2 = addr + first;
		return 0;
	}
	{
		uint64_t *list = &srv->prplists[(uint64_t)cid * (PAGE / 8)];
		uint64_t page = addr + first, end = addr + r->nbytes;
		uint32_t n = 0;

		for (; page < end; page += PAGE) {
			list[n++] = page;
		}
		sqe->prp2 = srv->prplists_iova + (uint64_t)cid * PAGE;
	}
	return 0;
}

// What the server keeps per client: its grant, its command ids and its queue pair's positions
struct sclient {
	struct shared *sh;
	struct server srv;
	uint64_t rhead, ctail, done;
	uint32_t sq_tail, cq_head;
	uint16_t phase;
	uint32_t nsub_last;
};

static void
sclient_init(struct sclient *c, struct shared *sh)
{
	struct server *srv = &c->srv;

	memset(c, 0, sizeof(*c));
	c->sh = sh;
	c->phase = 1;
	srv->prplists = aligned_alloc(PAGE, NVME_QD * PAGE);
	srv->prplists_iova = 0x7f0000000000ULL;
	srv->g.opc_allowed[0] = (1ULL << 0x00) | (1ULL << 0x01) | (1ULL << 0x02);
	srv->g.nsid = 1;
	srv->g.nlba = NLBA;
	srv->g.nregions = NREGIONS;
	for (int i = 0; i < NREGIONS; ++i) {
		srv->g.regions[i] = (struct region){.iova = 0x100000000ULL + i * REGION_NBYTES,
						    .nbytes = REGION_NBYTES,
						    .gen = 1};
	}
	for (int i = 0; i < NVME_QD - 1; ++i) {
		srv->free_cids[srv->nfree++] = (uint16_t)i;
	}
}

static void
cpl_put(struct sclient *c, uint16_t tag, uint16_t status)
{
	struct shared *sh = c->sh;

	while (c->ctail - atomic_load_explicit(&sh->cpl.head, memory_order_acquire) >= SLOTS) {
	}
	sh->cpl.slots[c->ctail % SLOTS] = (struct mcpl){.tag = tag, .status = status};
	c->ctail += 1;
}

// Submit what the client queued and reap what the device completed; returns the entries handled
static uint32_t
sclient_step(struct sclient *c, enum mode mode)
{
	struct shared *sh = c->sh;
	struct server *srv = &c->srv;
	uint64_t rtail = atomic_load_explicit(&sh->req.tail, memory_order_acquire);
	uint32_t nsub = 0, ndone = 0;

	while ((c->rhead < rtail) && srv->nfree) {
		uint16_t cid = srv->free_cids[srv->nfree - 1];
		struct mreq r;
		struct sqe sqe;
		int status = 0;

		memcpy(&r, &sh->req.slots[c->rhead % SLOTS], sizeof(r));
		c->rhead += 1;

		if (mode == FORWARD) {
			memcpy(&sqe, &r, sizeof(sqe));
			sqe.cid = cid;
		} else {
			status = mediate(srv, &r, cid, &sqe);
		}
		if (status) {
			cpl_put(c, r.tag, (uint16_t)status);
			ndone += 1;
			continue;
		}
		srv->nfree -= 1;
		srv->cid_tag[cid] = r.tag;
		srv->cid_region[cid] = r.region;
		if (mode == MEDIATE) {
			srv->g.regions[r.region].inflight += 1;
		}
		memcpy(&sh->q.sq[c->sq_tail], &sqe, sizeof(sqe));
		c->sq_tail = (c->sq_tail + 1) % NVME_QD;
		nsub += 1;
	}
	atomic_store_explicit(&sh->req.head, c->rhead, memory_order_release);
	if (nsub) {
		atomic_store_explicit(&sh->q.sq_tail_db, c->sq_tail, memory_order_release);
	}

	for (;;) {
		struct cqe *cqe = &sh->q.cq[c->cq_head];
		uint16_t status = atomic_load_explicit(&cqe->status, memory_order_acquire);
		uint16_t cid;

		if ((status & 1) != c->phase) {
			break;
		}
		cid = cqe->cid;
		cpl_put(c, srv->cid_tag[cid], status >> 1);
		if (mode == MEDIATE) {
			srv->g.regions[srv->cid_region[cid]].inflight -= 1;
		}
		srv->free_cids[srv->nfree++] = cid;
		c->cq_head = (c->cq_head + 1) % NVME_QD;
		if (!c->cq_head) {
			c->phase ^= 1;
		}
		ndone += 1;
	}
	if (ndone) {
		atomic_store_explicit(&sh->cpl.tail, c->ctail, memory_order_release);
		atomic_store_explicit(&sh->q.cq_head_db, c->cq_head, memory_order_release);
	}
	c->done += ndone;
	c->nsub_last = nsub;
	return ndone;
}

// Stores the share of the server's time spent in passes that submitted or completed I/O
static void
server_run(struct shared *shs, int nclients, enum mode mode, uint64_t per_client,
	   double *busy_share)
{
	struct sclient *cs = calloc(nclients, sizeof(*cs));
	uint64_t done = 0, total = per_client * nclients, busy = 0, start;

	for (int i = 0; i < nclients; ++i) {
		sclient_init(&cs[i], &shs[i]);
	}
	start = __rdtsc();
	while (done < total) {
		uint64_t t0 = __rdtsc();
		uint32_t n = 0, work = 0;

		for (int i = 0; i < nclients; ++i) {
			n += sclient_step(&cs[i], mode);
			work += cs[i].nsub_last;
		}
		done += n;
		if (n + work) {
			busy += __rdtsc() - t0;
		}
	}
	for (int i = 0; i < nclients; ++i) {
		atomic_store_explicit(&shs[i].q.stop, 1, memory_order_release);
	}
	*busy_share = (double)busy / (__rdtsc() - start);
}

static void
device_run(struct nvmeq *q)
{
	uint32_t sq_head = 0, cq_tail = 0;
	uint16_t phase = 1;

	while (!atomic_load_explicit(&q->stop, memory_order_acquire)) {
		uint32_t tail = atomic_load_explicit(&q->sq_tail_db, memory_order_acquire);

		while (sq_head != tail) {
			struct sqe sqe;
			struct cqe *cqe = &q->cq[cq_tail];

			memcpy(&sqe, &q->sq[sq_head], sizeof(sqe));
			sq_head = (sq_head + 1) % NVME_QD;
			cqe->dw0 = 0;
			cqe->sqhd = (uint16_t)sq_head;
			cqe->sqid = 1;
			cqe->cid = sqe.cid;
			atomic_store_explicit(&cqe->status, phase, memory_order_release);
			cq_tail = (cq_tail + 1) % NVME_QD;
			if (!cq_tail) {
				phase ^= 1;
			}
		}
	}
}

static void
client_run(struct shared *sh, uint64_t total, uint32_t io_nbytes)
{
	uint64_t tail = 0, chead = 0, nerr = 0;
	uint32_t nlb = io_nbytes >> LBADS;

	while (chead < total) {
		uint64_t ctail;

		while ((tail < total) && (tail - chead < CREDITS)) {
			struct mreq *r = &sh->req.slots[tail % SLOTS];

			*r = (struct mreq){
				.tag = (uint16_t)tail,
				.opc = 0x02,
				.nsid = 1,
				.slba = tail * nlb,
				.nlb = nlb,
				.region = (uint32_t)(tail % NREGIONS),
				.gen = 1,
				.nbytes = io_nbytes,
				.offset = (tail * io_nbytes) % REGION_NBYTES,
			};
			tail += 1;
		}
		atomic_store_explicit(&sh->req.tail, tail, memory_order_release);
		ctail = atomic_load_explicit(&sh->cpl.tail, memory_order_acquire);
		for (; chead < ctail; ++chead) {
			nerr += sh->cpl.slots[chead % SLOTS].status ? 1 : 0;
		}
		atomic_store_explicit(&sh->cpl.head, chead, memory_order_release);
	}
	if (nerr) {
		fprintf(stderr, "client: %lu completions with an error\n", (unsigned long)nerr);
		exit(1);
	}
}

// The server runs on cpu 4; no two processes share a physical core
static const int client_cpu[] = {2, 8, 12};
static const int dev_cpu[] = {6, 10, 14};

static double
run(int nclients, enum mode mode, uint64_t per_client, uint32_t io_nbytes, double *busy_share)
{
	size_t nbytes = nclients * sizeof(struct shared);
	pid_t pids[16];
	struct shared *shs;
	int np = 0;
	double t;

	shs = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shs == MAP_FAILED) {
		exit(1);
	}
	memset(shs, 0, nbytes);
	*busy_share = 0;

	for (int i = 0; i < nclients; ++i) {
		if (!(pids[np++] = fork())) {
			pin(dev_cpu[i]);
			device_run(&shs[i].q);
			_exit(0);
		}
	}
	if (!(pids[np++] = fork())) {
		pin(4);
		server_run(shs, nclients, mode, per_client, busy_share);
		_exit(0);
	}
	t = now_s();
	for (int i = 0; i < nclients; ++i) {
		if (!(pids[np++] = fork())) {
			pin(client_cpu[i]);
			client_run(&shs[i], per_client, io_nbytes);
			_exit(0);
		}
	}
	for (int i = 0; i < np; ++i) {
		int status;

		waitpid(pids[i], &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status)) {
			exit(1);
		}
	}
	t = now_s() - t;
	munmap(shs, nbytes);
	return per_client * nclients / t;
}

static volatile uint64_t sink_out;

static void
time_mediate(void)
{
	static const uint32_t sizes[] = {4096, 8192, 131072};
	static struct sclient c;
	struct mreq reqs[64];
	uint64_t n = 50000000, sink = 0;

	sclient_init(&c, NULL);
	pin(4);
	for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
		uint32_t nlb = sizes[s] >> LBADS;
		double t;

		for (uint64_t i = 0; i < 64; ++i) {
			reqs[i] = (struct mreq){.tag = (uint16_t)i,
						.opc = 0x02,
						.nsid = 1,
						.slba = i * nlb,
						.nlb = nlb,
						.region = (uint32_t)(i % NREGIONS),
						.gen = 1,
						.nbytes = sizes[s],
						.offset = (i * sizes[s]) % REGION_NBYTES};
		}
		t = now_s();
		for (uint64_t i = 0; i < n; ++i) {
			struct sqe sqe;

			sink += mediate(&c.srv, &reqs[i % 64], (uint16_t)(i % (NVME_QD - 1)),
					&sqe);
			sink += sqe.prp2;
		}
		t = now_s() - t;
		sink_out = sink;
		printf("mediate() alone, %u KiB: %.1f ns per request\n", sizes[s] / 1024,
		       t / n * 1e9);
	}
}

int
main(int argc, char **argv)
{
	uint64_t per_client = argc > 1 ? strtoull(argv[1], NULL, 0) : 10000000;
	static const uint32_t sizes[] = {4096, 131072};
	double *busy, rate;

	busy = mmap(NULL, sizeof(*busy), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1,
		    0);
	if (busy == MAP_FAILED) {
		return 1;
	}
	time_mediate();
	for (int nc = 1; nc <= 3; ++nc) {
		rate = run(nc, FORWARD, per_client, 4096, busy);
		printf("%d client(s), forward without checks, 4 KiB: %.1f M per s, server busy "
		       "%.0f%%\n",
		       nc, rate / 1e6, *busy * 100);
		for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
			rate = run(nc, MEDIATE, per_client, sizes[i], busy);
			printf("%d client(s), mediate, %u KiB: %.1f M per s, server busy %.0f%%\n",
			       nc, sizes[i] / 1024, rate / 1e6, *busy * 100);
		}
	}
	return 0;
}
