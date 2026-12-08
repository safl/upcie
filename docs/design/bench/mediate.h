// The request a client places in its ring, and the checks and translation by which a server turns
// it into an NVMe submission entry; shared by mediate_bench.c and mediate_nvme.c
#ifndef MEDIATE_H
#define MEDIATE_H
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define SLOTS 1024   // client rings
#define CREDITS 512  // requests a client may have outstanding
#define NVME_QD 1024 // submission and completion queue entries
#define NREGIONS 64
#define PAGE 4096ULL
#define MDTS (512 * 1024)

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
	uint32_t lbads;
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
	if ((r->nbytes != ((uint64_t)r->nlb << g->lbads)) || (r->nbytes > MDTS)) {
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

#endif
