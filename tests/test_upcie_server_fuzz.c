// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Send the server base messages from a seeded generator
 * =====================================================
 *
 * A server is forked that serves two devices with no hardware behind them:
 * device 0 in an IOMMU address space that maps whatever it is given, device 1
 * in one without an IOMMU, where clients report physical addresses. Its domain
 * echoes messages and serves channels by completing each request it takes.
 * It admits every client fully, except that some connections, at fixed
 * positions in their order, are admitted mediated or as observers.
 *
 * The client sends messages of three kinds: random bytes; a header with an
 * operation, lengths, flags and a device drawn from values the server meets at
 * its edges, then random bytes; and the message of an operation, filled in as
 * a client would, with a field or two set to such a value. It names regions,
 * heap offsets and channels the server handed out earlier, sends descriptors
 * with some messages, too many with a few, and writes random requests and
 * indices into the rings of its channels. It closes the connection now and
 * then, and opens another, with or without VERSION and ATTACH first.
 *
 * Every command the server reads must be answered, or the connection closed.
 * A MAP_REPORT shorter than the pages it counts must fail; the client sends
 * such reports right after a domain message that leaves valid pages in the
 * server's buffer, where an over-read stays unseen by AddressSanitizer. The
 * domain takes requests into memory sized for each batch, so that a request
 * longer than the channel allows overflows it. Every so often a new client
 * checks that the server still answers VERSION, ATTACH and STATUS. At the end
 * the server exits on its own, so that a leak shows when it runs under
 * AddressSanitizer.
 *
 * The seed fixes the messages until the server's taking from a ring decides
 * the client's next step, which it does by timing.
 *
 * Usage: test_upcie_server_fuzz [seed [messages]]
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <sys/wait.h>

#define SRV_MSG_NBYTES_MAX (16 * 1024)
#define SRV_HEAP_NBYTES (2 * 1024 * 1024)
#define SRV_BAR0_NBYTES (1024 * 1024)
#define SRV_EXPORT_NBYTES 4096
#define SRV_IOAS_ID 7
#define SRV_PIN_MAX_NBYTES (1024 * 1024)
#define SRV_SQ_SLOT_NBYTES 32
#define SRV_CQ_SLOT_NBYTES 16
#define SRV_SQ_ENTRY_SLOTS_MAX 4
#define SRV_RING_NSLOTS_MAX 64
#define SRV_CHANS_MAX 256
#define SRV_TAKE_MAX 16

/** A domain message with it after the header stops the server */
#define QUIT_MAGIC 0x74697571207a7a66ULL
#define ALARM_S 30 ///< Re-armed at each step, so that a hang ends the test
#define SEED_DEFAULT 0x75706369657a7a66ULL
#define MSGS_DEFAULT 30000
#define CHECK_EVERY 500
#define REPLY_WAIT_MS 3000
#define SEND_NBYTES_MAX (72 * 1024)
#define POOL_MAX 64
#define CHANS_MAX 8
#define MEMFD_NBYTES (64 * 1024)

static char g_path[108];

/**
 * How the server admits the connection that is number k in the order the
 * client opens them; the client counts alike, so both agree
 */
static enum upcie_server_admit
admit_of(uint64_t k)
{
	if ((k % 11) == 5) {
		return UPCIE_SERVER_ADMIT_OBSERVER;
	}
	if ((k % 7) == 3) {
		return UPCIE_SERVER_ADMIT_MEDIATED;
	}

	return UPCIE_SERVER_ADMIT_FULL;
}

/*
 * The server
 */

struct srv_chan {
	struct upcie_server_channel *ch;
	int broken;
};

static struct upcie_server g_srv;
static struct srv_chan g_chans[SRV_CHANS_MAX];
static uint64_t g_admitted;
static int g_quit;
static int g_bar0 = -1;

static enum upcie_server_admit
srv_admit(void *UPCIE_UNUSED(arg), const struct ucred *UPCIE_UNUSED(cred))
{
	return admit_of(g_admitted++);
}

static int
srv_attach(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
	   uint32_t UPCIE_UNUSED(dev_index), uint8_t UPCIE_UNUSED(arrangement))
{
	return 0;
}

static int
srv_dma_map(void *UPCIE_UNUSED(arg), int UPCIE_UNUSED(fd),
	    const struct upcie_ipc_dma_map *UPCIE_UNUSED(cmd), uint8_t UPCIE_UNUSED(aspace),
	    enum upcie_ipc_iova_policy UPCIE_UNUSED(policy), uint64_t *UPCIE_UNUSED(iova),
	    uint64_t *desc_offset, uint64_t *cookie)
{
	*desc_offset = 0;
	*cookie = 1;

	return 0;
}

static int
srv_dma_unmap(void *UPCIE_UNUSED(arg), const struct upcie_server_map *UPCIE_UNUSED(map))
{
	return 0;
}

static int
srv_handle(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
	   struct upcie_ipc_hdr *msg, size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds),
	   uint32_t UPCIE_UNUSED(nfds), int *UPCIE_UNUSED(reply_fds),
	   uint32_t *UPCIE_UNUSED(reply_nfds))
{
	uint64_t magic = 0;

	if (msg->nbytes >= sizeof(*msg) + sizeof(magic)) {
		memcpy(&magic, (uint8_t *)msg + sizeof(*msg), sizeof(magic));
	}
	if (magic == QUIT_MAGIC) {
		g_quit = 1;
	}

	return (int)msg->nbytes;
}

static int
srv_region_info(void *UPCIE_UNUSED(arg), uint32_t UPCIE_UNUSED(dev_index),
		struct vfio_region_info *info, size_t UPCIE_UNUSED(info_nbytes), int *fd)
{
	if (info->index != VFIO_PCI_BAR0_REGION_INDEX) {
		return -EINVAL;
	}
	memset(info, 0, sizeof(*info));
	info->argsz = sizeof(*info);
	info->index = VFIO_PCI_BAR0_REGION_INDEX;
	info->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
		      VFIO_REGION_INFO_FLAG_MMAP;
	info->size = SRV_BAR0_NBYTES;
	*fd = g_bar0;

	return sizeof(*info);
}

static int
srv_region_export(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
		  uint32_t UPCIE_UNUSED(dev_index), uint32_t index, uint64_t offset,
		  uint64_t nbytes, int *fd)
{
	if ((index != VFIO_PCI_BAR0_REGION_INDEX) || (offset > SRV_EXPORT_NBYTES) ||
	    (nbytes > SRV_EXPORT_NBYTES - offset)) {
		return -EACCES;
	}
	*fd = memfd_create("upcie-fuzz-export", MFD_CLOEXEC);
	if (*fd < 0) {
		return -EIO;
	}
	if (ftruncate(*fd, (off_t)SRV_EXPORT_NBYTES)) {
		close(*fd);
		*fd = -1;
		return -EIO;
	}

	return 0;
}

static int
srv_reset(void *UPCIE_UNUSED(arg), uint32_t UPCIE_UNUSED(dev_index))
{
	return 0;
}

static int
srv_release(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn)
{
	for (int i = 0; i < SRV_CHANS_MAX; ++i) {
		if (g_chans[i].ch && (g_chans[i].ch->conn == conn)) {
			g_chans[i].ch = NULL;
		}
	}

	return 0;
}

static int
srv_status(void *UPCIE_UNUSED(arg), void *buf, size_t nbytes)
{
	uint64_t admitted = g_admitted;

	if (nbytes < sizeof(admitted)) {
		return -EMSGSIZE;
	}
	memcpy(buf, &admitted, sizeof(admitted));

	return sizeof(admitted);
}

static int
srv_channel_open(void *UPCIE_UNUSED(arg), struct upcie_server_channel *ch,
		 struct upcie_ipc_channel_info *UPCIE_UNUSED(msg), size_t UPCIE_UNUSED(room))
{
	for (int i = 0; i < SRV_CHANS_MAX; ++i) {
		if (!g_chans[i].ch) {
			g_chans[i].ch = ch;
			g_chans[i].broken = 0;
			return 0;
		}
	}

	return -ENOSPC;
}

static int
srv_channel_close(void *UPCIE_UNUSED(arg), struct upcie_server_channel *ch)
{
	for (int i = 0; i < SRV_CHANS_MAX; ++i) {
		if (g_chans[i].ch == ch) {
			g_chans[i].ch = NULL;
		}
	}

	return 0;
}

/**
 * Take what a client wrote into a channel's rings, and complete each request
 * with its tag; a client that broke the rules of its rings loses its connection
 *
 * Takes in batches of 1 to SRV_TAKE_MAX requests into memory of exactly that
 * many entries, so that a request written past its entry overflows it.
 */
static void
srv_channel_serve(struct srv_chan *sc)
{
	static uint32_t turn;
	size_t stride = upcie_server_channel_entry_nbytes(sc->ch);
	uint32_t max;
	uint8_t *entries;
	int n;

	if (upcie_server_channel_drain(sc->ch) < 0) {
		sc->broken = 1;
		upcie_server_channel_broken(sc->ch);
		return;
	}
	do {
		max = 1 + (turn++ % SRV_TAKE_MAX);
		entries = malloc(max * stride);
		if (!entries) {
			_exit(5);
		}
		n = upcie_server_channel_take(sc->ch, entries, max);
		if (n < 0) {
			free(entries);
			sc->broken = 1;
			upcie_server_channel_broken(sc->ch);
			return;
		}
		for (int i = 0; i < n; ++i) {
			uint8_t cpl[SRV_CQ_SLOT_NBYTES] = {0};

			memcpy(cpl, entries + (size_t)i * stride, sizeof(uint64_t));
			upcie_server_channel_complete(sc->ch, cpl);
		}
		free(entries);
		upcie_server_channel_publish(sc->ch);
	} while ((uint32_t)n == max);
}

/**
 * Set up the server and serve until a client sends QUIT_MAGIC; never returns
 */
static void
serve(void)
{
	static struct dmamem dmem;
	static struct dmamem_heap heap;
	struct upcie_server *srv = &g_srv;
	size_t desc_offset = 0;
	uint8_t none;

	if (upcie_server_init(srv)) {
		_exit(2);
	}
	srv->msg_nbytes_max = SRV_MSG_NBYTES_MAX;
	srv->pin_max_nbytes = SRV_PIN_MAX_NBYTES;

	if (dmamem_from_memfd(&dmem, NULL, SRV_HEAP_NBYTES, 4096) ||
	    dmamem_heap_init(&heap, &dmem, 4096) ||
	    dmamem_heap_alloc(&heap, hostmem_shared_desc_nbytes(0), &desc_offset) ||
	    hostmem_shared_desc_fill_arithmetic(dmamem_heap_at_va(&heap, desc_offset),
						SRV_HEAP_NBYTES, dmem.base_iova)) {
		_exit(2);
	}
	srv->heap = &heap;
	srv->heap_desc_offset = desc_offset;

	g_bar0 = memfd_create("upcie-fuzz-bar0", MFD_CLOEXEC);
	srv->aspace_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if ((g_bar0 < 0) || ftruncate(g_bar0, SRV_BAR0_NBYTES) || (srv->aspace_fd < 0)) {
		_exit(2);
	}
	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	srv->aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	srv->aspaces[0].ioas_id = SRV_IOAS_ID;

	for (uint32_t d = 0; d < 2; ++d) {
		struct upcie_server_dev *dev = &srv->devs[d];

		snprintf(dev->status.bdf, sizeof(dev->status.bdf), "0000:00:0%u.0", d);
		dev->status.vendor_id = 0x1234;
		dev->status.device_id = 0x11e8;
		dev->status.backend = UPCIE_IPC_BACKEND_VFIO_CDEV;
		dev->status.iommu_group = -1;
		dev->info.flags = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET;
		dev->info.num_regions = VFIO_PCI_NUM_REGIONS;
		dev->info.num_irqs = VFIO_PCI_NUM_IRQS;
	}
	srv->ndevs = 2;
	if (upcie_server_aspace_add(srv, UPCIE_IPC_ASPACE_KIND_NONE, UPCIE_IPC_IOVA_POLICY_PHYS, 0,
				    0, &none) ||
	    upcie_server_dev_aspace(srv, 1, none)) {
		_exit(2);
	}

	srv->ops = (struct upcie_server_aspace_ops){.dma_map = srv_dma_map,
						    .dma_unmap = srv_dma_unmap};
	srv->domain = (struct upcie_server_domain){
		.name = "upcie-fuzz 1",
		.observable = 1,
		.handle = srv_handle,
		.region_info = srv_region_info,
		.region_export = srv_region_export,
		.reset = srv_reset,
		.release = srv_release,
		.attach = srv_attach,
		.status = srv_status,
		.channel_open = srv_channel_open,
		.channel_close = srv_channel_close,
		.sq_slot_nbytes = SRV_SQ_SLOT_NBYTES,
		.cq_slot_nbytes = SRV_CQ_SLOT_NBYTES,
		.sq_entry_slots_max = SRV_SQ_ENTRY_SLOTS_MAX,
		.ring_nslots_max = SRV_RING_NSLOTS_MAX,
	};
	srv->admit = srv_admit;

	if (upcie_server_listen(srv, g_path)) {
		_exit(2);
	}

	while (!g_quit) {
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 1 + SRV_CHANS_MAX];
		struct srv_chan *polled[SRV_CHANS_MAX];
		int n = upcie_server_pollfds(srv, pfds, UPCIE_SERVER_CONNS_MAX + 1), nsrv = n;

		alarm(ALARM_S);
		for (int i = 0; i < SRV_CHANS_MAX; ++i) {
			if (g_chans[i].ch && !g_chans[i].broken) {
				polled[n - nsrv] = &g_chans[i];
				pfds[n].fd = upcie_server_channel_wake_fd(g_chans[i].ch);
				pfds[n].events = POLLIN;
				pfds[n].revents = 0;
				n += 1;
			}
		}
		if (poll(pfds, (nfds_t)n, -1) < 0) {
			if (errno == EINTR) {
				continue;
			}
			_exit(3);
		}
		for (int i = nsrv; i < n; ++i) {
			if (pfds[i].revents && polled[i - nsrv]->ch && !polled[i - nsrv]->broken) {
				srv_channel_serve(polled[i - nsrv]);
			}
		}
		for (int i = 0; i < nsrv; ++i) {
			if (pfds[i].revents &&
			    upcie_server_step(srv, pfds[i].fd, pfds[i].revents)) {
				printf("# FAILED: upcie_server_step() returned an error\n");
				_exit(4);
			}
		}
	}

	upcie_server_term(srv);
	close(g_bar0);
	dmamem_heap_term(&heap);
	dmamem_destroy(&dmem);
	_exit(0);
}

/*
 * The client
 */

struct rng {
	uint64_t s;
};

static uint64_t
rnd(struct rng *r)
{
	r->s ^= r->s << 13;
	r->s ^= r->s >> 7;
	r->s ^= r->s << 17;

	return r->s;
}

static uint64_t
rnd_below(struct rng *r, uint64_t n)
{
	return n ? rnd(r) % n : 0;
}

static void
rnd_fill(struct rng *r, void *buf, size_t nbytes)
{
	uint8_t *b = buf;

	for (size_t i = 0; i < nbytes; ++i) {
		b[i] = (uint8_t)rnd(r);
	}
}

/**
 * A value of the kind the server meets at its edges
 */
static uint64_t
rnd_edge(struct rng *r)
{
	static const uint64_t edges[] = {
		0,
		1,
		2,
		7,
		8,
		15,
		16,
		31,
		32,
		63,
		64,
		4095,
		4096,
		4097,
		65535,
		65536,
		SRV_MSG_NBYTES_MAX,
		SRV_MSG_NBYTES_MAX + 1,
		SRV_HEAP_NBYTES,
		INT32_MAX,
		(uint64_t)INT32_MAX + 1,
		UINT32_MAX,
		(uint64_t)UINT32_MAX + 1,
		UINT64_MAX / 4096,
		INT64_MAX,
		(uint64_t)INT64_MAX + 1,
		UINT64_MAX - 4095,
		UINT64_MAX - 1,
		UINT64_MAX,
	};

	if (rnd_below(r, 4) == 0) {
		return rnd(r);
	}

	return edges[rnd_below(r, sizeof(edges) / sizeof(edges[0]))];
}

struct chan {
	void *mem;
	size_t nbytes;
	int wake;
	uint32_t id;
	struct upcie_ipc_channel_info info;
};

struct client {
	struct rng rng;
	int sock;
	uint64_t nconns; ///< Connections opened, so that admit_of() of the next is known
	uint16_t msg_id;
	uint64_t regions[POOL_MAX];
	uint64_t offsets[POOL_MAX];
	uint32_t nregions;
	uint32_t noffsets;
	struct chan chans[CHANS_MAX];
	uint32_t nchans;
	uint64_t sent;
	uint64_t answered;
	uint64_t closed;
	uint64_t unanswered;
	uint64_t ring_writes;
	uint64_t ok[UPCIE_IPC_OP_DEVICE_EVENT + 1]; ///< Replies without an error, per operation
	uint64_t short_reports;
	int last_ok; ///< Whether the last reply carried no error
};

static void
client_chans_drop(struct client *c)
{
	for (uint32_t i = 0; i < c->nchans; ++i) {
		munmap(c->chans[i].mem, c->chans[i].nbytes);
		close(c->chans[i].wake);
	}
	c->nchans = 0;
}

static int
raw_connect(struct client *c)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);

	if (sock < 0) {
		return -errno;
	}
	memcpy(addr.sun_path, g_path, sizeof(g_path));
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		int err = -errno;

		close(sock);
		return err;
	}
	c->nconns += 1;

	return sock;
}

static void
client_close(struct client *c)
{
	if (c->sock >= 0) {
		close(c->sock);
	}
	c->sock = -1;
	client_chans_drop(c);
}

/**
 * Remember what a reply handed out, for later messages to name
 */
static void
client_harvest(struct client *c, const uint8_t *buf, size_t n, int *fds, int nfds)
{
	const struct upcie_ipc_hdr *hdr = (const void *)buf;
	int keep = 0;

	c->last_ok = (n >= sizeof(*hdr)) && !(hdr->flags & UPCIE_IPC_HDR_FLAG_ERROR);
	if (!c->last_ok) {
		goto out;
	}
	if (hdr->op <= UPCIE_IPC_OP_DEVICE_EVENT) {
		c->ok[hdr->op] += 1;
	}
	if ((hdr->op == UPCIE_IPC_OP_DMA_MAP) && (n >= sizeof(struct upcie_ipc_dma_map))) {
		c->regions[c->nregions++ % POOL_MAX] =
			((const struct upcie_ipc_dma_map *)buf)->region;
	} else if ((hdr->op == UPCIE_IPC_OP_HEAP_ALLOC) &&
		   (n >= sizeof(struct upcie_ipc_heap_alloc))) {
		const struct upcie_ipc_heap_alloc *ha = (const void *)buf;

		c->regions[c->nregions++ % POOL_MAX] = ha->region;
		c->offsets[c->noffsets++ % POOL_MAX] = ha->offset;
	} else if ((hdr->op == UPCIE_IPC_OP_MAP_REPORT) &&
		   (n >= sizeof(struct upcie_ipc_map_report))) {
		c->regions[c->nregions++ % POOL_MAX] =
			((const struct upcie_ipc_map_report *)buf)->region;
	} else if ((hdr->op == UPCIE_IPC_OP_CHANNEL_CREATE) &&
		   (n >= sizeof(struct upcie_ipc_channel_info)) && (nfds == 2) &&
		   (c->nchans < CHANS_MAX)) {
		struct chan *ch = &c->chans[c->nchans];
		uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);

		memcpy(&ch->info, buf, sizeof(ch->info));
		ch->nbytes = (upcie_ipc_channel_nbytes(&ch->info) + page - 1) & ~(page - 1);
		ch->mem = mmap(NULL, ch->nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
		if (ch->mem != MAP_FAILED) {
			ch->wake = fds[1];
			ch->id = ch->info.channel_id;
			c->nchans += 1;
			close(fds[0]);
			keep = 1;
		}
	}
out:
	for (int i = keep ? 2 : 0; i < nfds; ++i) {
		close(fds[i]);
	}
}

/**
 * Read packets until the reply to msg_id, or the end of the connection
 *
 * @return 1 for a reply, 0 when the server closed the connection, -ETIMEDOUT
 */
static int
client_wait(struct client *c, uint16_t msg_id)
{
	static uint8_t buf[SEND_NBYTES_MAX];

	for (;;) {
		char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_FDS_MAX)];
		struct iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
		struct msghdr mh = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = control,
			.msg_controllen = sizeof(control),
		};
		struct pollfd pfd = {.fd = c->sock, .events = POLLIN};
		int fds[UPCIE_IPC_FDS_MAX], nfds = 0;
		ssize_t n;

		if (poll(&pfd, 1, REPLY_WAIT_MS) <= 0) {
			return -ETIMEDOUT;
		}
		n = recvmsg(c->sock, &mh, MSG_CMSG_CLOEXEC);
		if (n <= 0) {
			return 0;
		}
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
			if ((cm->cmsg_level == SOL_SOCKET) && (cm->cmsg_type == SCM_RIGHTS)) {
				size_t k = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);

				for (size_t i = 0; i < k; ++i) {
					int fd;

					memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
					if (nfds < UPCIE_IPC_FDS_MAX) {
						fds[nfds++] = fd;
					} else {
						close(fd);
					}
				}
			}
		}
		if (((size_t)n >= sizeof(struct upcie_ipc_hdr)) &&
		    ((((struct upcie_ipc_hdr *)buf)->flags & UPCIE_IPC_HDR_TYPE_MASK) ==
		     UPCIE_IPC_HDR_TYPE_REPLY) &&
		    (((struct upcie_ipc_hdr *)buf)->msg_id == msg_id)) {
			client_harvest(c, buf, (size_t)n, fds, nfds);
			return 1;
		}
		for (int i = 0; i < nfds; ++i) {
			close(fds[i]);
		}
	}
}

static int
client_send(struct client *c, const void *buf, size_t nbytes, uint32_t nfds)
{
	char control[CMSG_SPACE(sizeof(int) * 16)] = {0};
	struct iovec iov = {.iov_base = (void *)buf, .iov_len = nbytes};
	struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};
	int fds[16];
	ssize_t n;

	if (nfds > 16) {
		nfds = 16;
	}
	for (uint32_t i = 0; i < nfds; ++i) {
		fds[i] = memfd_create("upcie-fuzz", MFD_CLOEXEC);
		if ((fds[i] < 0) || ftruncate(fds[i], MEMFD_NBYTES)) {
			return -errno;
		}
	}
	if (nfds) {
		struct cmsghdr *cm;

		mh.msg_control = control;
		mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
		cm = CMSG_FIRSTHDR(&mh);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
		memcpy(CMSG_DATA(cm), fds, sizeof(int) * nfds);
	}
	n = sendmsg(c->sock, &mh, MSG_NOSIGNAL);
	for (uint32_t i = 0; i < nfds; ++i) {
		close(fds[i]);
	}

	return (n < 0) ? -errno : 0;
}

/**
 * The length of the message of an operation, as a client sends it
 */
static size_t
op_nbytes(uint16_t op)
{
	switch (op) {
	case UPCIE_IPC_OP_VERSION:
		return sizeof(struct upcie_ipc_version);
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
		return sizeof(struct upcie_ipc_device_info);
	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO:
		return sizeof(struct upcie_ipc_region_info);
	case UPCIE_IPC_OP_DMA_MAP:
		return sizeof(struct upcie_ipc_dma_map);
	case UPCIE_IPC_OP_DMA_UNMAP:
		return sizeof(struct upcie_ipc_dma_unmap);
	case UPCIE_IPC_OP_ATTACH:
		return sizeof(struct upcie_ipc_attach);
	case UPCIE_IPC_OP_HEAP_ALLOC:
	case UPCIE_IPC_OP_HEAP_FREE:
		return sizeof(struct upcie_ipc_heap_alloc);
	case UPCIE_IPC_OP_MAP_REPORT:
		return sizeof(struct upcie_ipc_map_report);
	case UPCIE_IPC_OP_STATUS:
		return 4096;
	case UPCIE_IPC_OP_CHANNEL_CREATE:
	case UPCIE_IPC_OP_CHANNEL_DESTROY:
		return sizeof(struct upcie_ipc_channel_info);
	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT:
		return sizeof(struct upcie_ipc_region_export);
	case UPCIE_IPC_OP_DEVICE_EVENT:
		return sizeof(struct upcie_ipc_device_event);
	default:
		return sizeof(struct upcie_ipc_hdr);
	}
}

static uint64_t
pick(struct client *c, const uint64_t *pool, uint32_t npool)
{
	uint32_t n = (npool < POOL_MAX) ? npool : POOL_MAX;

	if (!n || !rnd_below(&c->rng, 4)) {
		return rnd_edge(&c->rng);
	}

	return pool[rnd_below(&c->rng, n)];
}

/**
 * Fill buf with the message of an operation as a client would, its fds in
 * *nfds; return its length
 */
static size_t
build_op(struct client *c, uint16_t op, uint8_t *buf, uint32_t *nfds)
{
	struct rng *r = &c->rng;
	struct upcie_ipc_hdr *hdr = (void *)buf;
	size_t nbytes = op_nbytes(op);

	memset(buf, 0, nbytes);
	hdr->op = op;
	hdr->dev_index = (uint32_t)rnd_below(r, 2);
	*nfds = 0;

	switch (op) {
	case UPCIE_IPC_OP_VERSION: {
		struct upcie_ipc_version *v = (void *)buf;

		v->major = UPCIE_IPC_VERSION_MAJOR;
		v->minor = UPCIE_IPC_VERSION_MINOR;
		v->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX;
		v->fds_max = UPCIE_IPC_FDS_MAX;
		v->flags = (uint32_t)rnd_below(r, 8) ? 0 : UPCIE_IPC_VERSION_FLAG_OBSERVER;
	} break;
	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO:
		((struct upcie_ipc_region_info *)buf)->info.argsz =
			sizeof(struct upcie_ipc_vfio_region_info);
		((struct upcie_ipc_region_info *)buf)->info.index = (uint32_t)rnd_below(r, 10);
		break;
	case UPCIE_IPC_OP_DMA_MAP: {
		struct upcie_ipc_dma_map *m = (void *)buf;

		m->argsz = sizeof(*m) - sizeof(m->hdr);
		m->flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
		m->offset = 4096 * rnd_below(r, 4);
		m->address = (1ULL << 32) + 4096 * rnd_below(r, 1 << 20);
		m->size = 4096 * (1 + rnd_below(r, 8));
		m->desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;
		m->page_size = 4096;
		*nfds = 1;
	} break;
	case UPCIE_IPC_OP_DMA_UNMAP:
		((struct upcie_ipc_dma_unmap *)buf)->argsz =
			sizeof(struct upcie_ipc_dma_unmap) - sizeof(struct upcie_ipc_hdr);
		((struct upcie_ipc_dma_unmap *)buf)->region = pick(c, c->regions, c->nregions);
		break;
	case UPCIE_IPC_OP_ATTACH:
		((struct upcie_ipc_attach *)buf)->arrangement = (uint8_t)rnd_below(r, 4);
		break;
	case UPCIE_IPC_OP_HEAP_ALLOC:
		((struct upcie_ipc_heap_alloc *)buf)->nbytes = 4096 * (1 + rnd_below(r, 16));
		((struct upcie_ipc_heap_alloc *)buf)->align = 4096;
		break;
	case UPCIE_IPC_OP_HEAP_FREE:
		((struct upcie_ipc_heap_alloc *)buf)->offset = pick(c, c->offsets, c->noffsets);
		((struct upcie_ipc_heap_alloc *)buf)->region = pick(c, c->regions, c->nregions);
		break;
	case UPCIE_IPC_OP_MAP_REPORT: {
		struct upcie_ipc_map_report *rep = (void *)buf;
		uint32_t npages = (uint32_t)rnd_below(r, 9);
		uint64_t *pages = (uint64_t *)(rep + 1);

		rep->iova = 4096 * rnd_below(r, 1 << 20);
		rep->nbytes = 4096 * (npages ? npages : 1 + rnd_below(r, 8));
		rep->kind = rnd_below(r, 2) ? UPCIE_IPC_MAP_KIND_HOST : UPCIE_IPC_MAP_KIND_DMABUF;
		rep->removed = !rnd_below(r, 4);
		rep->flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
		rep->npages = npages;
		rep->page_nbytes = 4096;
		rep->region = pick(c, c->regions, c->nregions);
		for (uint32_t i = 0; i < npages; ++i) {
			pages[i] = 4096 * (1 + rnd_below(r, 1 << 20));
		}
		nbytes += npages * sizeof(*pages);
	} break;
	case UPCIE_IPC_OP_DOMAIN:
		nbytes += rnd_below(r, 64);
		rnd_fill(r, buf + sizeof(*hdr), nbytes - sizeof(*hdr));
		if ((nbytes >= sizeof(*hdr) + sizeof(uint64_t)) &&
		    (*(uint64_t *)(buf + sizeof(*hdr)) == QUIT_MAGIC)) {
			buf[sizeof(*hdr)] ^= 1;
		}
		break;
	case UPCIE_IPC_OP_CHANNEL_CREATE:
		((struct upcie_ipc_channel_info *)buf)->sq_nslots = 1U << rnd_below(r, 8);
		((struct upcie_ipc_channel_info *)buf)->cq_nslots = 1U << rnd_below(r, 8);
		break;
	case UPCIE_IPC_OP_CHANNEL_DESTROY:
		((struct upcie_ipc_channel_info *)buf)->channel_id =
			c->nchans ? c->chans[rnd_below(r, c->nchans)].id : (uint32_t)rnd_edge(r);
		break;
	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT: {
		struct upcie_ipc_region_export *e = (void *)buf;

		e->index = (uint32_t)rnd_below(r, 3);
		e->offset = 1024 * rnd_below(r, 5);
		e->nbytes = 1024 * rnd_below(r, 5);
	} break;
	default:
		break;
	}
	hdr->nbytes = (uint32_t)nbytes;

	return nbytes;
}

/**
 * Set one or two fields of a message, past its header or in it, to edge values
 */
static void
corrupt(struct client *c, uint8_t *buf, size_t nbytes)
{
	struct rng *r = &c->rng;
	uint32_t times = 1 + (uint32_t)rnd_below(r, 2);

	for (uint32_t t = 0; t < times; ++t) {
		size_t at = 4 * rnd_below(r, nbytes / 4);
		uint64_t v = rnd_edge(r);

		if (at + 8 <= nbytes && rnd_below(r, 2)) {
			memcpy(buf + at, &v, 8);
		} else if (at + 4 <= nbytes) {
			uint32_t w = (uint32_t)v;

			memcpy(buf + at, &w, 4);
		}
	}
}

/**
 * Write random requests and indices into the rings of a channel, and wake the
 * server, or close the wake socket now and then
 */
static void
client_ring_write(struct client *c)
{
	struct rng *r = &c->rng;
	struct chan *ch = &c->chans[rnd_below(r, c->nchans)];
	const struct upcie_ipc_channel_info *info = &ch->info;
	struct upcie_ring *sq = ch->mem;
	struct upcie_ring *cq = (void *)((uint8_t *)ch->mem + upcie_ipc_channel_cq_offset(info));
	uint8_t *sq_slots = (uint8_t *)ch->mem + sizeof(struct upcie_ring);
	uint64_t tail = __atomic_load_n(&sq->prod.tail, __ATOMIC_ACQUIRE);
	uint32_t nreqs = (uint32_t)rnd_below(r, info->sq_nslots + 2);

	for (uint32_t i = 0; i < nreqs; ++i) {
		uint8_t *slot =
			upcie_ring_slot(sq_slots, info->sq_nslots, info->sq_slot_nbytes, tail + i);
		struct upcie_ring_req req = {
			.tag = rnd(r),
			.opcode = (uint16_t)rnd(r),
			.nslots =
				(uint16_t)(rnd_below(r, 4)
						   ? 1 + rnd_below(r, info->sq_entry_slots_max + 2)
						   : rnd_edge(r)),
		};

		rnd_fill(r, slot, info->sq_slot_nbytes);
		memcpy(slot, &req, sizeof(req));
	}
	switch (rnd_below(r, 8)) {
	case 0:
		__atomic_store_n(&sq->prod.tail, rnd_edge(r), __ATOMIC_RELEASE);
		break;
	case 1:
		__atomic_store_n(&cq->cons.head, rnd_edge(r), __ATOMIC_RELEASE);
		break;
	case 2:
		__atomic_store_n(&cq->cons.flags, (uint32_t)rnd(r), __ATOMIC_RELEASE);
		__atomic_store_n(&cq->cons.wake_at, rnd_edge(r), __ATOMIC_RELEASE);
		break;
	default:
		__atomic_store_n(&sq->prod.tail, tail + nreqs, __ATOMIC_RELEASE);
		__atomic_store_n(&cq->cons.head, __atomic_load_n(&cq->prod.tail, __ATOMIC_ACQUIRE),
				 __ATOMIC_RELEASE);
		break;
	}
	if (!rnd_below(r, 64)) {
		shutdown(ch->wake, SHUT_WR);
	} else {
		ssize_t UPCIE_UNUSED(rc) =
			send(ch->wake, "w", rnd_below(r, 16) ? 1 : 0, MSG_DONTWAIT | MSG_NOSIGNAL);
	}
	c->ring_writes += 1;
}

/**
 * Open a connection, and with some chance VERSION and ATTACH it
 */
static int
client_open(struct client *c)
{
	uint8_t buf[512];
	uint32_t nfds;
	int sock;

	client_close(c);
	sock = raw_connect(c);
	if (sock < 0) {
		printf("# FAILED: connect(); err(%d)\n", sock);
		return -1;
	}
	c->sock = sock;
	if (rnd_below(&c->rng, 8)) {
		size_t n = build_op(c, UPCIE_IPC_OP_VERSION, buf, &nfds);

		((struct upcie_ipc_hdr *)buf)->msg_id = ++c->msg_id;
		if (client_send(c, buf, n, 0) || (client_wait(c, c->msg_id) != 1)) {
			return 0;
		}
		if (rnd_below(&c->rng, 4)) {
			n = build_op(c, UPCIE_IPC_OP_ATTACH, buf, &nfds);
			((struct upcie_ipc_hdr *)buf)->msg_id = ++c->msg_id;
			if (!client_send(c, buf, n, 0)) {
				client_wait(c, c->msg_id);
			}
		}
	}

	return 0;
}

/**
 * Fail when the server took a MAP_REPORT whose message is shorter than the
 * physical pages it counts
 */
static int
report_check(struct client *c, const uint8_t *buf, size_t nbytes)
{
	const struct upcie_ipc_map_report *rep = (const void *)buf;
	uint64_t carried = (rep->hdr.nbytes < nbytes) ? rep->hdr.nbytes : nbytes;

	if (!c->last_ok || (nbytes < sizeof(*rep)) || (rep->hdr.op != UPCIE_IPC_OP_MAP_REPORT) ||
	    rep->removed || !rep->npages ||
	    (carried >= sizeof(*rep) + (uint64_t)rep->npages * sizeof(uint64_t))) {
		return 0;
	}
	printf("# FAILED: MAP_REPORT of npages(%u) succeeded with nbytes(%" PRIu64 ")\n",
	       rep->npages, carried);

	return -1;
}

/**
 * Send a domain message that leaves the pages of a MAP_REPORT in the server's
 * buffer, then the MAP_REPORT without some of its pages, which must fail
 */
static int
client_short_report(struct client *c, uint8_t *buf)
{
	struct rng *r = &c->rng;
	struct upcie_ipc_map_report *rep = (void *)buf;
	uint64_t *pages = (uint64_t *)(rep + 1);
	uint32_t npages = 1 + (uint32_t)rnd_below(r, 8);
	size_t nbytes = sizeof(*rep) + npages * sizeof(*pages);
	int err;

	memset(buf, 0, nbytes);
	rep->hdr.op = UPCIE_IPC_OP_DOMAIN;
	rep->hdr.nbytes = (uint32_t)nbytes;
	rep->hdr.dev_index = 1;
	rep->hdr.msg_id = ++c->msg_id;
	rep->iova = 4096 * rnd_below(r, 1 << 20);
	rep->nbytes = 4096ULL * npages;
	rep->kind = UPCIE_IPC_MAP_KIND_HOST;
	rep->flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
	rep->npages = npages;
	rep->page_nbytes = 4096;
	for (uint32_t i = 0; i < npages; ++i) {
		pages[i] = 4096 * (1 + rnd_below(r, 1 << 20));
	}
	if (client_send(c, buf, nbytes, 0) || (client_wait(c, rep->hdr.msg_id) != 1)) {
		c->closed += 1;
		return client_open(c);
	}

	nbytes = sizeof(*rep) + rnd_below(r, npages) * sizeof(*pages);
	rep->hdr.op = UPCIE_IPC_OP_MAP_REPORT;
	rep->hdr.nbytes = (uint32_t)nbytes;
	rep->hdr.msg_id = ++c->msg_id;
	c->short_reports += 1;
	c->sent += 2;
	err = client_send(c, buf, nbytes, 0);
	if (!err) {
		err = client_wait(c, rep->hdr.msg_id);
		if (err == 1) {
			c->answered += 1;
			return report_check(c, buf, nbytes);
		}
		if (err < 0) {
			c->unanswered += 1;
			printf("# FAILED: a short MAP_REPORT went unanswered\n");
			return -1;
		}
	}
	c->closed += 1;

	return client_open(c);
}

/**
 * Send one generated message, and check that it is answered or the connection
 * closed
 */
static int
client_step(struct client *c)
{
	static uint8_t buf[SEND_NBYTES_MAX];
	struct rng *r = &c->rng;
	struct upcie_ipc_hdr *hdr = (void *)buf;
	uint32_t nfds = 0;
	size_t nbytes;
	uint64_t kind = rnd_below(r, 32);
	int err;

	if (c->nchans && (rnd_below(r, 3) == 0)) {
		client_ring_write(c);
		return 0;
	}

	if (kind == 0) {
		// Random bytes
		nbytes = rnd_below(r, 8) ? rnd_below(r, 256) : rnd_below(r, SEND_NBYTES_MAX);
		rnd_fill(r, buf, nbytes);
	} else if (kind < 4) {
		// A header of edge values, then random bytes
		uint64_t len =
			rnd_below(r, 4) ? rnd_edge(r) : op_nbytes((uint16_t)rnd_below(r, 18));

		nbytes = (len < SEND_NBYTES_MAX) ? len : rnd_below(r, SEND_NBYTES_MAX);
		if (nbytes < sizeof(*hdr)) {
			nbytes = sizeof(*hdr);
		}
		rnd_fill(r, buf, nbytes);
		hdr->op = (uint16_t)(rnd_below(r, 8) ? 1 + rnd_below(r, 17) : rnd(r));
		hdr->nbytes = rnd_below(r, 2) ? (uint32_t)nbytes : (uint32_t)rnd_edge(r);
		hdr->flags = rnd_below(r, 4) ? 0 : (uint32_t)rnd(r);
		hdr->error = rnd_below(r, 4) ? 0 : (uint32_t)rnd(r);
		hdr->dev_index =
			rnd_below(r, 2) ? (uint32_t)rnd_below(r, 3) : (uint32_t)rnd_edge(r);
		hdr->nfds = 0;
		hdr->_rsvd = rnd_below(r, 4) ? 0 : rnd(r);
	} else if (kind == 4) {
		return client_short_report(c, buf);
	} else {
		// The message of an operation, with a field or two set to edge values
		nbytes = build_op(c, (uint16_t)(1 + rnd_below(r, 17)), buf, &nfds);
		if (rnd_below(r, 2)) {
			corrupt(c, buf + sizeof(*hdr), nbytes - sizeof(*hdr));
		}
		if (!rnd_below(r, 8)) {
			corrupt(c, buf, sizeof(*hdr));
		}
	}
	if (!rnd_below(r, 32)) {
		nfds = (uint32_t)rnd_below(r, 17);
	}
	if (nbytes >= sizeof(*hdr)) {
		if (rnd_below(r, 4)) {
			hdr->nfds = nfds;
		}
		hdr->msg_id = ++c->msg_id;
	}

	err = client_send(c, buf, nbytes, nfds);
	c->sent += 1;
	if (err) {
		// The server closed the connection
		c->closed += 1;
		return client_open(c);
	}
	if ((nbytes < sizeof(*hdr)) || (hdr->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) ||
	    ((hdr->flags & UPCIE_IPC_HDR_TYPE_MASK) != UPCIE_IPC_HDR_TYPE_COMMAND)) {
		// Answered or not, the next command finds out whether the connection stands
		return 0;
	}

	err = client_wait(c, hdr->msg_id);
	if (err == 1) {
		c->answered += 1;
		return report_check(c, buf, nbytes);
	}
	if (err == 0) {
		c->closed += 1;
		return client_open(c);
	}
	c->unanswered += 1;
	printf("# FAILED: op(%u) nbytes(%zu) hdr.nbytes(%u) flags(0x%x) nfds(%u) unanswered\n",
	       hdr->op, nbytes, hdr->nbytes, hdr->flags, nfds);

	return -1;
}

/**
 * A new client of the server's: VERSION, ATTACH and STATUS must succeed
 */
static int
client_check(struct client *c)
{
	static uint8_t buf[64 * 1024];
	struct upcie_ipc_status *status;
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	size_t status_nbytes;
	int err, heap_fd, aspace_fd;

	// Open and close connections until the next is admitted fully
	while (admit_of(c->nconns) != UPCIE_SERVER_ADMIT_FULL) {
		int sock = raw_connect(c);

		if (sock < 0) {
			printf("# FAILED: connect(); err(%d)\n", sock);
			return -1;
		}
		close(sock);
	}
	c->nconns += 1;
	err = upcie_ipc_conn_open(&conn, g_path);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_open(); err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_attach(); err(%d)\n", err);
		upcie_ipc_conn_close(&conn);
		return -1;
	}
	close(heap_fd);
	close(aspace_fd);
	err = upcie_ipc_conn_status(&conn, buf, sizeof(buf), &status, &status_nbytes);
	upcie_ipc_conn_close(&conn);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_status(); err(%d)\n", err);
		return -1;
	}

	return 0;
}

static int
server_quit(struct client *c)
{
	struct {
		struct upcie_ipc_hdr hdr;
		uint64_t magic;
	} msg = {.hdr = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(msg)}, .magic = QUIT_MAGIC};
	struct upcie_ipc_conn conn;
	int err;

	while (admit_of(c->nconns) != UPCIE_SERVER_ADMIT_FULL) {
		int sock = raw_connect(c);

		if (sock < 0) {
			return sock;
		}
		close(sock);
	}
	c->nconns += 1;
	err = upcie_ipc_conn_open(&conn, g_path);
	if (err) {
		return err;
	}
	err = upcie_ipc_conn_request(&conn, &msg.hdr, sizeof(msg), NULL, 0, NULL, NULL);
	upcie_ipc_conn_close(&conn);

	return err;
}

int
main(int argc, char **argv)
{
	uint64_t seed = (argc > 1) ? strtoull(argv[1], NULL, 0) : SEED_DEFAULT;
	uint64_t nmsgs = (argc > 2) ? strtoull(argv[2], NULL, 0) : MSGS_DEFAULT;
	char dir[] = "/tmp/upcie-test-fuzz-XXXXXX";
	struct client *c;
	int status, rc = 1;
	pid_t pid;

	if (!mkdtemp(dir)) {
		printf("# FAILED: mkdtemp()\n");
		return 1;
	}
	snprintf(g_path, sizeof(g_path), "%s/sock", dir);
	printf("# seed(0x%" PRIx64 ") messages(%" PRIu64 ")\n", seed, nmsgs);
	fflush(stdout);

	pid = fork();
	if (pid < 0) {
		return 1;
	}
	if (!pid) {
		serve();
	}
	for (int i = 0; i < 1000; ++i) {
		if (!access(g_path, F_OK)) {
			break;
		}
		usleep(1000);
	}

	c = calloc(1, sizeof(*c));
	if (!c) {
		goto out;
	}
	c->rng.s = seed ? seed : SEED_DEFAULT;
	c->sock = -1;
	if (client_open(c)) {
		goto out;
	}
	for (uint64_t i = 0; i < nmsgs; ++i) {
		alarm(ALARM_S);
		if (!rnd_below(&c->rng, 256) && client_open(c)) {
			goto out;
		}
		if (client_step(c)) {
			printf("# FAILED: at message %" PRIu64 "\n", i);
			goto out;
		}
		if (!((i + 1) % CHECK_EVERY) && client_check(c)) {
			printf("# FAILED: the server did not serve a new client after message "
			       "%" PRIu64 "\n",
			       i);
			goto out;
		}
	}
	client_close(c);
	if (client_check(c) || server_quit(c)) {
		goto out;
	}
	rc = 0;
out:
	if (c) {
		printf("# sent(%" PRIu64 ") answered(%" PRIu64 ") closed(%" PRIu64
		       ") ring_writes(%" PRIu64 ") short_reports(%" PRIu64 ") unanswered(%" PRIu64
		       ")\n",
		       c->sent, c->answered, c->closed, c->ring_writes, c->short_reports,
		       c->unanswered);
		printf("# succeeded per op:");
		for (int op = 1; op <= UPCIE_IPC_OP_DEVICE_EVENT; ++op) {
			printf(" %d(%" PRIu64 ")", op, c->ok[op]);
		}
		printf("\n");
		client_close(c);
		free(c);
	}
	if (rc) {
		kill(pid, SIGKILL);
	}
	if ((waitpid(pid, &status, 0) != pid) || !WIFEXITED(status) || WEXITSTATUS(status)) {
		if (!rc) {
			printf("# FAILED: the server exited with status(0x%x)\n", status);
		}
		rc = 1;
	}
	unlink(g_path);
	rmdir(dir);
	printf("%s - upcie server fuzz\n", rc ? "not ok" : "ok");

	return rc;
}
