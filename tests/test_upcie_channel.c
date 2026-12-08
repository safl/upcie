// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Mediate requests from clients through channels of the server base
 * ==================================================================
 *
 * A server is forked whose device is software: its mapper maps a client's
 * memfd into the server and gives the server's address as the IOVA, and its
 * domain, "upcie-chan-test 1", takes requests from channels on a thread of
 * its own, checks them, and carries them out on that memory. A request fills
 * a range with a byte, sums a range, or erases it, which only a client in the
 * delegated arrangement may ask for. Asked to, the device holds what it took
 * until told to go on. Clients are admitted in the mediated arrangement unless
 * the next one is asked to be delegated.
 *
 * The clients check what a mediated client is given, and that a request the
 * server must refuse completes with an error and reaches no device, that a
 * held region cannot be unmapped, that credits bound what the server takes,
 * that a client that breaks its rings loses its connection, that one that
 * does not reap stalls only itself, and that the server unmaps a departed
 * client's memory only after the device is done with it.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/wait.h>

#define SERVER_DOMAIN "upcie-chan-test 1"
#define SERVER_HEAP_NBYTES (2 * 1024 * 1024)
#define SERVER_PIN_MAX_NBYTES (8 * 1024 * 1024)
#define SERVER_SQ_NSLOTS 64
#define SERVER_CQ_NSLOTS 16
#define SERVER_CREDITS SERVER_CQ_NSLOTS ///< A credit per entry of the completion ring
#define DESCRIBED_PAGE_SIZE (1U << 30)  ///< Makes the mapper describe the mapping in the heap
#define TAKE_MAX 16
#define PENDING_MAX 1024
#define BUF_NBYTES (64 * 1024)

#define DOMAIN_QUIT 'Q'
#define DOMAIN_HOLD 'H'
#define DOMAIN_UNHOLD 'U'
#define DOMAIN_COUNTS 'C'
#define DOMAIN_ADMIT_DIRECT 'D'
#define DOMAIN_IN_ORDER 'O' ///< The next channel is created with UPCIE_IPC_CHANNEL_FLAG_IN_ORDER
#define DOMAIN_ABORT 'A'    ///< A destroyed channel's requests are aborted, not carried out
#define DOMAIN_NO_ABORT 'N'
#define DOMAIN_FDS_LOW 'L'   ///< RLIMIT_NOFILE a few channels above what the server holds
#define DOMAIN_FDS_HIGH 'R'  ///< RLIMIT_NOFILE as it was
#define DOMAIN_FDS_PROBE 'P' ///< Open as many descriptors as the server may park and receive
#define CHANNEL_REFUSE 0xee ///< A CHANNEL_CREATE payload the test domain refuses

#define OP_FILL 1  ///< The device writes pattern into the range
#define OP_SUM 2   ///< The device reads the range, and completes with the sum of its bytes
#define OP_ERASE 3 ///< The device writes zeros; for a delegated client only

struct req {
	struct upcie_ring_req hdr;
	uint32_t opcode;
	uint32_t pattern;
	struct upcie_ipc_ring_buf buf;
	uint8_t _rsvd[16];
};

/**
 * A request of two slots; the device takes the pattern from the second
 */
struct req_long {
	struct req r;
	uint32_t pattern;
	uint8_t _rsvd[60];
};

struct cpl {
	struct upcie_ring_cpl hdr;
};

UPCIE_STATIC_ASSERT(sizeof(struct req) == 64, "req")
UPCIE_STATIC_ASSERT(sizeof(struct req_long) == 2 * sizeof(struct req), "req_long")
UPCIE_STATIC_ASSERT(sizeof(struct cpl) == 16, "cpl")

struct counts {
	uint32_t device_ops;       ///< Requests that reached the device
	uint32_t wakes;            ///< Wake-ups the clients sent
	uint32_t unmap_while_held; ///< Unmaps of memory the device still held
	uint32_t unmaps;
	uint32_t dma_maps;     ///< Calls of the mapper
	uint32_t outbox_nmsgs; ///< Messages in the outboxes of all connections
};

struct dom_msg {
	struct upcie_ipc_hdr hdr;
	uint8_t what;
	uint8_t _rsvd[7];
	struct counts counts;
};

/**
 * A request the device holds
 */
struct pending {
	struct upcie_server_map *held;
	uint64_t tag;
	uint32_t opcode;
	uint32_t pattern;
	uint64_t iova;
	uint64_t nbytes;
};

/**
 * The domain's state of a channel
 */
struct tchan {
	struct upcie_server_channel *ch;
	int closing;  ///< Destroyed or released; the device finishes, then the base frees it
	int released; ///< Closing because its client went
	int broken;
	struct pending pending[SERVER_CREDITS];
	uint32_t npending;
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	struct tchan *chans[UPCIE_SERVER_CONNS_MAX * UPCIE_SERVER_CHANNELS_MAX];
	uint32_t nchans;
	int hold;
	int stop;
	uint64_t events; ///< Changes the taker waits for, counted so that none is lost
	int admit_delegated;
	int in_order;
	int abort;
	struct counts counts;
	int pipe[2]; ///< Written by signal_taker(), so that the taker's poll returns
	struct {
		uint64_t iova;
		uint64_t nbytes;
	} held[PENDING_MAX];
	uint32_t nheld;
} g_dom = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.cond = PTHREAD_COND_INITIALIZER,
	.pipe = {-1, -1},
};

static struct upcie_server g_srv;
static int g_quit;
static char g_path[108];

/**
 * Tell the taker something changed; with g_dom.lock held
 */
static void
signal_taker(void)
{
	ssize_t UPCIE_UNUSED(rc) = write(g_dom.pipe[1], "", 1);

	g_dom.events += 1;
	pthread_cond_signal(&g_dom.cond);
}

static enum upcie_server_admit
test_admit(void *UPCIE_UNUSED(arg), const struct ucred *UPCIE_UNUSED(cred))
{
	enum upcie_server_admit admit = UPCIE_SERVER_ADMIT_MEDIATED;

	pthread_mutex_lock(&g_dom.lock);
	if (g_dom.admit_delegated) {
		g_dom.admit_delegated = 0;
		admit = UPCIE_SERVER_ADMIT_FULL;
	}
	pthread_mutex_unlock(&g_dom.lock);

	return admit;
}

/** The policy the last DMA_MAP gave test_dma_map() */
static int g_last_policy;

static uint32_t g_dma_map_calls; ///< Every call of test_dma_map(), refused or not

static int
test_dma_map(void *UPCIE_UNUSED(arg), int fd, const struct upcie_ipc_dma_map *cmd,
	     uint8_t UPCIE_UNUSED(aspace), enum upcie_ipc_iova_policy policy, uint64_t *iova,
	     uint64_t *desc_offset, uint64_t *UPCIE_UNUSED(cookie))
{
	g_dma_map_calls += 1;
	void *va;

	g_last_policy = (int)policy;
	if ((cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) || (policy == UPCIE_IPC_IOVA_POLICY_VA)) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_dom.lock);
	g_dom.counts.dma_maps += 1;
	pthread_mutex_unlock(&g_dom.lock);
	va = mmap(NULL, cmd->size,
		  PROT_READ | ((cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) ? PROT_WRITE : 0),
		  MAP_SHARED, fd, (off_t)cmd->offset);
	if (va == MAP_FAILED) {
		return -errno;
	}
	*iova = (uint64_t)(uintptr_t)va;
	// As a mapper without an IOMMU does, with a description of every page
	*desc_offset = (cmd->page_size == DESCRIBED_PAGE_SIZE) ? 0 : UPCIE_IPC_DMA_MAP_NO_DESC;

	return 0;
}

static int
test_dma_unmap(void *UPCIE_UNUSED(arg), const struct upcie_server_map *map)
{
	uint64_t iova = map->status.iova, size = map->status.nbytes;

	pthread_mutex_lock(&g_dom.lock);
	for (uint32_t i = 0; i < g_dom.nheld; ++i) {
		if ((g_dom.held[i].iova < iova + size) &&
		    (iova < g_dom.held[i].iova + g_dom.held[i].nbytes)) {
			g_dom.counts.unmap_while_held += 1;
		}
	}
	g_dom.counts.unmaps += 1;
	pthread_mutex_unlock(&g_dom.lock);

	return munmap((void *)(uintptr_t)iova, size) ? -errno : 0;
}

static void
held_add(uint64_t iova, uint64_t nbytes)
{
	pthread_mutex_lock(&g_dom.lock);
	if (g_dom.nheld < PENDING_MAX) {
		g_dom.held[g_dom.nheld].iova = iova;
		g_dom.held[g_dom.nheld].nbytes = nbytes;
		g_dom.nheld += 1;
	}
	pthread_mutex_unlock(&g_dom.lock);
}

static void
held_remove(uint64_t iova, uint64_t nbytes)
{
	pthread_mutex_lock(&g_dom.lock);
	for (uint32_t i = 0; i < g_dom.nheld; ++i) {
		if ((g_dom.held[i].iova == iova) && (g_dom.held[i].nbytes == nbytes)) {
			g_dom.held[i] = g_dom.held[--g_dom.nheld];
			break;
		}
	}
	pthread_mutex_unlock(&g_dom.lock);
}

static int
test_handle(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
	    struct upcie_ipc_hdr *msg, size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds),
	    uint32_t UPCIE_UNUSED(nfds), int *UPCIE_UNUSED(reply_fds),
	    uint32_t *UPCIE_UNUSED(reply_nfds))
{
	struct dom_msg *dm = (void *)msg;

	if (msg->nbytes < sizeof(*dm)) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_dom.lock);
	switch (dm->what) {
	case DOMAIN_QUIT:
		g_quit = 1;
		break;
	case DOMAIN_HOLD:
		g_dom.hold = 1;
		break;
	case DOMAIN_UNHOLD:
		g_dom.hold = 0;
		signal_taker();
		break;
	case DOMAIN_ADMIT_DIRECT:
		g_dom.admit_delegated = 1;
		break;
	case DOMAIN_IN_ORDER:
		g_dom.in_order = 1;
		break;
	case DOMAIN_FDS_LOW:
	case DOMAIN_FDS_HIGH: {
		static struct rlimit was;
		struct rlimit rl;
		DIR *dir = opendir("/proc/self/fd");
		rlim_t nopen = 0;

		if (dm->what == DOMAIN_FDS_HIGH) {
			setrlimit(RLIMIT_NOFILE, &was);
			break;
		}
		while (dir && readdir(dir)) {
			nopen += 1;
		}
		if (dir) {
			closedir(dir);
		}
		getrlimit(RLIMIT_NOFILE, &was);
		rl = was;
		rl.rlim_cur = nopen + UPCIE_SERVER_FDS_RESERVE + UPCIE_SERVER_PARKED_MAX + 4;
		setrlimit(RLIMIT_NOFILE, &rl);
		break;
	}
	case DOMAIN_FDS_PROBE: {
		static int fds[UPCIE_SERVER_PARKED_MAX + UPCIE_SERVER_CONNS_MAX + UPCIE_IPC_RECV_FDS_MAX];
		int n = 0, err = 0;

		for (; n < (int)(sizeof(fds) / sizeof(*fds)); ++n) {
			fds[n] = fcntl(0, F_DUPFD_CLOEXEC, 0);
			if (fds[n] < 0) {
				err = -EMFILE;
				break;
			}
		}
		while (n-- > 0) {
			close(fds[n]);
		}
		pthread_mutex_unlock(&g_dom.lock);
		return err ? err : (int)msg->nbytes;
	}
	case DOMAIN_ABORT:
	case DOMAIN_NO_ABORT:
		g_dom.abort = (dm->what == DOMAIN_ABORT);
		signal_taker();
		break;
	default:
		break;
	}
	dm->counts = g_dom.counts;
	pthread_mutex_unlock(&g_dom.lock);
	// A callback runs with the base's lock held
	dm->counts.outbox_nmsgs = 0;
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		dm->counts.outbox_nmsgs += (g_srv.conns[i].sock >= 0) ? g_srv.conns[i].nout : 0;
	}

	return sizeof(*dm);
}

static int
test_channel_open(void *UPCIE_UNUSED(arg), struct upcie_server_channel *ch,
		  struct upcie_ipc_channel_info *msg, size_t room)
{
	const uint32_t n = msg->hdr.nbytes - (uint32_t)sizeof(*msg);
	uint8_t *payload = (uint8_t *)(msg + 1);
	struct tchan *t;

	// The test domain's payload: bytes it answers with each incremented, or
	// CHANNEL_REFUSE alone, which it refuses
	if ((n == 1) && (payload[0] == CHANNEL_REFUSE)) {
		return -EINVAL;
	}
	if (n > room) {
		return -EMSGSIZE;
	}
	t = calloc(1, sizeof(*t));
	if (!t) {
		return -ENOMEM;
	}
	t->ch = ch;
	ch->domain = t;
	pthread_mutex_lock(&g_dom.lock);
	g_dom.chans[g_dom.nchans++] = t;
	if (g_dom.in_order) {
		msg->flags |= UPCIE_IPC_CHANNEL_FLAG_IN_ORDER;
		g_dom.in_order = 0;
	}
	signal_taker();
	pthread_mutex_unlock(&g_dom.lock);
	for (uint32_t i = 0; i < n; ++i) {
		payload[i] += 1;
	}

	return (int)n;
}

static int
test_channel_close(void *UPCIE_UNUSED(arg), struct upcie_server_channel *ch)
{
	struct tchan *t = ch->domain;

	pthread_mutex_lock(&g_dom.lock);
	t->closing = 1;
	signal_taker();
	pthread_mutex_unlock(&g_dom.lock);

	return -EINPROGRESS;
}

static int
test_release(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn)
{
	int owed = 0;

	pthread_mutex_lock(&g_dom.lock);
	for (uint32_t i = 0; i < g_dom.nchans; ++i) {
		if (g_dom.chans[i]->ch->conn == conn) {
			g_dom.chans[i]->closing = 1;
			g_dom.chans[i]->released = 1;
			owed = 1;
		}
	}
	signal_taker();
	pthread_mutex_unlock(&g_dom.lock);

	return owed ? -EINPROGRESS : 0;
}

/**
 * Check a request the server took, and hand it to the device or complete it
 */
static void
device_take(struct tchan *t, const struct req *r)
{
	struct upcie_server_conn *conn = t->ch->conn;
	struct cpl c = {.hdr = {.tag = r->hdr.tag}};
	uint32_t pattern = (r->hdr.nslots == 2) ? ((const struct req_long *)r)->pattern : r->pattern;
	struct upcie_server_map *held = NULL;
	uint32_t access = 0;
	uint64_t iova = 0;
	int err;

	switch (r->opcode) {
	case OP_FILL:
	case OP_ERASE:
		access = UPCIE_IPC_DMA_MAP_FLAG_WRITE;
		break;
	case OP_SUM:
		access = UPCIE_IPC_DMA_MAP_FLAG_READ;
		break;
	default:
		c.hdr.error = EINVAL;
		upcie_server_channel_complete(t->ch, &c);
		return;
	}
	if ((r->opcode == OP_ERASE) && conn->mediated) {
		c.hdr.error = EPERM;
		upcie_server_channel_complete(t->ch, &c);
		return;
	}
	err = upcie_server_region_get(conn, &r->buf, access, &iova, &held);
	if (err) {
		c.hdr.error = (uint32_t)-err;
		upcie_server_channel_complete(t->ch, &c);
		return;
	}
	held_add(iova, r->buf.nbytes);
	t->pending[t->npending++] = (struct pending){
		.held = held,
		.tag = r->hdr.tag,
		.opcode = r->opcode,
		.pattern = pattern,
		.iova = iova,
		.nbytes = r->buf.nbytes,
	};
}

/**
 * Carry out what the device holds of a channel, and complete it
 */
static uint32_t
device_run(struct tchan *t)
{
	uint32_t n = t->npending;

	for (uint32_t i = 0; i < n; ++i) {
		struct pending *p = &t->pending[i];
		struct cpl c = {.hdr = {.tag = p->tag}};
		uint8_t *mem = (void *)(uintptr_t)p->iova;
		uint32_t sum = 0;

		switch (p->opcode) {
		case OP_FILL:
			memset(mem, (int)p->pattern, p->nbytes);
			break;
		case OP_ERASE:
			memset(mem, 0, p->nbytes);
			break;
		case OP_SUM:
			for (uint64_t j = 0; j < p->nbytes; ++j) {
				sum += mem[j];
			}
			c.hdr.status = sum;
			break;
		}
		held_remove(p->iova, p->nbytes);
		upcie_server_region_put(p->held);
		upcie_server_channel_complete(t->ch, &c);
	}
	pthread_mutex_lock(&g_dom.lock);
	g_dom.counts.device_ops += n;
	pthread_mutex_unlock(&g_dom.lock);
	t->npending = 0;

	return n;
}

/**
 * Take back what the device holds of a channel without carrying it out, and
 * complete it as aborted
 */
static void
device_abort(struct tchan *t)
{
	for (uint32_t i = 0; i < t->npending; ++i) {
		struct pending *p = &t->pending[i];
		struct cpl c = {.hdr = {.tag = p->tag, .error = ECANCELED}};

		held_remove(p->iova, p->nbytes);
		upcie_server_region_put(p->held);
		upcie_server_channel_complete(t->ch, &c);
	}
	t->npending = 0;
}

/**
 * Remove a channel the device is done with, and tell the base; never with
 * g_dom.lock held, since the base's lock is taken
 */
static void
device_finish(struct tchan *t)
{
	struct upcie_server_conn *conn = t->ch->conn;
	int released = t->released, last = 1;

	pthread_mutex_lock(&g_dom.lock);
	for (uint32_t i = 0; i < g_dom.nchans; ++i) {
		if (g_dom.chans[i] == t) {
			g_dom.chans[i] = g_dom.chans[--g_dom.nchans];
			break;
		}
	}
	for (uint32_t i = 0; i < g_dom.nchans; ++i) {
		last &= (g_dom.chans[i]->ch->conn != conn);
	}
	pthread_mutex_unlock(&g_dom.lock);
	free(t);

	if (!released || last) {
		upcie_server_done(&g_srv, conn, 0);
	}
}

static void *
device_main(void *UPCIE_UNUSED(arg))
{
	struct tchan *chans[UPCIE_SERVER_CONNS_MAX * UPCIE_SERVER_CHANNELS_MAX];
	static struct req_long reqs[TAKE_MAX];

	for (;;) {
		uint32_t nchans, work = 0;
		uint64_t events;
		int hold, aborting;

		pthread_mutex_lock(&g_dom.lock);
		if (g_dom.stop) {
			pthread_mutex_unlock(&g_dom.lock);
			break;
		}
		events = g_dom.events;
		nchans = g_dom.nchans;
		memcpy(chans, g_dom.chans, nchans * sizeof(*chans));
		hold = g_dom.hold;
		aborting = g_dom.abort;
		pthread_mutex_unlock(&g_dom.lock);

		for (uint32_t i = 0; i < nchans; ++i) {
			struct tchan *t = chans[i];
			int closing;

			pthread_mutex_lock(&g_dom.lock);
			closing = t->closing;
			pthread_mutex_unlock(&g_dom.lock);

			if (!closing && !t->broken) {
				int n = upcie_server_channel_take(t->ch, reqs, TAKE_MAX);

				if (upcie_server_channel_entry_nbytes(t->ch) != sizeof(*reqs)) {
					n = -EPROTO;
				}

				if (n < 0) {
					t->broken = 1;
					upcie_server_channel_broken(t->ch);
				}
				for (int j = 0; j < n; ++j) {
					device_take(t, &reqs[j].r);
				}
				work += (n > 0) ? (uint32_t)n : 0;
			}
			if (closing && aborting) {
				device_abort(t);
			}
			if (!hold) {
				work += device_run(t);
			}
			upcie_server_channel_publish(t->ch);
			if (closing && !t->npending) {
				device_finish(t);
				work += 1;
			}
		}
		if (work) {
			continue;
		}

		{
			int idle = 1;

			for (uint32_t i = 0; i < nchans; ++i) {
				idle &= chans[i]->broken || upcie_server_channel_idle(chans[i]->ch);
			}
			if (idle) {
				static struct pollfd pfds[UPCIE_SERVER_CONNS_MAX * UPCIE_SERVER_CHANNELS_MAX + 1];
				char drain[64];
				nfds_t npfds = 0;
				uint64_t now;

				pfds[npfds++] = (struct pollfd){.fd = g_dom.pipe[0], .events = POLLIN};
				for (uint32_t i = 0; i < nchans; ++i) {
					if (!chans[i]->broken) {
						pfds[npfds++] = (struct pollfd){
							.fd = upcie_server_channel_wake_fd(chans[i]->ch),
							.events = POLLIN};
					}
				}
				pthread_mutex_lock(&g_dom.lock);
				now = g_dom.events;
				pthread_mutex_unlock(&g_dom.lock);
				// Long, so that a wake-up the protocol loses shows as a stall
				if (now == events) {
					poll(pfds, npfds, 1000);
				}
				while (read(g_dom.pipe[0], drain, sizeof(drain)) > 0) {
				}
			}
			for (uint32_t i = 0; i < nchans; ++i) {
				int n = chans[i]->broken ? 0 : upcie_server_channel_drain(chans[i]->ch);

				if (n < 0) {
					chans[i]->broken = 1;
					upcie_server_channel_broken(chans[i]->ch);
				}
				pthread_mutex_lock(&g_dom.lock);
				g_dom.counts.wakes += (n > 0) ? (uint32_t)n : 0;
				pthread_mutex_unlock(&g_dom.lock);
			}
			for (uint32_t i = 0; i < nchans; ++i) {
				upcie_server_channel_resume(chans[i]->ch);
			}
		}
	}

	return NULL;
}

static void
serve(void)
{
	static struct dmamem dmem;
	static struct dmamem_heap heap;
	struct upcie_server *srv = &g_srv;
	size_t desc_offset = 0;
	pthread_t device;

	if (upcie_server_init(srv) || pipe2(g_dom.pipe, O_NONBLOCK | O_CLOEXEC) ||
	    pthread_create(&device, NULL, device_main, NULL)) {
		_exit(2);
	}
	if (dmamem_from_memfd(&dmem, NULL, SERVER_HEAP_NBYTES, 4096) ||
	    dmamem_heap_init(&heap, &dmem, 4096) ||
	    dmamem_heap_alloc(&heap, hostmem_shared_desc_nbytes(0), &desc_offset) ||
	    hostmem_shared_desc_fill_arithmetic(dmamem_heap_at_va(&heap, desc_offset),
						SERVER_HEAP_NBYTES, dmem.base_iova)) {
		_exit(2);
	}
	srv->heap = &heap;
	srv->heap_desc_offset = desc_offset;
	srv->aspace_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (srv->aspace_fd < 0) {
		_exit(2);
	}
	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	srv->aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	srv->aspaces[0].ioas_id = 7;
	srv->pin_max_nbytes = SERVER_PIN_MAX_NBYTES;

	snprintf(srv->devs[0].status.bdf, sizeof(srv->devs[0].status.bdf), "0000:00:00.0");
	srv->devs[0].status.backend = UPCIE_IPC_BACKEND_VFIO_CDEV;
	srv->devs[0].status.iommu_group = -1;
	srv->ndevs = 1;

	srv->ops = (struct upcie_server_aspace_ops){.dma_map = test_dma_map,
						    .dma_unmap = test_dma_unmap};
	srv->domain = (struct upcie_server_domain){
		.name = SERVER_DOMAIN,
		.handle = test_handle,
		.release = test_release,
		.sq_slot_nbytes = sizeof(struct req),
		.cq_slot_nbytes = sizeof(struct cpl),
		.sq_entry_slots_max = 2,
		.ring_nslots_max = 8192,
		.channel_open = test_channel_open,
		.channel_close = test_channel_close,
	};
	srv->admit = test_admit;

	if (upcie_server_listen(srv, g_path)) {
		_exit(2);
	}
	while (!g_quit) {
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 2];
		int n = upcie_server_pollfds(srv, pfds, UPCIE_SERVER_CONNS_MAX + 2);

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

	pthread_mutex_lock(&g_dom.lock);
	g_dom.hold = 0;
	pthread_mutex_unlock(&g_dom.lock);
	upcie_server_term(srv);
	pthread_mutex_lock(&g_dom.lock);
	g_dom.stop = 1;
	signal_taker();
	pthread_mutex_unlock(&g_dom.lock);
	pthread_join(device, NULL);
	_exit(0);
}

/**
 * A client: a connection, attached to the device, with a channel
 */
struct client {
	struct upcie_ipc_conn conn;
	struct upcie_ipc_attach attach;
	struct upcie_ipc_channel chan;
};


/**
 * Memory of a client's, mapped into the server as a region
 */
struct buf {
	int fd;
	uint8_t *va;
	uint64_t nbytes;
	uint64_t iova; ///< The server's choice, which a mediated client needs only to unmap
	uint64_t region;
};

static int
domain_send(struct upcie_ipc_conn *conn, uint8_t what, struct counts *counts)
{
	struct dom_msg dm = {.hdr = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(dm)},
			     .what = what};
	int err = upcie_ipc_conn_request(conn, &dm.hdr, sizeof(dm), NULL, 0, NULL, NULL);

	if (err) {
		printf("# FAILED: domain message '%c'; err(%d)\n", what, err);
	} else if (counts) {
		*counts = dm.counts;
	}

	return err;
}

static int
client_open(struct client *c, int with_chan)
{
	int heap_fd = -1, aspace_fd = -1, err;

	memset(c, 0, sizeof(*c));
	c->chan.fd = -1;
	err = upcie_ipc_conn_open(&c->conn, g_path);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_open(); err(%d)\n", err);
		return err;
	}
	err = upcie_ipc_conn_attach(&c->conn, 0, &c->attach, &heap_fd, &aspace_fd);
	if (heap_fd >= 0) {
		close(heap_fd);
	}
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
	if (err) {
		printf("# FAILED: upcie_ipc_conn_attach(); err(%d)\n", err);
		return err;
	}
	if (!with_chan) {
		return 0;
	}
	err = upcie_ipc_conn_channel_create(&c->conn, 0, SERVER_SQ_NSLOTS, SERVER_CQ_NSLOTS,
					    &c->chan);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_channel_create(); err(%d)\n", err);
	}

	return err;
}

static void
client_close(struct client *c)
{
	if (c->chan.mem) {
		upcie_ipc_conn_channel_destroy(&c->conn, &c->chan);
	}
	upcie_ipc_conn_close(&c->conn);
}

static int
buf_map(struct client *c, struct buf *b, uint64_t nbytes, uint32_t flags)
{
	struct upcie_ipc_dma_map map = {.flags = flags, .size = nbytes};
	int err;

	memset(b, 0, sizeof(*b));
	b->nbytes = nbytes;
	b->fd = memfd_create("upcie-test-buf", MFD_CLOEXEC);
	if ((b->fd < 0) || ftruncate(b->fd, (off_t)nbytes)) {
		return -errno;
	}
	b->va = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
	if (b->va == MAP_FAILED) {
		err = -errno;
		close(b->fd);
		return err;
	}
	err = upcie_ipc_conn_dma_map(&c->conn, &map, b->fd);
	if (err) {
		munmap(b->va, nbytes);
		close(b->fd);
		return err;
	}
	b->iova = map.address;
	b->region = map.region;

	return 0;
}

static int
buf_unmap(struct client *c, struct buf *b)
{
	int err = upcie_ipc_conn_dma_unmap(&c->conn, b->region);

	if (!err) {
		munmap(b->va, b->nbytes);
		close(b->fd);
	}

	return err;
}

static struct req
req_make(uint64_t tag, uint32_t opcode, uint32_t pattern, uint64_t region, uint64_t offset,
	 uint64_t nbytes)
{
	return (struct req){
		.hdr = {.tag = tag, .nslots = 1},
		.opcode = opcode,
		.pattern = pattern,
		.buf = {.region = region, .offset = offset, .nbytes = nbytes},
	};
}

/**
 * Wait until cond() holds, for up to a second
 */
#define WAIT_FOR(cond)                                                                  \
	({                                                                              \
		int __ok = 0;                                                           \
		for (int __i = 0; __i < 1000; ++__i) {                                  \
			if (cond) {                                                     \
				__ok = 1;                                               \
				break;                                                  \
			}                                                               \
			usleep(1000);                                                   \
		}                                                                       \
		__ok;                                                                   \
	})

/**
 * Reap n completions into cpls, waiting up to a second for each
 */
static int
reap_n(struct client *c, struct cpl *cpls, uint32_t n)
{
	uint32_t got = 0;

	while (got < n) {
		int rc = upcie_ipc_channel_reap(&c->chan, cpls + got, n - got);

		if (rc < 0) {
			printf("# FAILED: upcie_ipc_channel_reap(); err(%d)\n", rc);
			return rc;
		}
		got += (uint32_t)rc;
		if ((got < n) && upcie_ipc_channel_wait(&c->chan, 1000)) {
			printf("# FAILED: %u of %u completions\n", got, n);
			return -ETIMEDOUT;
		}
	}

	return 0;
}

/**
 * Place one request, reap its completion, and check that it carries its tag
 */
static int
run_one(struct client *c, struct req r, struct cpl *out)
{
	int rc = upcie_ipc_channel_place(&c->chan, &r, 1);

	if (rc != 1) {
		printf("# FAILED: upcie_ipc_channel_place(); rc(%d)\n", rc);
		return -1;
	}
	if (reap_n(c, out, 1)) {
		return -1;
	}
	if (out->hdr.tag != r.hdr.tag) {
		printf("# FAILED: tag(%" PRIu64 ") of request(%" PRIu64 ")\n", out->hdr.tag,
		       r.hdr.tag);
		return -1;
	}

	return 0;
}



static int
domain_say(uint8_t what)
{
	struct upcie_ipc_conn conn;
	int err = upcie_ipc_conn_open(&conn, g_path);

	if (!err) {
		err = domain_send(&conn, what, NULL);
		upcie_ipc_conn_close(&conn);
	}

	return err;
}



/**
 * The domain takes a payload with CHANNEL_CREATE, answers with one, and its
 * refusal leaves no channel
 */
static int
test_a_channel_carries_the_domains_payload(void)
{
	const uint8_t sent[3] = {1, 2, 3}, refuse = CHANNEL_REFUSE;
	uint8_t got[3] = {0}, small[2];
	uint32_t got_nbytes = sizeof(got), small_nbytes = sizeof(small);
	struct upcie_ipc_channel chan;
	struct client c;
	int err, ret = -1;

	if (client_open(&c, 0)) {
		return -1;
	}
	err = upcie_ipc_conn_channel_create_with(&c.conn, 0, 0, 0, sent, sizeof(sent), got,
						 &got_nbytes, &chan);
	if (err || (got_nbytes != 3) || (got[0] != 2) || (got[1] != 3) || (got[2] != 4)) {
		printf("# FAILED: the payloads; err(%d) nbytes(%u)\n", err, got_nbytes);
		goto out;
	}
	if (upcie_ipc_conn_channel_destroy(&c.conn, &chan)) {
		goto out;
	}
	err = upcie_ipc_conn_channel_create_with(&c.conn, 0, 0, 0, &refuse, 1, NULL, NULL, &chan);
	if ((err != -EINVAL) || (chan.fd != -1)) {
		printf("# FAILED: a refused payload; err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_channel_create_with(&c.conn, 0, 0, 0, sent, sizeof(sent), small,
						 &small_nbytes, &chan);
	if ((err != -EMSGSIZE) || (chan.fd != -1)) {
		printf("# FAILED: a reply payload longer than the room; err(%d)\n", err);
		goto out;
	}
	// The refused channel was destroyed before its wake socket closed
	usleep(100 * 1000);
	if (domain_send(&c.conn, DOMAIN_COUNTS, NULL)) {
		printf("# FAILED: the connection after a refused reply\n");
		goto out;
	}
	ret = 0;
out:
	client_close(&c);
	return ret;
}

/**
 * UPCIE_IPC_CHANNEL_FLAG_IN_ORDER reaches the client when the domain sets it
 * in channel_open, and only then, whatever the command's flags hold
 */
static int
test_a_channel_is_in_order_when_the_domain_says_so(void)
{
	struct upcie_ipc_channel_info raw = {
		.hdr = {.op = UPCIE_IPC_OP_CHANNEL_CREATE, .nbytes = sizeof(raw)},
		.flags = UPCIE_IPC_CHANNEL_FLAG_IN_ORDER,
	};
	int fds[UPCIE_IPC_FDS_MAX];
	struct upcie_ipc_channel chan;
	uint32_t nfds = 0;
	struct client c;
	int err, ret = -1;

	if (client_open(&c, 1)) {
		return -1;
	}
	if (c.chan.info.flags) {
		printf("# FAILED: flags(0x%x) of a channel the domain set none for\n",
		       c.chan.info.flags);
		goto out;
	}
	if (domain_say(DOMAIN_IN_ORDER)) {
		goto out;
	}
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chan);
	if (err) {
		printf("# FAILED: a second channel; err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_channel_destroy(&c.conn, &chan);
	if (err || (chan.info.flags != UPCIE_IPC_CHANNEL_FLAG_IN_ORDER)) {
		printf("# FAILED: flags(0x%x) of a channel the domain set in order; err(%d)\n",
		       chan.info.flags, err);
		goto out;
	}
	err = upcie_ipc_conn_request(&c.conn, &raw.hdr, sizeof(raw), NULL, 0, fds, &nfds);
	if (err || raw.flags) {
		printf("# FAILED: flags(0x%x) after a command that set them; err(%d)\n", raw.flags,
		       err);
		goto out;
	}
	raw.hdr.op = UPCIE_IPC_OP_CHANNEL_DESTROY;
	raw.hdr.nbytes = sizeof(raw);
	err = upcie_ipc_conn_request(&c.conn, &raw.hdr, sizeof(raw), NULL, 0, NULL, NULL);
	if (err) {
		printf("# FAILED: destroy of the raw channel; err(%d)\n", err);
		goto out;
	}
	ret = 0;
out:
	upcie_ipc_fds_close(fds, &nfds);
	client_close(&c);
	return ret;
}

static int
test_channels_need_attach_and_powers_of_two(void)
{
	struct upcie_ipc_channel chan;
	struct client c;
	int err, ret = -1;

	memset(&c, 0, sizeof(c));
	if (upcie_ipc_conn_open(&c.conn, g_path)) {
		return -1;
	}
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chan);
	if (err != -EPERM) {
		printf("# FAILED: unattached; err(%d)\n", err);
		goto out;
	}
	upcie_ipc_conn_close(&c.conn);
	if (client_open(&c, 0)) {
		return -1;
	}
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 3, 0, &chan);
	if (err != -EINVAL) {
		printf("# FAILED: 3 entries; err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chan);
	if (err || (chan.info.sq_nslots != UPCIE_SERVER_RING_NSLOTS) ||
	    (chan.info.sq_slot_nbytes != sizeof(struct req)) ||
	    (chan.info.cq_slot_nbytes != sizeof(struct cpl))) {
		printf("# FAILED: default; err(%d) sq_nslots(%u)\n", err, chan.info.sq_nslots);
		goto out;
	}
	err = upcie_ipc_conn_channel_destroy(&c.conn, &chan);
	if (err) {
		printf("# FAILED: destroy; err(%d)\n", err);
		goto out;
	}
	// The domain raised the most slots of a ring to 8192
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 16384, 8192, &chan);
	if (err || (chan.info.sq_nslots != 8192) || (chan.info.cq_nslots != 8192) ||
	    upcie_ipc_conn_channel_destroy(&c.conn, &chan)) {
		printf("# FAILED: rings of the domain's most; err(%d) sq_nslots(%u)\n", err,
		       chan.info.sq_nslots);
		goto out;
	}
	ret = 0;
out:
	upcie_ipc_conn_close(&c.conn);
	return ret;
}



/**
 * A client has as many channels as a GPU device server has queues per client, 32, and the next
 * one is refused
 */
static int
test_a_client_has_32_channels(void)
{
	static struct upcie_ipc_channel chans[UPCIE_SERVER_CHANNELS_MAX + 1];
	struct client c;
	int err, n = 0, ret = -1;

	if (UPCIE_SERVER_CHANNELS_MAX < 32) {
		printf("# FAILED: UPCIE_SERVER_CHANNELS_MAX(%d)\n", UPCIE_SERVER_CHANNELS_MAX);
		return -1;
	}
	if (client_open(&c, 0)) {
		return -1;
	}
	for (; n < UPCIE_SERVER_CHANNELS_MAX; ++n) {
		err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chans[n]);
		if (err) {
			printf("# FAILED: channel %d; err(%d)\n", n, err);
			goto out;
		}
	}
	err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chans[n]);
	if (err != -ENOSPC) {
		printf("# FAILED: one channel too many; err(%d)\n", err);
		n += !err;
		goto out;
	}
	ret = 0;
out:
	while (n-- > 0) {
		if (upcie_ipc_conn_channel_destroy(&c.conn, &chans[n])) {
			ret = -1;
		}
	}
	upcie_ipc_conn_close(&c.conn);
	return ret;
}

/**
 * Channels stop at a reserve below the server's descriptor limit, which leaves
 * the server room to accept another client and take its memory
 */
static int
test_channels_leave_descriptors_for_others(void)
{
	static struct upcie_ipc_channel chans[UPCIE_SERVER_CHANNELS_MAX];
	struct client c, other;
	struct buf b;
	int err = 0, n = 0, ret = -1;

	if (client_open(&c, 0) || domain_send(&c.conn, DOMAIN_FDS_LOW, NULL)) {
		return -1;
	}
	for (; n < UPCIE_SERVER_CHANNELS_MAX; ++n) {
		err = upcie_ipc_conn_channel_create(&c.conn, 0, 0, 0, &chans[n]);
		if (err) {
			break;
		}
	}
	if ((err != -EMFILE) || !n) {
		printf("# FAILED: %d channels under a low limit; err(%d)\n", n, err);
		goto out;
	}
	// Room for every descriptor the base may park, and a client's message besides
	if (domain_send(&c.conn, DOMAIN_FDS_PROBE, NULL)) {
		printf("# FAILED: the channels took the room for parked descriptors\n");
		goto out;
	}
	if (client_open(&other, 0) ||
	    buf_map(&other, &b, BUF_NBYTES, UPCIE_IPC_DMA_MAP_FLAG_WRITE) || buf_unmap(&other, &b)) {
		printf("# FAILED: another client at the limit\n");
		goto out;
	}
	upcie_ipc_conn_close(&other.conn);
	ret = 0;
out:
	while (n-- > 0) {
		upcie_ipc_conn_channel_destroy(&c.conn, &chans[n]);
	}
	domain_send(&c.conn, DOMAIN_FDS_HIGH, NULL);
	upcie_ipc_conn_close(&c.conn);
	return ret;
}

static int
test_channel_memory_is_sealed(void)
{
	struct client c;
	int ret = 0;

	if (client_open(&c, 1)) {
		return -1;
	}
	if (!ftruncate(c.chan.fd, 0) || (errno != EPERM) ||
	    !ftruncate(c.chan.fd, (off_t)c.chan.mem_nbytes * 4) || (errno != EPERM)) {
		printf("# FAILED: the client could resize the channel's memory\n");
		ret = -1;
	}
	client_close(&c);

	return ret;
}

static int
test_requests_complete_with_their_tags(void)
{
	const uint32_t n = 6;
	struct req reqs[6];
	struct cpl cpls[6];
	struct client c;
	struct buf b;
	int ret = -1;

	if (client_open(&c, 1) ||
	    buf_map(&c, &b, BUF_NBYTES, UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE)) {
		return -1;
	}
	for (uint32_t i = 0; i < n; ++i) {
		reqs[i] = req_make(100 + i, OP_FILL, 0x10 + i, b.region, i * 4096ULL, 4096);
	}
	if ((upcie_ipc_channel_place(&c.chan, reqs, n) != (int)n) || reap_n(&c, cpls, n)) {
		goto out;
	}
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t j = (uint32_t)(cpls[i].hdr.tag - 100);

		if ((j >= n) || cpls[i].hdr.error || (b.va[j * 4096] != 0x10 + j) ||
		    (b.va[j * 4096 + 4095] != 0x10 + j)) {
			printf("# FAILED: completion %u: tag(%" PRIu64 ") error(%u)\n", i,
			       cpls[i].hdr.tag, cpls[i].hdr.error);
			goto out;
		}
	}
	if (run_one(&c, req_make(7, OP_SUM, 0, b.region, 4096, 4096), cpls) ||
	    cpls[0].hdr.error || (cpls[0].hdr.status != 0x11 * 4096)) {
		printf("# FAILED: sum; error(%u) status(%u)\n", cpls[0].hdr.error,
		       cpls[0].hdr.status);
		goto out;
	}
	ret = buf_unmap(&c, &b);
out:
	client_close(&c);
	return ret;
}










struct unhold_later {
	pthread_t thread;
	int delay_ms;
};

















/**
 * Every mapping and heap allocation is a region, also one the device reaches
 * through a description. The domain holds a region outside requests, as under
 * a queue, which keeps it from being unmapped or freed, and it enters memory
 * of its own, which requests name as they name the client's
 */
#define FAKE_HEAP_USED 12345


























struct done_later {
	struct upcie_server *srv;
	struct upcie_server_conn *conn;
	int err;
};






struct recover_later {
	struct upcie_server *srv;
	int err;
};



struct wait_later {
	struct upcie_ipc_channel *chan;
	uint64_t count; ///< For upcie_ipc_channel_wait_for(), or 0 for upcie_ipc_channel_wait()
	int err;
	int done;
};







/**
 * A TCP socket whose close() waits LINGER_SECONDS, as a peer can send one:
 * its send buffer is full, its peer reads nothing, and it is set to linger
 */
#define LINGER_SECONDS 3





















#define BLOB_NBYTES 64





int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"a_client_has_32_channels", test_a_client_has_32_channels},
		{"channels_leave_descriptors_for_others",
		 test_channels_leave_descriptors_for_others},
		{"a_channel_carries_the_domains_payload",
		 test_a_channel_carries_the_domains_payload},
		{"a_channel_is_in_order_when_the_domain_says_so",
		 test_a_channel_is_in_order_when_the_domain_says_so},
		{"channels_need_attach_and_powers_of_two",
		 test_channels_need_attach_and_powers_of_two},
		{"channel_memory_is_sealed", test_channel_memory_is_sealed},
		{"requests_complete_with_their_tags", test_requests_complete_with_their_tags},
	};
	char dir[] = "/tmp/upcie-test-channel-XXXXXX";
	int nfailed = 0, status = 0;
	pid_t pid;

	assert(mkdtemp(dir));
	snprintf(g_path, sizeof(g_path), "%s/server.sock", dir);

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		serve();
	}
	for (int i = 0; (i < 1000) && access(g_path, F_OK); ++i) {
		usleep(1000);
	}

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int err = tests[i].fn();

		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		nfailed += err ? 1 : 0;
	}

	if (domain_say(DOMAIN_QUIT)) {
		kill(pid, SIGTERM);
	}
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("# FAILED: the server exited with status(0x%x)\n", status);
		nfailed += 1;
	}
	rmdir(dir);

	return nfailed ? 1 : 0;
}
