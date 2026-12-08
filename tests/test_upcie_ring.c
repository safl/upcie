// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Run a producer thread and a consumer thread over upcie_ring.h
 * =============================================================
 *
 * By count: 8-byte requests carrying their own number, a consumer that
 * advances completed, and one that fails a request and stops the ring. With a
 * completion ring: requests of one and two slots, completed by tag in order.
 * The two lines of the by-count ring are in separate allocations, as on two
 * devices.
 */
#include <upcie/upcie.h>

#define NSLOTS 64
#define NREQS 100000
#define FAIL_AT 4242

static uint64_t
load_acquire(const uint64_t *p)
{
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void
store_release(uint64_t *p, uint64_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

struct counted {
	struct upcie_ring_prod *prod;
	struct upcie_ring_cons *cons;
	uint64_t *slots;
	uint64_t results[NREQS];
	uint64_t fail_at;
};

static void *
counted_consumer(void *arg)
{
	struct counted *c = arg;
	uint64_t n = 0;

	while (n < NREQS) {
		uint64_t tail = load_acquire(&c->prod->tail);

		for (; n < tail; ++n) {
			uint64_t req = *(uint64_t *)upcie_ring_slot(c->slots, NSLOTS, 8, n);

			if (req == c->fail_at) {
				c->cons->fail_req = n;
				c->cons->fail_status = UPCIE_RING_FAIL_ARGUMENT;
				c->cons->fail_info = 1;
				store_release(&c->cons->state, UPCIE_RING_STATE_FAILED);
				return NULL;
			}
			c->results[req] = req * 3;
			store_release(&c->cons->completed, n + 1);
		}
	}

	return NULL;
}

/**
 * Place NREQS requests; return the request the ring failed at, or NREQS
 */
static uint64_t
counted_produce(struct counted *c)
{
	for (uint64_t n = 0; n < NREQS; ++n) {
		while (!upcie_ring_room(n, load_acquire(&c->cons->completed), NSLOTS)) {
			if (load_acquire(&c->cons->state) == UPCIE_RING_STATE_FAILED) {
				return c->cons->fail_req;
			}
		}
		*(uint64_t *)upcie_ring_slot(c->slots, NSLOTS, 8, n) = n;
		store_release(&c->prod->tail, n + 1);
	}
	while (load_acquire(&c->cons->completed) < NREQS) {
		if (load_acquire(&c->cons->state) == UPCIE_RING_STATE_FAILED) {
			return c->cons->fail_req;
		}
	}

	return NREQS;
}

static int
run_counted(uint64_t fail_at)
{
	static struct counted c;
	pthread_t thread;
	uint64_t ended;
	int err = 0;

	memset(&c, 0, sizeof(c));
	c.fail_at = fail_at;
	c.prod = aligned_alloc(64, sizeof(*c.prod));
	c.cons = aligned_alloc(64, sizeof(*c.cons));
	c.slots = aligned_alloc(64, NSLOTS * 8);
	if (!c.prod || !c.cons || !c.slots) {
		return -ENOMEM;
	}
	memset(c.prod, 0, sizeof(*c.prod));
	memset(c.cons, 0, sizeof(*c.cons));

	pthread_create(&thread, NULL, counted_consumer, &c);
	ended = counted_produce(&c);
	pthread_join(thread, NULL);

	if (fail_at < NREQS) {
		if ((ended != fail_at) || (c.cons->completed != fail_at) ||
		    (c.cons->fail_status != UPCIE_RING_FAIL_ARGUMENT) ||
		    (c.cons->fail_info != 1)) {
			printf("# FAILED: ended(%" PRIu64 ") completed(%" PRIu64
			       ") status(0x%x)\n",
			       ended, c.cons->completed, c.cons->fail_status);
			err = -EIO;
		}
	} else if (ended != NREQS) {
		printf("# FAILED: ended at %" PRIu64 "\n", ended);
		err = -EIO;
	}
	for (uint64_t n = 0; !err && (n < c.cons->completed); ++n) {
		if (c.results[n] != n * 3) {
			printf("# FAILED: result %" PRIu64 " is %" PRIu64 "\n", n, c.results[n]);
			err = -EIO;
		}
	}

	free(c.prod);
	free(c.cons);
	free(c.slots);
	return err;
}

#define SLOT_NBYTES 32

struct tagged {
	struct upcie_ring sq;
	struct upcie_ring cq;
	uint8_t sq_slots[NSLOTS * SLOT_NBYTES];
	struct upcie_ring_cpl cq_slots[NSLOTS];
};

static void *
tagged_consumer(void *arg)
{
	struct tagged *t = arg;
	uint64_t head = 0, cq_tail = 0;

	while (cq_tail < NREQS) {
		uint64_t tail = load_acquire(&t->sq.prod.tail);

		while (head < tail) {
			struct upcie_ring_req *req =
				upcie_ring_slot(t->sq_slots, NSLOTS, SLOT_NBYTES, head);
			struct upcie_ring_cpl *cpl;

			while (!upcie_ring_room(cq_tail, load_acquire(&t->cq.cons.head), NSLOTS)) {
			}
			cpl = upcie_ring_slot(t->cq_slots, NSLOTS, sizeof(*cpl), cq_tail);
			cpl->tag = req->tag;
			cpl->error = 0;
			cpl->status = req->opcode;
			head += req->nslots;
			store_release(&t->sq.cons.head, head);
			store_release(&t->cq.prod.tail, ++cq_tail);
		}
	}

	return NULL;
}

static int
run_tagged(void)
{
	static struct tagged t;
	pthread_t thread;
	uint64_t tail = 0, cq_head = 0, placed = 0;

	memset(&t, 0, sizeof(t));
	pthread_create(&thread, NULL, tagged_consumer, &t);

	while (cq_head < NREQS) {
		uint16_t nslots = (placed % 3) ? 1 : 2;

		if ((placed < NREQS) &&
		    (upcie_ring_room(tail, load_acquire(&t.sq.cons.head), NSLOTS) >= nslots)) {
			struct upcie_ring_req *req =
				upcie_ring_slot(t.sq_slots, NSLOTS, SLOT_NBYTES, tail);

			req->tag = placed;
			req->opcode = placed & 0xffff;
			req->nslots = nslots;
			tail += nslots;
			placed += 1;
			store_release(&t.sq.prod.tail, tail);
		}
		while (cq_head < load_acquire(&t.cq.prod.tail)) {
			struct upcie_ring_cpl *cpl =
				upcie_ring_slot(t.cq_slots, NSLOTS, sizeof(*cpl), cq_head);

			if ((cpl->tag != cq_head) || (cpl->status != (cq_head & 0xffff))) {
				printf("# FAILED: completion %" PRIu64 " has tag(%" PRIu64 ")\n",
				       cq_head, cpl->tag);
				pthread_join(thread, NULL);
				return -EIO;
			}
			store_release(&t.cq.cons.head, ++cq_head);
		}
	}
	pthread_join(thread, NULL);

	return 0;
}

static int
test_room(void)
{
	if ((upcie_ring_room(0, 0, NSLOTS) != NSLOTS) ||
	    (upcie_ring_room(NSLOTS, 0, NSLOTS) != 0) ||
	    (upcie_ring_room(UINT64_MAX, UINT64_MAX - 1, NSLOTS) != NSLOTS - 1) ||
	    (upcie_ring_room(5, 7, NSLOTS) != 0)) {
		printf("# FAILED: upcie_ring_room()\n");
		return -EIO;
	}
	if (upcie_ring_slot((void *)0x1000, NSLOTS, 16, NSLOTS + 3) != (void *)(0x1000 + 3 * 16)) {
		printf("# FAILED: upcie_ring_slot()\n");
		return -EIO;
	}

	return 0;
}

static int
test_counted(void)
{
	return run_counted(NREQS);
}

static int
test_counted_fails(void)
{
	return run_counted(FAIL_AT);
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"room", test_room},
		{"counted", test_counted},
		{"counted_fails", test_counted_fails},
		{"tagged", run_tagged},
	};
	int failed = 0;

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int err = tests[i].fn();

		printf("%s %zu - %s\n", err ? "not ok" : "ok", i + 1, tests[i].name);
		failed += err ? 1 : 0;
	}
	printf("1..%zu\n", sizeof(tests) / sizeof(*tests));

	return failed ? 1 : 0;
}
