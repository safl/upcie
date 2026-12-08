// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Run the server base of upcie_server.h against clients in another process
 * ========================================================================
 *
 * A server is forked that serves one device with no hardware behind it: its
 * heap is a memfd without an IOMMU, its BAR0 a memfd, and its mapper records
 * what it is asked to map. Its domain, "upcie-test 1", echoes messages,
 * admits the next client as an observer when asked, counts resets and
 * releases, and reports the counts as the status's domain blob. Asked to,
 * it defers an echo, or the release of a client, to a thread of its own,
 * which answers when another client says go. It describes its device by
 * properties that change with the mappings it holds, and by a capability of
 * its domain's. Asked to, it sends notices, more than a socket takes at once,
 * and stops reading a connection until another client says go on. The clients
 * connect to it by path, as clients of a real server do.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <sys/wait.h>

#define SERVER_MSG_NBYTES_MAX (16 * 1024)
#define SERVER_DOMAIN "upcie-test 1"
#define SERVER_HEAP_NBYTES (2 * 1024 * 1024)
#define SERVER_BAR0_NBYTES (1024 * 1024)
#define SERVER_IOAS_ID 7
#define DOMAIN_ADMIT_OBSERVER 'O'
#define DOMAIN_QUIT 'Q'
#define DOMAIN_DEFER 'D'
#define DOMAIN_DEFER_RELEASE 'R'
#define DOMAIN_GO 'G'
#define DOMAIN_DONE_INLINE 'I'
#define DOMAIN_NOTICES 'N'
#define DOMAIN_HOLD 'H'
#define DOMAIN_UNHOLD 'U'
#define DOMAIN_POST_LOG 'p'
#define DOMAIN_POST_READ 'l'
#define DOMAIN_FAIL 'F'
#define DOMAIN_REFUSE_ATTACH 'A'
#define DOMAIN_FAIL_TEXT 'T'
#define DOMAIN_DEFER_FAIL 'f'
#define DOMAIN_TEXT_OK 't'
#define DOMAIN_SUBSCRIBE 's'
#define TEST_COOKIE 0xc00c1eULL
#define DOMAIN_TEXT_LATER "refused later"
#define POSTS_MAX 1024
#define SERVER_OUTBOX_MSGS 128
#define SERVER_OUTBOX_NBYTES (SERVER_OUTBOX_MSGS * NOTICE_NBYTES)
#define NOTICE_NBYTES (8 * 1024)

/**
 * DOMAIN_NOTICES: send count notices, each with its number from 0, before the
 * reply, which says how many went out or were queued and how many were dropped;
 * drop_at as upcie_server_notice() takes it
 */
struct notices_cmd {
	struct upcie_ipc_hdr hdr;
	uint8_t what;
	uint8_t _rsvd[3];
	uint32_t drop_at;
	uint32_t count;
	uint32_t sent;
	uint32_t dropped;
};
/**
 * DOMAIN_POST_LOG: log value; DOMAIN_POST_READ: reply with how many values
 * are logged and how many are not in the order 0, 1, 2, ..., and clear the log
 */
struct post_cmd {
	struct upcie_ipc_hdr hdr;
	uint8_t what;
	uint8_t _rsvd[3];
	uint32_t value;
	uint32_t count;
	uint32_t out_of_order;
};
#define DEV_MEM_NBYTES (1024 * 1024)
#define DEV_MAP_NBYTES 4096
#define DEV_MEM_GRANULE_NBYTES 4096
#define DEV_INFO_NBYTES 320

/**
 * The domain's capability: the asker's pid, which only the connection knows
 */
struct dev_cap {
	struct upcie_ipc_info_cap_hdr hdr;
	int32_t pid;
	uint32_t _rsvd;
};

struct counts {
	int maps;
	int unmaps;
	int resets;
	int releases;
	int held_at_release; ///< Releases that found the client's mappings still there
	int deferred;        ///< Answers and releases handed to the domain's thread
	int attaches;        ///< Attachments the domain was asked to take
	int unmaps_without_cookie; ///< Unmaps of a dma_map mapping that did not carry its cookie
	int exports_left_open;     ///< Exported dma-bufs the base did not close after the reply
};

/**
 * What the domain's thread owes: an echo, and a release
 */
struct owed {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	struct upcie_server_conn *echo_conn;
	uint8_t echo[64];
	uint32_t echo_nbytes;
	struct upcie_server_conn *release_conn;
	struct upcie_server_conn *fail_conn;
	int go;
	int stop;
};

static struct owed g_owed = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.cond = PTHREAD_COND_INITIALIZER,
};

static struct upcie_server g_srv;
static struct counts g_counts;
static int g_admit_observer;
static int g_refuse_attach;

static int domain_send(struct upcie_ipc_conn *conn, char what);
static struct upcie_server_conn *g_hold_conn;
static uint32_t g_posts[POSTS_MAX];
static uint32_t g_nposts;
static int g_quit;
static int g_bar0 = -1;
static int g_held[UPCIE_IPC_FDS_MAX];
static uint32_t g_nheld;
static char g_path[108];

static enum upcie_server_admit
test_admit(void *UPCIE_UNUSED(arg), const struct ucred *UPCIE_UNUSED(cred))
{
	if (g_admit_observer) {
		g_admit_observer = 0;
		return UPCIE_SERVER_ADMIT_OBSERVER;
	}

	return UPCIE_SERVER_ADMIT_FULL;
}

static int
test_attach(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
	    uint32_t UPCIE_UNUSED(dev_index), uint8_t UPCIE_UNUSED(arrangement))
{
	if (g_refuse_attach) {
		g_refuse_attach = 0;
		return -EDQUOT;
	}
	g_counts.attaches += 1;

	return 0;
}

static int
test_dma_map(void *UPCIE_UNUSED(arg), int UPCIE_UNUSED(fd),
	     const struct upcie_ipc_dma_map *UPCIE_UNUSED(cmd), uint8_t UPCIE_UNUSED(aspace),
	     enum upcie_ipc_iova_policy UPCIE_UNUSED(policy), uint64_t *UPCIE_UNUSED(iova),
	     uint64_t *desc_offset, uint64_t *cookie)
{
	g_counts.maps += 1;
	*desc_offset = 0;
	*cookie = TEST_COOKIE;

	return 0;
}

static int
test_dma_unmap(void *UPCIE_UNUSED(arg), const struct upcie_server_map *map)
{
	g_counts.unmaps += 1;
	if (!map->reported && (map->cookie != TEST_COOKIE)) {
		g_counts.unmaps_without_cookie += 1;
	}

	return 0;
}

static int
test_handle(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	    size_t UPCIE_UNUSED(buf_nbytes), int *fds, uint32_t nfds, int *reply_fds,
	    uint32_t *reply_nfds)
{
	uint8_t first = (msg->nbytes > sizeof(*msg)) ? ((uint8_t *)msg)[sizeof(*msg)] : 0;

	upcie_ipc_fds_close(g_held, &g_nheld);

	// An observer may only subscribe
	if (conn->observer && (first != DOMAIN_SUBSCRIBE)) {
		return -EPERM;
	}
	if (first == DOMAIN_ADMIT_OBSERVER) {
		g_admit_observer = 1;
	} else if (first == DOMAIN_QUIT) {
		g_quit = 1;
	} else if ((first == DOMAIN_DEFER) && (msg->nbytes <= sizeof(g_owed.echo))) {
		pthread_mutex_lock(&g_owed.lock);
		g_owed.echo_conn = conn;
		g_owed.echo_nbytes = msg->nbytes;
		memcpy(g_owed.echo, msg, msg->nbytes);
		pthread_mutex_unlock(&g_owed.lock);
		g_counts.deferred += 1;
		return -EINPROGRESS;
	} else if (first == DOMAIN_DEFER_RELEASE) {
		conn->domain = &g_owed;
	} else if (first == DOMAIN_REFUSE_ATTACH) {
		g_refuse_attach = 1;
	} else if (first == DOMAIN_DONE_INLINE) {
		int err = upcie_server_done(&g_srv, conn, 0);

		return (err == -EDEADLK) ? (int)msg->nbytes : -EPROTO;
	} else if (first == DOMAIN_GO) {
		pthread_mutex_lock(&g_owed.lock);
		g_owed.go = 1;
		pthread_cond_signal(&g_owed.cond);
		pthread_mutex_unlock(&g_owed.lock);
	} else if ((first == DOMAIN_NOTICES) && (msg->nbytes >= sizeof(struct notices_cmd))) {
		struct notices_cmd *cmd = (void *)msg;
		static uint64_t note[NOTICE_NBYTES / 8];
		struct upcie_ipc_hdr *hdr = (void *)note;

		cmd->sent = cmd->dropped = 0;
		for (uint32_t i = 0; i < cmd->count; ++i) {
			int err;

			hdr->op = UPCIE_IPC_OP_DOMAIN;
			hdr->nbytes = NOTICE_NBYTES;
			hdr->msg_id = 0;
			note[sizeof(*hdr) / 8] = i;
			err = upcie_server_notice(&g_srv, conn, hdr, cmd->drop_at);
			if (err == -EAGAIN) {
				cmd->dropped += 1;
			} else if (err) {
				break;
			} else {
				cmd->sent += 1;
			}
		}
	} else if ((first == DOMAIN_POST_LOG) && (msg->nbytes >= sizeof(struct post_cmd))) {
		if (g_nposts < POSTS_MAX) {
			g_posts[g_nposts++] = ((struct post_cmd *)msg)->value;
		}
	} else if ((first == DOMAIN_POST_READ) && (msg->nbytes >= sizeof(struct post_cmd))) {
		struct post_cmd *cmd = (void *)msg;

		cmd->count = g_nposts;
		cmd->out_of_order = 0;
		for (uint32_t i = 0; i < g_nposts; ++i) {
			cmd->out_of_order += (g_posts[i] != i);
		}
		g_nposts = 0;
	} else if (first == DOMAIN_FAIL) {
		return -EIO;
	} else if (first == DOMAIN_FAIL_TEXT) {
		const char *text = (const char *)msg + sizeof(*msg) + 1;
		char longer[UPCIE_IPC_ERROR_TEXT_NBYTES + 64];

		// Without a text of the client's, one too long for the reply
		if ((msg->nbytes <= sizeof(*msg) + 2) ||
		    !memchr(text, '\0', msg->nbytes - sizeof(*msg) - 1)) {
			memset(longer, 'r', sizeof(longer) - 1);
			longer[sizeof(longer) - 1] = '\0';
			text = longer;
		}
		upcie_server_error_text(conn, text);
		return -EBUSY;
	} else if (first == DOMAIN_TEXT_OK) {
		upcie_server_error_text(conn, "a text of a command that succeeds");
	} else if (first == DOMAIN_DEFER_FAIL) {
		pthread_mutex_lock(&g_owed.lock);
		g_owed.fail_conn = conn;
		pthread_mutex_unlock(&g_owed.lock);
		g_counts.deferred += 1;
		return -EINPROGRESS;
	} else if (first == DOMAIN_HOLD) {
		g_hold_conn = conn;
	} else if (first == DOMAIN_UNHOLD) {
		g_hold_conn = NULL;
	}
	for (uint32_t i = 0; i < nfds; ++i) {
		g_held[g_nheld++] = fds[i];
		reply_fds[(*reply_nfds)++] = fds[i];
		fds[i] = -1;
	}

	return (int)msg->nbytes;
}

static int
test_readable(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn)
{
	return conn != g_hold_conn;
}

static int
test_region_info(void *UPCIE_UNUSED(arg), uint32_t UPCIE_UNUSED(dev_index),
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
	info->size = SERVER_BAR0_NBYTES;
	*fd = g_bar0;

	return sizeof(*info);
}

#define SERVER_EXPORT_NBYTES 4096 ///< The domain exports the first page of BAR0 alone

static int g_exported = -1; ///< The server's copy of the last dma-buf it exported
static struct stat g_exported_st;

static int
test_region_export(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn),
		   uint32_t UPCIE_UNUSED(dev_index), uint32_t index, uint64_t offset,
		   uint64_t nbytes, int *fd)
{
	struct stat st;

	if ((g_exported >= 0) && !fstat(g_exported, &st) && (st.st_ino == g_exported_st.st_ino) &&
	    (st.st_dev == g_exported_st.st_dev)) {
		g_counts.exports_left_open += 1;
	}
	if ((index != VFIO_PCI_BAR0_REGION_INDEX) || (offset + nbytes > SERVER_EXPORT_NBYTES)) {
		return -EACCES;
	}
	*fd = memfd_create("upcie-test-export", MFD_CLOEXEC);
	if ((*fd < 0) || ftruncate(*fd, (off_t)nbytes) || fstat(*fd, &g_exported_st)) {
		return -EIO;
	}
	g_exported = *fd;

	return 0;
}

static int
test_reset(void *UPCIE_UNUSED(arg), uint32_t UPCIE_UNUSED(dev_index))
{
	g_counts.resets += 1;

	return 0;
}

static int
test_release(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn)
{
	g_counts.releases += 1;
	for (int i = 0; conn->maps && (i < UPCIE_SERVER_MAPS_MAX); ++i) {
		if (conn->maps[i].used) {
			g_counts.held_at_release += 1;
			break;
		}
	}
	if (conn->domain == &g_owed) {
		pthread_mutex_lock(&g_owed.lock);
		g_owed.release_conn = conn;
		pthread_mutex_unlock(&g_owed.lock);
		g_counts.deferred += 1;
		return -EINPROGRESS;
	}

	return 0;
}

/**
 * The domain's thread: once told to go, sends the owed echo and finishes the
 * owed release
 */
static void *
domain_main(void *UPCIE_UNUSED(arg))
{
	pthread_mutex_lock(&g_owed.lock);
	for (;;) {
		while (!g_owed.go && !g_owed.stop) {
			pthread_cond_wait(&g_owed.cond, &g_owed.lock);
		}
		if (g_owed.stop) {
			break;
		}
		g_owed.go = 0;
		if (g_owed.echo_conn) {
			struct upcie_server_conn *conn = g_owed.echo_conn;

			g_owed.echo_conn = NULL;
			pthread_mutex_unlock(&g_owed.lock);
			upcie_server_send(&g_srv, conn, (void *)g_owed.echo, g_owed.echo_nbytes,
					  NULL, 0);
			pthread_mutex_lock(&g_owed.lock);
		}
		if (g_owed.fail_conn) {
			struct upcie_server_conn *conn = g_owed.fail_conn;

			g_owed.fail_conn = NULL;
			pthread_mutex_unlock(&g_owed.lock);
			upcie_server_error_text(conn, DOMAIN_TEXT_LATER);
			upcie_server_done(&g_srv, conn, -EBUSY);
			pthread_mutex_lock(&g_owed.lock);
		}
		if (g_owed.release_conn) {
			struct upcie_server_conn *conn = g_owed.release_conn;

			g_owed.release_conn = NULL;
			pthread_mutex_unlock(&g_owed.lock);
			upcie_server_done(&g_srv, conn, 0);
			pthread_mutex_lock(&g_owed.lock);
		}
	}
	pthread_mutex_unlock(&g_owed.lock);

	return NULL;
}

static int
test_device_info(void *UPCIE_UNUSED(arg), struct upcie_server_conn *conn,
		 uint32_t UPCIE_UNUSED(dev_index), struct upcie_ipc_device_props *props,
		 struct upcie_ipc_info_cap_hdr *cap, size_t nbytes)
{
	struct dev_cap *dc = (void *)cap;

	props->mem_free_nbytes = DEV_MEM_NBYTES - (uint64_t)g_counts.maps * DEV_MAP_NBYTES;
	if (nbytes >= sizeof(*dc)) {
		dc->hdr.version = 1;
		dc->pid = conn->cred.pid;
	}

	return sizeof(*dc);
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
 * Set up the server and serve until a client sends DOMAIN_QUIT; never returns
 */
static void
serve(void)
{
	static struct dmamem dmem;
	static struct dmamem_heap heap;
	struct upcie_server *srv = &g_srv;
	struct upcie_server_dev *dev;
	size_t desc_offset = 0;
	pthread_t domain_thread;

	if (upcie_server_init(srv) || pthread_create(&domain_thread, NULL, domain_main, NULL)) {
		_exit(2);
	}
	srv->msg_nbytes_max = SERVER_MSG_NBYTES_MAX;
	srv->outbox_max_nbytes = SERVER_OUTBOX_NBYTES;

	if (dmamem_from_memfd(&dmem, NULL, SERVER_HEAP_NBYTES, 4096) ||
	    dmamem_heap_init(&heap, &dmem, 4096) ||
	    dmamem_heap_alloc(&heap, hostmem_shared_desc_nbytes(0), &desc_offset) ||
	    hostmem_shared_desc_fill_arithmetic(dmamem_heap_at_va(&heap, desc_offset),
						SERVER_HEAP_NBYTES, dmem.base_iova)) {
		_exit(2);
	}
	srv->heap = &heap;
	srv->heap_desc_offset = desc_offset;

	g_bar0 = memfd_create("upcie-test-bar0", MFD_CLOEXEC);
	srv->aspace_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if ((g_bar0 < 0) || ftruncate(g_bar0, SERVER_BAR0_NBYTES) || (srv->aspace_fd < 0)) {
		_exit(2);
	}
	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	srv->aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	srv->aspaces[0].ioas_id = SERVER_IOAS_ID;

	dev = &srv->devs[0];
	snprintf(dev->status.bdf, sizeof(dev->status.bdf), "0000:00:00.0");
	dev->status.vendor_id = 0x1234;
	dev->status.device_id = 0x11e8;
	dev->status.backend = UPCIE_IPC_BACKEND_VFIO_CDEV;
	dev->status.iommu_group = -1;
	dev->info.flags = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET;
	dev->info.num_regions = VFIO_PCI_NUM_REGIONS;
	dev->info.num_irqs = VFIO_PCI_NUM_IRQS;
	dev->props.vendor_id = 0x1234;
	dev->props.device_id = 0x11e8;
	dev->props.class_code = 0x010802;
	dev->props.revision = 2;
	snprintf(dev->props.name, sizeof(dev->props.name), "upcie test device");
	// Bytes after the string, and an array with no NUL, which the base pads and cuts
	memset(dev->props.driver, 'G', sizeof(dev->props.driver));
	memcpy(dev->props.driver, "upcie-test", sizeof("upcie-test"));
	memset(dev->props.firmware, 'f', sizeof(dev->props.firmware));
	dev->props.mem_nbytes = DEV_MEM_NBYTES;
	dev->props.mem_granule_nbytes = DEV_MEM_GRANULE_NBYTES;
	srv->ndevs = 1;

	srv->ops = (struct upcie_server_aspace_ops){.dma_map = test_dma_map,
						    .dma_unmap = test_dma_unmap};
	srv->domain = (struct upcie_server_domain){
		.name = SERVER_DOMAIN,
		.observable = 1,
		.handle = test_handle,
		.region_info = test_region_info,
		.region_export = test_region_export,
		.reset = test_reset,
		.release = test_release,
		.attach = test_attach,
		.status = test_status,
		.device_info = test_device_info,
		.readable = test_readable,
	};
	srv->admit = test_admit;

	if (upcie_server_listen(srv, g_path)) {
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
	pthread_mutex_lock(&g_owed.lock);
	g_owed.stop = 1;
	pthread_cond_signal(&g_owed.cond);
	pthread_mutex_unlock(&g_owed.lock);
	pthread_join(domain_thread, NULL);
	_exit(0);
}

static int
conn_open(struct upcie_ipc_conn *conn)
{
	int err = upcie_ipc_conn_open(conn, g_path);

	if (err) {
		printf("# FAILED: upcie_ipc_conn_open(); err(%d)\n", err);
	}

	return err;
}

/**
 * Open a connection attached to device 0, which mapping memory needs
 */
static int
conn_open_attached(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_attach attach;
	int err, heap_fd, aspace_fd;

	if (conn_open(conn)) {
		return -1;
	}
	err = upcie_ipc_conn_attach(conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_attach(); err(%d)\n", err);
		return err;
	}
	close(heap_fd);
	close(aspace_fd);

	return 0;
}

/**
 * Read the status into buf; return it, or NULL on failure
 */
static struct upcie_ipc_status *
conn_status(struct upcie_ipc_conn *conn, uint8_t *buf, size_t nbytes)
{
	struct upcie_ipc_status *status = NULL;
	size_t status_nbytes = 0;
	int err;

	err = upcie_ipc_conn_status(conn, buf, nbytes, &status, &status_nbytes);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_status(); err(%d)\n", err);
		return NULL;
	}

	return status;
}

/**
 * Wait until the server lists nclients clients, since it sees a disconnect
 * only when it next polls
 */
static struct upcie_ipc_status *
conn_status_clients(struct upcie_ipc_conn *conn, uint8_t *buf, size_t nbytes, uint16_t nclients)
{
	for (int i = 0; i < 1000; ++i) {
		struct upcie_ipc_status *status = conn_status(conn, buf, nbytes);

		if (!status || (status->nclients == nclients)) {
			return status;
		}
		usleep(1000);
	}

	printf("# FAILED: the server did not come to %u clients\n", nclients);
	return NULL;
}

static const struct counts *
status_counts(const struct upcie_ipc_status *status)
{
	return (const void *)((const uint8_t *)status + status->nbytes);
}

static int
test_version_names_the_domain(void)
{
	struct upcie_ipc_conn conn;

	if (conn_open(&conn)) {
		return -1;
	}
	if (strcmp(conn.domain_name, SERVER_DOMAIN) ||
	    (conn.msg_nbytes_max != SERVER_MSG_NBYTES_MAX) || conn.flags) {
		printf("# FAILED: version gave domain(%s) max(%u) flags(0x%x)\n", conn.domain_name,
		       conn.msg_nbytes_max, conn.flags);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
test_attach_passes_heap_and_aspace(void)
{
	struct upcie_ipc_attach attach;
	const struct hostmem_shared_desc *desc;
	struct upcie_ipc_conn conn;
	int err, heap_fd, aspace_fd;
	uint8_t *heap;

	if (conn_open(&conn)) {
		return -1;
	}

	err = upcie_ipc_conn_attach(&conn, 1, &attach, &heap_fd, &aspace_fd);
	if (err != -ENODEV) {
		printf("# FAILED: attach to a device the server lacks; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err || (heap_fd < 0) || (aspace_fd < 0) ||
	    (attach.heap_nbytes != SERVER_HEAP_NBYTES) || (attach.ioas_id != SERVER_IOAS_ID) ||
	    strcmp(attach.bdf, "0000:00:00.0") ||
	    (attach.iova_policy != UPCIE_IPC_IOVA_POLICY_VA)) {
		printf("# FAILED: attach; err(%d) heap_fd(%d) aspace_fd(%d) heap(%" PRIu64
		       ") ioas(%u)\n",
		       err, heap_fd, aspace_fd, attach.heap_nbytes, attach.ioas_id);
		return -1;
	}

	heap = mmap(NULL, attach.heap_nbytes, PROT_READ, MAP_SHARED, heap_fd, 0);
	if (heap == MAP_FAILED) {
		printf("# FAILED: mmap() of the heap; errno(%d)\n", errno);
		return -1;
	}
	desc = (const void *)(heap + attach.heap_desc_offset);
	if ((desc->version != HOSTMEM_SHARED_DESC_VERSION) ||
	    (desc->kind != HOSTMEM_SHARED_ARITHMETIC) || (desc->nbytes != SERVER_HEAP_NBYTES)) {
		printf("# FAILED: the heap's description is not the server's\n");
		return -1;
	}
	munmap(heap, attach.heap_nbytes);
	close(heap_fd);
	close(aspace_fd);
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
test_heap_memory_belongs_to_its_client(void)
{
	struct upcie_ipc_conn a, b;
	uint64_t offset = 0, other = 0;
	int err;

	if (conn_open_attached(&a) || conn_open_attached(&b)) {
		return -1;
	}

	err = upcie_ipc_conn_heap_alloc(&a, 4096, 0, &offset, NULL);
	if (err || !offset) {
		printf("# FAILED: heap alloc; err(%d) offset(%" PRIu64 ")\n", err, offset);
		return -1;
	}
	err = upcie_ipc_conn_heap_alloc(&b, 4096, 0, &other, NULL);
	if (err || (other == offset)) {
		printf("# FAILED: a second allocation; err(%d) offset(%" PRIu64 ")\n", err, other);
		return -1;
	}
	err = upcie_ipc_conn_heap_free(&b, offset);
	if (err != -ENOENT) {
		printf("# FAILED: freeing another client's memory; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_heap_free(&a, offset);
	if (err) {
		printf("# FAILED: heap free; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_heap_free(&a, offset);
	if (err != -ENOENT) {
		printf("# FAILED: freeing twice; err(%d)\n", err);
		return -1;
	}

	upcie_ipc_conn_close(&a);
	upcie_ipc_conn_close(&b);

	return 0;
}

static int
test_region_needs_attach(void)
{
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ,
		.address = 0xa0000000,
		.size = 0x1000,
		.page_size = 4096,
	};
	struct upcie_ipc_map_report rep = {
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.iova = 0xb0000000,
		.nbytes = 0x1000,
	};
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	uint64_t dbuf[DEV_INFO_NBYTES / 8] = {0};
	struct upcie_ipc_status *status;
	uint64_t offset;
	int memfd, attaches;
	struct vfio_device_info *dinfo = (void *)dbuf;
	struct vfio_region_info info = {0};
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn;
	int err, fd, heap_fd, aspace_fd;
	struct stat st;

	if (conn_open(&conn)) {
		return -1;
	}

	err = upcie_ipc_conn_device_info(&conn, 0, dinfo, sizeof(dbuf));
	if (err || (dinfo->num_regions != VFIO_PCI_NUM_REGIONS)) {
		printf("# FAILED: device info before attach; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, &info, sizeof(info),
					 &fd);
	if (err != -EPERM) {
		printf("# FAILED: region info before attach; err(%d)\n", err);
		return -1;
	}
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x1000));
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	close(memfd);
	if ((err != -EPERM) || (upcie_ipc_conn_map_report(&conn, &rep) != -EPERM) ||
	    (upcie_ipc_conn_heap_alloc(&conn, 4096, 0, &offset, NULL) != -EPERM)) {
		printf("# FAILED: memory before attach; err(%d)\n", err);
		return -1;
	}

	// A domain's refusal leaves the client as unattached as it was
	err = domain_send(&conn, DOMAIN_REFUSE_ATTACH);
	if (!err) {
		err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	}
	if ((err != -EDQUOT) ||
	    (upcie_ipc_conn_heap_alloc(&conn, 4096, 0, &offset, NULL) != -EPERM) ||
	    (upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, &info,
					sizeof(info), &fd) != -EPERM)) {
		printf("# FAILED: an attachment the domain refused; err(%d)\n", err);
		return -1;
	}

	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err) {
		printf("# FAILED: attach; err(%d)\n", err);
		return -1;
	}
	close(heap_fd);
	close(aspace_fd);

	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, &info, sizeof(info),
					 &fd);
	if (err || (fd < 0) || fstat(fd, &st) || (st.st_size != SERVER_BAR0_NBYTES)) {
		printf("# FAILED: region info after attach; err(%d) fd(%d)\n", err, fd);
		return -1;
	}
	close(fd);

	// Attaching again answers as before, and the domain counts the client once
	status = conn_status(&conn, buf, sizeof(buf));
	attaches = status ? status_counts(status)->attaches : -1;
	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (!err) {
		close(heap_fd);
		close(aspace_fd);
	}
	status = conn_status(&conn, buf, sizeof(buf));
	if (err || !status || (status_counts(status)->attaches != attaches)) {
		printf("# FAILED: attach again; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

/**
 * A client attached to the device gets a dma-buf of a range the domain
 * exports, and keeps it after the connection closes
 */
static int
test_a_region_range_is_exported(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_region_export flagged = {
		.hdr = {.op = UPCIE_IPC_OP_DEVICE_REGION_EXPORT, .nbytes = sizeof(flagged)},
		.index = VFIO_PCI_BAR0_REGION_INDEX,
		.flags = 1,
		.nbytes = 4096};
	struct {
		uint32_t dev_index;
		uint32_t index;
		uint64_t offset;
		uint64_t nbytes;
		int expected;
	} cases[] = {
		{0, VFIO_PCI_BAR0_REGION_INDEX, 0, SERVER_EXPORT_NBYTES, 0},
		{0, VFIO_PCI_BAR0_REGION_INDEX, 1024, 1024, 0},
		{0, VFIO_PCI_BAR0_REGION_INDEX, 0, SERVER_EXPORT_NBYTES + 1, -EACCES},
		{0, VFIO_PCI_BAR1_REGION_INDEX, 0, 4096, -EACCES},
		{0, VFIO_PCI_BAR0_REGION_INDEX, 0, 0, -EINVAL},
		{0, VFIO_PCI_BAR0_REGION_INDEX, UINT64_MAX, 2, -EINVAL},
		{1, VFIO_PCI_BAR0_REGION_INDEX, 0, 4096, -ENODEV},
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn conn;
	int err, fd = -1;
	struct stat st;

	if (conn_open(&conn)) {
		return -1;
	}
	err = upcie_ipc_conn_region_export(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, 0, 4096, &fd);
	if ((err != -EPERM) || (fd != -1)) {
		printf("# FAILED: export before attach; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);
	if (conn_open_attached(&conn)) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		err = upcie_ipc_conn_region_export(&conn, cases[i].dev_index, cases[i].index,
						   cases[i].offset, cases[i].nbytes, &fd);
		if (err != cases[i].expected) {
			printf("# FAILED: case %zu; err(%d) expected(%d)\n", i, err,
			       cases[i].expected);
			return -1;
		}
		if (err) {
			continue;
		}
		if (fstat(fd, &st) || (st.st_size != (off_t)cases[i].nbytes)) {
			printf("# FAILED: case %zu; the dma-buf is not the range\n", i);
			return -1;
		}
		close(fd);
	}
	err = upcie_ipc_conn_request(&conn, &flagged.hdr, sizeof(flagged), NULL, 0, NULL, NULL);
	if (err != -EINVAL) {
		printf("# FAILED: flags set; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_region_export(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, 0, 4096, &fd);
	status = conn_status(&conn, buf, sizeof(buf));
	if (err || !status || status_counts(status)->exports_left_open) {
		printf("# FAILED: the server kept an exported dma-buf; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);
	if (fstat(fd, &st) || (st.st_size != 4096)) {
		printf("# FAILED: the dma-buf went with the connection\n");
		return -1;
	}
	close(fd);

	return 0;
}

/**
 * Without a domain that exports, EXPORT is not served; a mediated client may
 * not export, nor a client of a failed device, nor one that takes no
 * descriptor
 */
static int
test_an_export_is_checked(void)
{
	static struct upcie_server srv;
	struct upcie_device dev = {.backend = UPCIE_IPC_BACKEND_UIO, .device_fd = -1};
	struct upcie_ipc_region_export ex = {.hdr = {.op = UPCIE_IPC_OP_DEVICE_REGION_EXPORT,
						     .nbytes = sizeof(ex),
						     .flags = UPCIE_IPC_HDR_TYPE_COMMAND},
					     .index = VFIO_PCI_BAR0_REGION_INDEX,
					     .nbytes = 4096};
	struct upcie_server_conn *conn = &srv.conns[0];
	int reply_fds[UPCIE_IPC_FDS_MAX];
	uint32_t reply_nfds = 0;
	int n, ret = -1;

	if (upcie_server_init(&srv)) {
		return -1;
	}
	srv.ndevs = 1;
	conn->arranged = 1;
	conn->devs = 1;
	conn->fds_max = UPCIE_IPC_FDS_MAX;

	n = upcie_server_dispatch(&srv, conn, &ex.hdr, NULL, 0, reply_fds, &reply_nfds);
	if (n != -EOPNOTSUPP) {
		printf("# FAILED: no region_export; n(%d)\n", n);
		goto out;
	}
	srv.domain.region_export = test_region_export;
	conn->mediated = 1;
	n = upcie_server_dispatch(&srv, conn, &ex.hdr, NULL, 0, reply_fds, &reply_nfds);
	conn->mediated = 0;
	if (n != -EPERM) {
		printf("# FAILED: a mediated client; n(%d)\n", n);
		goto out;
	}
	srv.devs[0].status.flags = UPCIE_IPC_DEV_FLAG_FAILED;
	n = upcie_server_dispatch(&srv, conn, &ex.hdr, NULL, 0, reply_fds, &reply_nfds);
	srv.devs[0].status.flags = 0;
	if (n != -EIO) {
		printf("# FAILED: a failed device; n(%d)\n", n);
		goto out;
	}
	conn->fds_max = 0;
	n = upcie_server_dispatch(&srv, conn, &ex.hdr, NULL, 0, reply_fds, &reply_nfds);
	conn->fds_max = UPCIE_IPC_FDS_MAX;
	if ((n != -EMSGSIZE) || reply_nfds) {
		printf("# FAILED: no room for the dma-buf; n(%d)\n", n);
		goto out;
	}
	if (upcie_device_region_export(&dev, VFIO_PCI_BAR0_REGION_INDEX, 0, 4096) != -EOPNOTSUPP) {
		printf("# FAILED: an export through uio\n");
		goto out;
	}
	ret = 0;
out:
	upcie_server_term(&srv);
	return ret;
}

/**
 * A client detaches from a device marked failed, which the server answers EIO
 * for the commands that use it
 */
static int
test_a_failed_device_is_detached(void)
{
	static struct upcie_server srv;
	struct upcie_ipc_hdr detach = {.op = UPCIE_IPC_OP_DETACH,
				       .nbytes = sizeof(detach),
				       .flags = UPCIE_IPC_HDR_TYPE_COMMAND};
	struct upcie_server_conn *conn = &srv.conns[0];
	int reply_fds[UPCIE_IPC_FDS_MAX];
	uint32_t reply_nfds = 0;
	int n;

	if (upcie_server_init(&srv)) {
		return -1;
	}
	srv.ndevs = 1;
	srv.devs[0].status.flags = UPCIE_IPC_DEV_FLAG_FAILED;
	conn->arranged = 1;
	conn->devs = 1;
	conn->fds_max = UPCIE_IPC_FDS_MAX;
	n = upcie_server_dispatch(&srv, conn, &detach, NULL, 0, reply_fds, &reply_nfds);
	upcie_server_term(&srv);
	if ((n != (int)sizeof(detach)) || conn->devs) {
		printf("# FAILED: detach from a failed device; n(%d) devs(0x%" PRIx64 ")\n", n,
		       (uint64_t)conn->devs);
		return -1;
	}

	return 0;
}

/**
 * A removed device's index stays held while a client keeps a mapping made for
 * the device, also once the client has detached, but not for a heap
 * allocation, which names no device
 */
static int
test_a_mapping_holds_the_index_of_its_device(void)
{
	static struct upcie_server srv;
	struct upcie_server_map *map, *heap;
	struct upcie_server_conn *conn;
	int sv[2], held, ret = -1;

	if (upcie_server_init(&srv) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) ||
	    upcie_server_adopt(&srv, sv[0])) {
		return -1;
	}
	conn = &srv.conns[0];
	srv.ndevs = 2;
	srv.devs[1].status.flags = UPCIE_IPC_DEV_FLAG_REMOVED;
	heap = upcie_server_map_add(conn, UPCIE_IPC_MAP_KIND_HEAP, 0x100000, 4096);
	map = upcie_server_map_add(conn, UPCIE_IPC_MAP_KIND_HOST_FD, 0x200000, 4096);
	if (!heap || !map) {
		goto out;
	}
	heap->dev_index = 1;
	map->dev_index = 1;
	held = upcie_server_dev_held(&srv, 1);
	map->used = 0;
	if (!held || upcie_server_dev_held(&srv, 1)) {
		printf("# FAILED: with the mapping held(%d), without it held(%d)\n", held,
		       upcie_server_dev_held(&srv, 1));
		goto out;
	}
	ret = 0;
out:
	close(sv[1]);
	upcie_server_term(&srv);
	return ret;
}

static int
test_reset_waits_for_the_only_user(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn a, b;
	struct upcie_ipc_status *status;
	int err, heap_fd, aspace_fd, resets;

	if (conn_open(&a) || conn_open(&b)) {
		return -1;
	}
	for (int i = 0; i < 2; ++i) {
		err = upcie_ipc_conn_attach(i ? &b : &a, 0, &attach, &heap_fd, &aspace_fd);
		if (err) {
			printf("# FAILED: attach; err(%d)\n", err);
			return -1;
		}
		close(heap_fd);
		close(aspace_fd);
	}

	err = upcie_ipc_conn_device_reset(&a, 0);
	if (err != -EBUSY) {
		printf("# FAILED: reset of a shared device; err(%d)\n", err);
		return -1;
	}

	upcie_ipc_conn_close(&b);
	status = conn_status_clients(&a, buf, sizeof(buf), 1);
	if (!status) {
		return -1;
	}
	resets = status_counts(status)->resets;

	err = upcie_ipc_conn_device_reset(&a, 0);
	status = conn_status(&a, buf, sizeof(buf));
	if (err || !status || (status_counts(status)->resets != resets + 1)) {
		printf("# FAILED: reset by the only user; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&a);

	return 0;
}

static int
test_dma_maps_go_with_their_client(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.address = 0x40000000,
		.size = 0x200000,
		.page_size = 4096,
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_status_map *entry = NULL;
	struct upcie_ipc_status_client *client;
	struct upcie_ipc_conn a, b;
	struct counts before;
	uint64_t region;
	int err, memfd;

	if (conn_open_attached(&a) || conn_open_attached(&b)) {
		return -1;
	}
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x200000));

	status = conn_status_clients(&b, buf, sizeof(buf), 2);
	if (!status) {
		return -1;
	}
	before = *status_counts(status);

	err = upcie_ipc_conn_dma_map(&a, &map, memfd);
	if (err || !map.region) {
		printf("# FAILED: dma map; err(%d)\n", err);
		return -1;
	}
	region = map.region;
	map.address = 0x40100000;
	err = upcie_ipc_conn_dma_map(&b, &map, memfd);
	if (err != -EEXIST) {
		printf("# FAILED: an overlapping dma map of another client; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&b, region);
	if (err != -ENOENT) {
		printf("# FAILED: unmap of another client's mapping; err(%d)\n", err);
		return -1;
	}
	close(memfd);

	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	for (uint16_t i = 0; i < status->nmaps; ++i) {
		struct upcie_ipc_status_map *m =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, i);

		if ((m->kind == UPCIE_IPC_MAP_KIND_HOST_FD) && (m->iova == 0x40000000)) {
			entry = m;
		}
	}
	client = NULL;
	for (uint16_t i = 0; entry && (i < status->nclients); ++i) {
		struct upcie_ipc_status_client *c =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, i);

		if (c->id == entry->client) {
			client = c;
		}
	}
	if (!entry || !client || (entry->nbytes != 0x200000) ||
	    (client->nmaps[UPCIE_IPC_MAP_KIND_HOST_FD] != 1) || (client->pid != getpid())) {
		printf("# FAILED: the status does not list the mapping as the client's\n");
		return -1;
	}

	upcie_ipc_conn_close(&a);
	status = conn_status_clients(&b, buf, sizeof(buf), 1);
	if (!status) {
		return -1;
	}
	if (status->nmaps || (status_counts(status)->unmaps != before.unmaps + 1) ||
	    (status_counts(status)->releases != before.releases + 1) ||
	    (status_counts(status)->held_at_release != before.held_at_release + 1)) {
		printf("# FAILED: after the client went, nmaps(%u) unmaps(%d) releases(%d) "
		       "held(%d)\n",
		       status->nmaps, status_counts(status)->unmaps,
		       status_counts(status)->releases, status_counts(status)->held_at_release);
		return -1;
	}
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * DMA_UNMAP does not remove a reported mapping, whatever its kind; the client
 * reports its removal, and the server unmaps it
 */
static int
test_reported_mappings_are_removed_by_report(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report rep = {
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.iova = 0x80000000,
		.nbytes = 0x1000,
	};
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ,
		.address = 0x90000000,
		.size = 0x1000,
		.page_size = 4096,
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn conn;
	struct counts before;
	int err, memfd;

	if (conn_open_attached(&conn)) {
		return -1;
	}
	// The report then takes the slot of a mapping, whose handle names the
	// slot's current generation
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x1000));
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	close(memfd);
	if (err || upcie_ipc_conn_dma_unmap(&conn, map.region)) {
		printf("# FAILED: dma map and unmap; err(%d)\n", err);
		return -1;
	}
	rep.hdr.dev_index = 1;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err != -ENODEV) {
		printf("# FAILED: map report for no device; err(%d)\n", err);
		return -1;
	}
	rep.hdr.dev_index = 0;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err) {
		printf("# FAILED: map report; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&conn, rep.region);
	if (!rep.region || (err != -ENOENT)) {
		printf("# FAILED: DMA_UNMAP of a reported mapping; err(%d)\n", err);
		return -1;
	}
	status = conn_status(&conn, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	before = *status_counts(status);
	if (before.unmaps_without_cookie) {
		printf("# FAILED: an unmap without the cookie its map set\n");
		return -1;
	}
	rep.removed = 1;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err) {
		printf("# FAILED: report of the removal; err(%d)\n", err);
		return -1;
	}
	status = conn_status(&conn, buf, sizeof(buf));
	if (!status || (status_counts(status)->unmaps != before.unmaps + 1)) {
		printf("# FAILED: the server did not unmap the removed mapping\n");
		return -1;
	}
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err != -ENOENT) {
		printf("# FAILED: report of a removal twice; err(%d)\n", err);
		return -1;
	}
	// A removal names only a reported mapping, not one of the same kind
	// that the server made
	map.flags |= UPCIE_IPC_DMA_MAP_FLAG_DMABUF;
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x1000));
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	close(memfd);
	if (err) {
		printf("# FAILED: dma map of a dma-buf; err(%d)\n", err);
		return -1;
	}
	rep.kind = UPCIE_IPC_MAP_KIND_DMABUF;
	rep.iova = map.address;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if ((err != -ENOENT) || upcie_ipc_conn_dma_unmap(&conn, map.region)) {
		printf("# FAILED: report of the removal of a mapping the server made; "
		       "err(%d)\n",
		       err);
		return -1;
	}
	// Nor does DMA_UNMAP remove a reported dma-buf, a kind it removes when
	// the server made the mapping
	rep.removed = 0;
	rep.iova = 0xa0000000;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err || !rep.region) {
		printf("# FAILED: map report of a dma-buf; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&conn, rep.region);
	if (err != -ENOENT) {
		printf("# FAILED: DMA_UNMAP of a reported dma-buf; err(%d)\n", err);
		return -1;
	}
	rep.removed = 1;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err) {
		printf("# FAILED: report of the removal of a dma-buf; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
test_observer_reads_only(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;
	uint64_t dbuf[DEV_INFO_NBYTES / 8] = {0};
	struct upcie_ipc_attach attach;
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, obs;
	int err, heap_fd, aspace_fd, found = 0;

	if (conn_open(&a)) {
		return -1;
	}
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_ADMIT_OBSERVER;
	err = upcie_ipc_conn_request(&a, msg, sizeof(cmd), NULL, 0, NULL, NULL);
	if (err || conn_open(&obs)) {
		printf("# FAILED: asking for an observer; err(%d)\n", err);
		return -1;
	}
	if (!(obs.flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) {
		printf("# FAILED: version did not say observer; flags(0x%x)\n", obs.flags);
		return -1;
	}

	err = upcie_ipc_conn_attach(&obs, 0, &attach, &heap_fd, &aspace_fd);
	if ((err != -EPERM) || (heap_fd != -1)) {
		printf("# FAILED: an observer attached; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_device_info(&obs, 0, (void *)dbuf, sizeof(dbuf));
	status = conn_status(&obs, buf, sizeof(buf));
	if (err || !status) {
		printf("# FAILED: an observer read nothing; err(%d)\n", err);
		return -1;
	}
	for (uint16_t i = 0; i < status->nclients; ++i) {
		struct upcie_ipc_status_client *c =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, i);

		found += (c->flags & UPCIE_IPC_CLIENT_FLAG_OBSERVER) ? 1 : 0;
	}
	if (found != 1) {
		printf("# FAILED: the status lists %d observers\n", found);
		return -1;
	}

	upcie_ipc_conn_close(&obs);
	upcie_ipc_conn_close(&a);

	return 0;
}

static int
domain_send(struct upcie_ipc_conn *conn, char what)
{
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = (uint8_t)what;

	return upcie_ipc_conn_request(conn, msg, sizeof(cmd), NULL, 0, NULL, NULL);
}

/**
 * Wait until the domain has deferred n answers and releases in all
 */
static struct upcie_ipc_status *
conn_status_deferred(struct upcie_ipc_conn *conn, uint8_t *buf, size_t nbytes, int n)
{
	for (int i = 0; i < 1000; ++i) {
		struct upcie_ipc_status *status = conn_status(conn, buf, nbytes);

		if (!status || (status_counts(status)->deferred >= n)) {
			return status;
		}
		usleep(1000);
	}

	printf("# FAILED: the domain did not come to %d deferred\n", n);
	return NULL;
}

struct deferred_echo {
	struct upcie_ipc_conn *conn;
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 16];
	int err;
};

static void *
deferred_echo_main(void *arg)
{
	struct deferred_echo *d = arg;
	struct upcie_ipc_hdr *msg = (void *)d->cmd;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(d->cmd);
	d->cmd[sizeof(*msg)] = DOMAIN_DEFER;
	for (size_t i = sizeof(*msg) + 1; i < sizeof(d->cmd); ++i) {
		d->cmd[i] = (uint8_t)i;
	}
	d->err = upcie_ipc_conn_request(d->conn, msg, sizeof(d->cmd), NULL, 0, NULL, NULL);

	return NULL;
}

static void *
deferred_fail_main(void *arg)
{
	struct deferred_echo *d = arg;
	struct upcie_ipc_hdr *msg = (void *)d->cmd;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(*msg) + 1;
	d->cmd[sizeof(*msg)] = DOMAIN_DEFER_FAIL;
	d->err = upcie_ipc_conn_request(d->conn, msg, sizeof(*msg) + 1, NULL, 0, NULL, NULL);

	return NULL;
}

/**
 * A failed reply may say why, also when the domain fails the command later;
 * the client keeps the text of the last failure, cut to its room, also from a
 * reply longer than the room the caller gave
 */
static int
test_a_failure_says_why(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	const char text[] = "the device takes one client at a time";
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1 + sizeof(text)] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;
	struct deferred_echo d = {0};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	pthread_t thread;
	size_t n;
	int deferred, err;

	if (conn_open(&a) || conn_open(&b)) {
		return -1;
	}
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_FAIL_TEXT;
	memcpy(&cmd[sizeof(*msg) + 1], text, sizeof(text));
	err = upcie_ipc_conn_request(&a, msg, sizeof(cmd), NULL, 0, NULL, NULL);
	if ((err != -EBUSY) || strcmp(a.error_text, text)) {
		printf("# FAILED: a failure with a reason; err(%d) text(%s)\n", err, a.error_text);
		return -1;
	}
	err = domain_send(&a, DOMAIN_FAIL_TEXT);
	n = strlen(a.error_text);
	if ((err != -EBUSY) || (n != UPCIE_IPC_ERROR_TEXT_NBYTES - 1) ||
	    (strspn(a.error_text, "r") != n)) {
		printf("# FAILED: a reason longer than the reply's room; err(%d) n(%zu)\n", err, n);
		return -1;
	}
	// A text a command that succeeded left goes with no later failure
	err = domain_send(&a, DOMAIN_TEXT_OK);
	if (!err) {
		err = domain_send(&a, DOMAIN_FAIL);
	}
	if ((err != -EIO) || a.error_text[0]) {
		printf("# FAILED: a failure without a reason; err(%d) text(%s)\n", err,
		       a.error_text);
		return -1;
	}

	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	deferred = status_counts(status)->deferred;
	d.conn = &a;
	assert(!pthread_create(&thread, NULL, deferred_fail_main, &d));
	status = conn_status_deferred(&b, buf, sizeof(buf), deferred + 1);
	if (!status) {
		return -1;
	}
	err = domain_send(&b, DOMAIN_GO);
	pthread_join(thread, NULL);
	if (err || (d.err != -EBUSY) || strcmp(a.error_text, DOMAIN_TEXT_LATER)) {
		printf("# FAILED: a deferred failure with a reason; go(%d) err(%d) text(%s)\n",
		       err, d.err, a.error_text);
		return -1;
	}
	if (!conn_status(&a, buf, sizeof(buf))) {
		return -1;
	}
	upcie_ipc_conn_close(&a);
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * While a client waits for an answer the domain's thread owes, another
 * client is served; the answer then arrives, and the first client goes on
 */
static int
test_deferred_answer_does_not_stall_others(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct deferred_echo d = {0};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	struct upcie_ipc_hdr *msg = (void *)d.cmd;
	pthread_t thread;
	int deferred, err;

	if (conn_open(&a) || conn_open(&b)) {
		return -1;
	}
	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	deferred = status_counts(status)->deferred;

	d.conn = &a;
	assert(!pthread_create(&thread, NULL, deferred_echo_main, &d));
	status = conn_status_deferred(&b, buf, sizeof(buf), deferred + 1);
	if (!status) {
		return -1;
	}
	err = domain_send(&b, DOMAIN_GO);
	pthread_join(thread, NULL);
	if (err || d.err || (msg->nbytes != sizeof(d.cmd)) ||
	    !(msg->flags & UPCIE_IPC_HDR_TYPE_REPLY)) {
		printf("# FAILED: the deferred answer; go(%d) err(%d) nbytes(%u)\n", err, d.err,
		       msg->nbytes);
		return -1;
	}
	for (size_t i = sizeof(*msg) + 1; i < sizeof(d.cmd); ++i) {
		if (d.cmd[i] != (uint8_t)i) {
			printf("# FAILED: the deferred answer differs at byte %zu\n", i);
			return -1;
		}
	}
	if (!conn_status(&a, buf, sizeof(buf))) {
		printf("# FAILED: the client was not served after its deferred answer\n");
		return -1;
	}

	upcie_ipc_conn_close(&a);
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * A callback that answers through upcie_server_done() gets -EDEADLK, and the
 * server goes on
 */
static int
test_answer_from_a_callback_is_refused(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_conn a;
	int err;

	if (conn_open(&a)) {
		return -1;
	}
	err = domain_send(&a, DOMAIN_DONE_INLINE);
	if (err) {
		printf("# FAILED: upcie_server_done() from a callback; err(%d)\n", err);
		return -1;
	}
	if (!conn_status(&a, buf, sizeof(buf))) {
		printf("# FAILED: the client was not served after the callback\n");
		return -1;
	}

	upcie_ipc_conn_close(&a);

	return 0;
}

/**
 * A release the domain defers holds the client's place and mappings until
 * the domain finishes it
 */
static int
test_deferred_release_holds_the_client(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.address = 0x60000000,
		.size = 0x200000,
		.page_size = 4096,
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	struct counts before;
	int err, memfd;

	if (conn_open_attached(&a) || conn_open(&b)) {
		return -1;
	}
	status = conn_status_clients(&b, buf, sizeof(buf), 2);
	if (!status) {
		return -1;
	}
	before = *status_counts(status);

	memfd = memfd_create("upcie-test-release", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x200000));
	err = upcie_ipc_conn_dma_map(&a, &map, memfd);
	close(memfd);
	if (err || domain_send(&a, DOMAIN_DEFER_RELEASE)) {
		printf("# FAILED: setting up a deferred release; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&a);

	status = conn_status_deferred(&b, buf, sizeof(buf), before.deferred + 1);
	if (!status) {
		return -1;
	}
	if ((status->nclients != 2) || (status->nmaps != 1) ||
	    (status_counts(status)->unmaps != before.unmaps)) {
		printf("# FAILED: while the release is owed, nclients(%u) nmaps(%u) unmaps(%d)\n",
		       status->nclients, status->nmaps, status_counts(status)->unmaps);
		return -1;
	}

	err = domain_send(&b, DOMAIN_GO);
	status = conn_status_clients(&b, buf, sizeof(buf), 1);
	if (err || !status || status->nmaps ||
	    (status_counts(status)->unmaps != before.unmaps + 1)) {
		printf("# FAILED: after the release was finished; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * More mappings than one status message holds are listed in part, and the
 * status says so
 */
static int
test_status_says_when_maps_are_cut(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report rep = {.kind = UPCIE_IPC_MAP_KIND_HOST, .nbytes = 0x1000};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn conn;
	const int nreports = 500;
	int err;

	if (conn_open_attached(&conn)) {
		return -1;
	}
	for (int i = 0; i < nreports; ++i) {
		rep.iova = 0x100000000ULL + (uint64_t)i * 0x1000;
		err = upcie_ipc_conn_map_report(&conn, &rep);
		if (err) {
			printf("# FAILED: map report %d; err(%d)\n", i, err);
			return -1;
		}
	}

	status = conn_status(&conn, buf, sizeof(buf));
	if (!status || !(status->flags & UPCIE_IPC_STATUS_FLAG_MAPS_CUT) ||
	    (status->nmaps >= nreports) || !status->nmaps) {
		printf("# FAILED: a status of %d mappings; flags(0x%x) nmaps(%u)\n", nreports,
		       status ? status->flags : 0, status ? status->nmaps : 0);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
test_heap_alignment_must_be_a_power_of_two(void)
{
	uint64_t offset = 0;
	struct upcie_ipc_conn a;
	int err;

	if (conn_open_attached(&a)) {
		return -1;
	}
	err = upcie_ipc_conn_heap_alloc(&a, 8192, 3, &offset, NULL);
	if (err != -EINVAL) {
		printf("# FAILED: alignment 3; err(%d) offset(%" PRIu64 ")\n", err, offset);
		return -1;
	}
	err = upcie_ipc_conn_heap_alloc(&a, 8192, UINT64_MAX, &offset, NULL);
	if (err != -EINVAL) {
		printf("# FAILED: alignment UINT64_MAX; err(%d) offset(%" PRIu64 ")\n", err,
		       offset);
		return -1;
	}
	upcie_ipc_conn_close(&a);

	return 0;
}

/**
 * A client trusted with the address space reports what it maps there. The
 * server unmaps a reported mapping when the client goes, so a report must not
 * overlap another mapping, nor a mapping a report
 */
static int
test_reported_mappings_go_with_their_client(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report rep = {
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.iova = 0x1100000,
		.nbytes = 0x200000,
	};
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.address = 0x1200000,
		.size = 0x200000,
		.page_size = 4096,
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	struct counts before;
	int err, memfd;

	if (conn_open_attached(&a) || conn_open_attached(&b)) {
		return -1;
	}
	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	before = *status_counts(status);
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err) {
		printf("# FAILED: map report; err(%d)\n", err);
		return -1;
	}
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x200000));
	err = upcie_ipc_conn_dma_map(&b, &map, memfd);
	if (err != -EEXIST) {
		printf("# FAILED: DMA_MAP over a reported mapping; err(%d)\n", err);
		return -1;
	}
	map.address = 0x1400000;
	err = upcie_ipc_conn_dma_map(&b, &map, memfd);
	close(memfd);
	if (err) {
		printf("# FAILED: DMA_MAP beside a reported mapping; err(%d)\n", err);
		return -1;
	}
	rep.iova = 0x1500000;
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err != -EEXIST) {
		printf("# FAILED: a report over a mapping; err(%d)\n", err);
		return -1;
	}
	// The heap of the test server lies at IOVA 0
	rep.iova = SERVER_HEAP_NBYTES - 0x1000;
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err != -EEXIST) {
		printf("# FAILED: a report over the heap; err(%d)\n", err);
		return -1;
	}
	rep.iova = 0x1000;
	rep.nbytes = UINT64_MAX;
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err != -EINVAL) {
		printf("# FAILED: report of a range that wraps; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&a);

	status = conn_status_clients(&b, buf, sizeof(buf), 1);
	if (!status || (status_counts(status)->unmaps != before.unmaps + 1)) {
		printf("# FAILED: the reported mapping was not unmapped at release\n");
		return -1;
	}
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * A report whose range was given to a later mapping, as when the client
 * unmapped it and went before reporting the removal, is not unmapped at the
 * client's release, since the unmap would remove the later mapping
 */
static int
test_a_stale_report_unmaps_no_later_mapping(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report rep = {
		.kind = UPCIE_IPC_MAP_KIND_HOST,
		.iova = 0x1100000,
		.nbytes = 0x200000,
	};
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA,
		.address = 0x1180000,
		.size = 0x1000,
		.page_size = 4096,
	};
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	struct counts before;
	int err, memfd;

	if (conn_open_attached(&a) || conn_open_attached(&b)) {
		return -1;
	}
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err) {
		printf("# FAILED: map report; err(%d)\n", err);
		return -1;
	}
	rep.removed = 1;
	// The test's mapper gives the IOVA the client named
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x1000));
	err = upcie_ipc_conn_dma_map(&b, &map, memfd);
	close(memfd);
	if (err || (map.address != 0x1180000)) {
		printf("# FAILED: a mapping the server placed; err(%d)\n", err);
		return -1;
	}
	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	before = *status_counts(status);
	err = upcie_ipc_conn_map_report(&a, &rep);
	if (err != -EBUSY) {
		printf("# FAILED: removal of a stale report; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&a);
	status = conn_status_clients(&b, buf, sizeof(buf), 1);
	if (!status || (status_counts(status)->unmaps != before.unmaps)) {
		printf("# FAILED: the removal or the release unmapped a stale report\n");
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&b, map.region);
	if (err) {
		printf("# FAILED: unmap of the later mapping; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&b);

	return 0;
}

/**
 * DMA_MAP is about a device, and reads the address only under a policy where
 * the client chooses it
 */
static int
test_dma_map_reads_what_its_policy_needs(void)
{
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ,
		.address = 0xfffffffffffff7ffULL,
		.size = 0x1000,
		.page_size = 4096,
	};
	struct upcie_ipc_conn conn;
	int err, memfd;

	if (conn_open_attached(&conn)) {
		return -1;
	}
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x1000));
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	if (err != -EINVAL) {
		printf("# FAILED: an IOVA that wraps; err(%d)\n", err);
		return -1;
	}
	map.flags |= UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA;
	map.hdr.dev_index = 1;
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	if (err != -ENODEV) {
		printf("# FAILED: a device the server does not have; err(%d)\n", err);
		return -1;
	}
	map.hdr.dev_index = 0;
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	close(memfd);
	if (err || upcie_ipc_conn_dma_unmap(&conn, map.region)) {
		printf("# FAILED: an address the server does not read; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

/**
 * upcie_server_send() answers an oversized reply with EMSGSIZE, and says so;
 * the owed command then counts as failed
 */
static int
test_send_refuses_an_oversized_reply(void)
{
	static struct upcie_server srv;
	struct upcie_ipc_hdr reply = {0}, got = {0};
	struct upcie_server_conn *conn;
	int sv[2], err, rc;

	assert(!upcie_server_init(&srv));
	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
	conn = &srv.conns[0];
	conn->sock = sv[0];
	conn->msg_nbytes_max = 4096;
	conn->fds_max = 1;
	conn->owed = 1;
	conn->owed_cmd = (struct upcie_ipc_hdr){
		.op = UPCIE_IPC_OP_DOMAIN,
		.msg_id = 9,
		.nbytes = sizeof(reply),
	};

	err = upcie_server_send(&srv, conn, &reply, 4097, NULL, 0);
	rc = upcie_ipc_recv(sv[1], &got, sizeof(got), NULL, NULL, MSG_DONTWAIT);
	if ((err != -EMSGSIZE) || rc || !(got.flags & UPCIE_IPC_HDR_FLAG_ERROR) ||
	    (got.error != EMSGSIZE) || (got.msg_id != 9)) {
		printf("# FAILED: oversized reply; err(%d) flags(0x%x) error(%u)\n", err,
		       got.flags, got.error);
		upcie_server_term(&srv);
		close(sv[1]);
		return -1;
	}
	// A reset answered with the error does not clear the device's failure
	srv.ndevs = 1;
	srv.devs[0].status.flags = UPCIE_IPC_DEV_FLAG_FAILED;
	conn->owed = 1;
	conn->owed_cmd.op = UPCIE_IPC_OP_DEVICE_RESET;
	err = upcie_server_send(&srv, conn, &reply, 4097, NULL, 0);
	rc = upcie_ipc_recv(sv[1], &got, sizeof(got), NULL, NULL, MSG_DONTWAIT);
	upcie_server_term(&srv);
	close(sv[1]);
	if ((err != -EMSGSIZE) || rc || !(srv.devs[0].status.flags & UPCIE_IPC_DEV_FLAG_FAILED)) {
		printf("# FAILED: oversized reply to a reset; err(%d) flags(0x%x)\n", err,
		       srv.devs[0].status.flags);
		return -1;
	}

	return 0;
}

/**
 * Every operation refuses a command shorter than upcie_ipc_op_cmd_nbytes()
 * gives, and the connection goes on
 */
static int
test_short_commands_are_refused(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_conn conn;

	if (conn_open(&conn)) {
		return -1;
	}
	for (uint32_t op = UPCIE_IPC_OP_VERSION + 1; op <= UPCIE_IPC_OP_DOMAIN; ++op) {
		struct upcie_ipc_hdr msg = {.op = (uint16_t)op, .nbytes = sizeof(msg)};
		int err;

		if (upcie_ipc_op_cmd_nbytes(op) <= sizeof(msg)) {
			continue;
		}
		err = upcie_ipc_conn_request(&conn, &msg, sizeof(msg), NULL, 0, NULL, NULL);
		if (err != -EINVAL) {
			printf("# FAILED: op(%u) with the header alone; err(%d)\n", op, err);
			return -1;
		}
	}
	if (!conn_status(&conn, buf, sizeof(buf))) {
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
conn_raw(void)
{
	struct timeval timeout = {.tv_sec = 5};
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock;

	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	assert(sock >= 0);
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_path);
	assert(!connect(sock, (struct sockaddr *)&addr, sizeof(addr)));
	assert(!setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));

	return sock;
}

/**
 * Send VERSION proposing msg_nbytes_max; return 0 or the errno of the reply
 */
static int
version_raw_minor(int sock, uint32_t msg_nbytes_max, uint16_t minor, uint16_t *their_minor)
{
	struct upcie_ipc_version version = {
		.hdr = {.op = UPCIE_IPC_OP_VERSION, .nbytes = sizeof(version)},
		.major = UPCIE_IPC_VERSION_MAJOR,
		.minor = minor,
		.msg_nbytes_max = msg_nbytes_max,
		.fds_max = UPCIE_IPC_FDS_MAX,
	};
	int err;

	err = upcie_ipc_send(sock, &version.hdr, NULL, 0);
	if (!err) {
		err = upcie_ipc_recv(sock, &version.hdr, sizeof(version), NULL, NULL, 0);
	}
	if (err) {
		return err;
	}
	if (their_minor) {
		*their_minor = version.minor;
	}

	return (version.hdr.flags & UPCIE_IPC_HDR_FLAG_ERROR) ? -(int)version.hdr.error : 0;
}

static int
version_raw(int sock, uint32_t msg_nbytes_max)
{
	return version_raw_minor(sock, msg_nbytes_max, UPCIE_IPC_VERSION_MINOR, NULL);
}

static int
closed_by_server(int sock)
{
	struct upcie_ipc_hdr msg;

	return upcie_ipc_recv(sock, &msg, sizeof(msg), NULL, NULL, 0) == -ENOTCONN;
}

/**
 * A command with FLAG_ERROR, and a message of an undefined type, get EPROTO,
 * and the server ends the connection
 */
static int
test_malformed_commands_end_the_connection(void)
{
	const uint32_t flags[] = {UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_ERROR,
				  UPCIE_IPC_HDR_TYPE_REPLY + 1};

	for (size_t i = 0; i < sizeof(flags) / sizeof(*flags); ++i) {
		struct upcie_ipc_hdr msg = {
			.op = UPCIE_IPC_OP_STATUS, .nbytes = sizeof(msg), .flags = flags[i]};
		int sock = conn_raw();
		int err = version_raw(sock, UPCIE_IPC_MSG_NBYTES_BASE);

		if (!err) {
			err = upcie_ipc_send(sock, &msg, NULL, 0);
		}
		if (!err) {
			err = upcie_ipc_recv(sock, &msg, sizeof(msg), NULL, NULL, 0);
		}
		if (err || !(msg.flags & UPCIE_IPC_HDR_FLAG_ERROR) || (msg.error != EPROTO) ||
		    !closed_by_server(sock)) {
			printf("# FAILED: flags(0x%x); err(%d) reply flags(0x%x) error(%u)\n",
			       flags[i], err, msg.flags, msg.error);
			close(sock);
			return -1;
		}
		close(sock);
	}

	return 0;
}

/**
 * A heap on hugepages without an IOMMU keeps the hugepages' descriptor, which
 * ATTACH passes, and leaves it open, as the hugepages own it
 */
static int
test_a_hostmem_heap_keeps_its_descriptor(void)
{
	const size_t pgsz = 2 * 1024 * 1024;
	struct hostmem_config config = {.hugepgsz = 2 * 1024 * 1024};
	uint64_t phys_lut[1] = {0x100000000ULL};
	struct hostmem_hugepage hp = {.size = pgsz, .config = &config, .phys_lut = phys_lut,
				      .nphys = 1};
	struct dmamem dmem;
	uint8_t *reserve;
	int ret = -1;

	hp.fd = memfd_create("upcie-test-hostmem", MFD_CLOEXEC);
	if ((hp.fd < 0) || ftruncate(hp.fd, (off_t)pgsz)) {
		return -1;
	}
	reserve = mmap(NULL, 2 * pgsz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (reserve == MAP_FAILED) {
		close(hp.fd);
		return -1;
	}
	hp.virt = mmap((void *)(((uintptr_t)reserve + pgsz - 1) & ~(uintptr_t)(pgsz - 1)), pgsz,
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, hp.fd, 0);
	if ((hp.virt == MAP_FAILED) || dmamem_from_hostmem_registry(&dmem, &hp, 0)) {
		printf("# FAILED: dmamem_from_hostmem_registry()\n");
		goto out;
	}
	if (dmem.fd != hp.fd) {
		printf("# FAILED: the heap's descriptor is %d, not the hugepages' %d\n", dmem.fd,
		       hp.fd);
		dmamem_destroy(&dmem);
		goto out;
	}
	dmamem_destroy(&dmem);
	if (fcntl(hp.fd, F_GETFD) < 0) {
		printf("# FAILED: dmamem_destroy() closed the hugepages' descriptor\n");
		hp.fd = -1;
		goto out;
	}
	ret = 0;
out:
	munmap(reserve, 2 * pgsz);
	if (hp.fd >= 0) {
		close(hp.fd);
	}
	return ret;
}

#define GRANULE_NBYTES (2ULL * 1024 * 1024)

struct granules {
	uint64_t used;      ///< A bit per granule of the heap
	uint64_t short_by;  ///< Report an allocation this much shorter than asked
	uint64_t skew;      ///< Report an offset this far past the granule
	uint32_t nallocs;
	uint32_t nfrees;
};

static int
granule_alloc(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn), uint64_t nbytes,
	      uint64_t UPCIE_UNUSED(align), uint64_t *offset, uint64_t *alloc_nbytes)
{
	struct granules *g = arg;

	if (nbytes > GRANULE_NBYTES) {
		return -ENOMEM;
	}
	for (uint64_t i = 0; i < 4; ++i) {
		if (!(g->used & (1ULL << i))) {
			g->used |= 1ULL << i;
			g->nallocs += 1;
			*offset = i * GRANULE_NBYTES + g->skew;
			*alloc_nbytes = GRANULE_NBYTES - g->short_by - g->skew;
			return 0;
		}
	}

	return -ENOMEM;
}

static void
granule_free(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn), uint64_t offset)
{
	struct granules *g = arg;

	g->used &= ~(1ULL << (offset / GRANULE_NBYTES));
	g->nfrees += 1;
}

static uint64_t g_heap_align; ///< The alignment heap_op() asks for

static int
heap_op(struct upcie_server *srv, uint16_t op, uint64_t nbytes, uint64_t *offset,
	uint64_t *region)
{
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = op, .nbytes = sizeof(alloc), .flags = UPCIE_IPC_HDR_TYPE_COMMAND},
		.nbytes = nbytes,
		.align = g_heap_align,
		.offset = *offset};
	int reply_fds[UPCIE_IPC_FDS_MAX];
	uint32_t reply_nfds = 0;
	int n;

	n = upcie_server_dispatch(srv, &srv->conns[0], &alloc.hdr, NULL, 0, reply_fds,
				  &reply_nfds);
	*offset = alloc.offset;
	if (region) {
		*region = alloc.region;
	}

	return n;
}

/**
 * A heap without an IOMMU resolves per granule, so the address of a range in a
 * heap allocation comes from the server's table, and a range across granules
 * that are not contiguous has no one address
 */
static int
test_a_heap_without_an_iommu_translates_per_granule(void)
{
	static struct upcie_server srv;
	static struct dmamem dmem;
	static struct dmamem_heap heap;
	struct hostmem_config config = {.hugepgsz = GRANULE_NBYTES};
	uint64_t phys_lut[4] = {0x100000000ULL, 0x100200000ULL, 0x500000000ULL, 0x500200000ULL};
	struct hostmem_hugepage hp = {
		.size = 4 * GRANULE_NBYTES, .config = &config, .phys_lut = phys_lut, .nphys = 4};
	struct {
		uint64_t offset;
		uint64_t nbytes;
		int err;
	} ranges[] = {
		{0x1000, GRANULE_NBYTES, 0},
		{GRANULE_NBYTES + 0x10, 0x10, 0},
		{2 * GRANULE_NBYTES - 0x1000, 0x2000, -EOPNOTSUPP},
		{2 * GRANULE_NBYTES + 0x10, GRANULE_NBYTES - 0x10, 0},
	};
	uint64_t offset = 0, region = 0;
	uint8_t *reserve;
	int sv[2] = {-1, -1}, ret = -1, n;

	hp.fd = memfd_create("upcie-test-hostmem", MFD_CLOEXEC);
	reserve = mmap(NULL, 5 * GRANULE_NBYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if ((hp.fd < 0) || ftruncate(hp.fd, (off_t)hp.size) || (reserve == MAP_FAILED)) {
		return -1;
	}
	hp.virt = mmap((void *)(((uintptr_t)reserve + GRANULE_NBYTES - 1) &
				~(uintptr_t)(GRANULE_NBYTES - 1)),
		       hp.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, hp.fd, 0);
	if ((hp.virt == MAP_FAILED) || dmamem_from_hostmem_registry(&dmem, &hp, 0) ||
	    dmamem_heap_init(&heap, &dmem, 4096) || upcie_server_init(&srv) ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) || upcie_server_adopt(&srv, sv[0])) {
		printf("# FAILED: setup\n");
		goto out;
	}
	srv.heap = &heap;
	srv.ndevs = 1;
	srv.conns[0].arranged = 1;
	srv.conns[0].devs = 1;

	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 3 * GRANULE_NBYTES, &offset, &region);
	if ((n < 0) || (offset >= GRANULE_NBYTES)) {
		printf("# FAILED: HEAP_ALLOC; n(%d) offset(0x%" PRIx64 ")\n", n, offset);
		goto out;
	}
	for (size_t i = 0; i < sizeof(ranges) / sizeof(*ranges); ++i) {
		const struct upcie_ipc_ring_buf buf = {.region = region,
						       .offset = ranges[i].offset - offset,
						       .nbytes = ranges[i].nbytes};
		uint64_t want = phys_lut[ranges[i].offset / GRANULE_NBYTES] +
				ranges[i].offset % GRANULE_NBYTES;
		struct upcie_server_map *held = NULL;
		uint64_t iova = 0;
		int err;

		err = upcie_server_region_get(&srv.conns[0], &buf, UPCIE_IPC_DMA_MAP_FLAG_WRITE,
					      &iova, &held);
		if (err != ranges[i].err) {
			printf("# FAILED: range %zu; err(%d) not %d\n", i, err, ranges[i].err);
			goto out;
		}
		if (!err) {
			upcie_server_region_put(held);
			if (iova != want) {
				printf("# FAILED: range %zu at 0x%" PRIx64 ", not 0x%" PRIx64 "\n",
				       i, iova, want);
				goto out;
			}
		}
	}
	if (upcie_server_region_find(&srv.conns[0], region)->region_state &
	    UPCIE_SERVER_REGION_HELD_MASK) {
		printf("# FAILED: a refused range left the region held\n");
		goto out;
	}
	ret = 0;
out:
	upcie_server_release(&srv, &srv.conns[0]);
	if (sv[1] >= 0) {
		close(sv[1]);
	}
	upcie_server_term(&srv);
	dmamem_heap_term(&heap);
	dmamem_destroy(&dmem);
	munmap(reserve, 5 * GRANULE_NBYTES);
	close(hp.fd);
	return ret;
}

/**
 * A domain that allocates the heap in granules of its own gets HEAP_ALLOC,
 * HEAP_FREE and the release of the client's allocations, and an allocation
 * it reports shorter than asked, or off the alignment asked, is refused
 */
static int
test_the_domain_allocates_the_heap(void)
{
	static struct upcie_server srv;
	static struct dmamem dmem;
	static struct dmamem_heap heap;
	struct granules g = {0};
	struct upcie_server_map *map;
	uint64_t offset = 0, region = 0;
	int sv[2], n, ret = -1;

	if (upcie_server_init(&srv) || dmamem_from_memfd(&dmem, NULL, 4 * GRANULE_NBYTES, 4096) ||
	    dmamem_heap_init(&heap, &dmem, 4096) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) ||
	    upcie_server_adopt(&srv, sv[0])) {
		return -1;
	}
	srv.heap = &heap;
	srv.ndevs = 1;
	srv.conns[0].arranged = 1;
	srv.conns[0].devs = 1;
	srv.domain.arg = &g;
	srv.domain.heap_alloc = granule_alloc;

	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 4096, &offset, &region);
	if (n != -ENOSYS) {
		printf("# FAILED: heap_alloc without heap_free; n(%d)\n", n);
		goto out;
	}
	srv.domain.heap_free = granule_free;
	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 4096, &offset, &region);
	map = upcie_server_region_find(&srv.conns[0], region);
	if ((n < 0) || (g.nallocs != 1) || (offset != 0) || !map ||
	    (map->status.nbytes != GRANULE_NBYTES)) {
		printf("# FAILED: an allocation by the domain; n(%d) nallocs(%u)\n", n, g.nallocs);
		goto out;
	}
	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 4096, &offset, &region);
	if ((n < 0) || (offset != GRANULE_NBYTES)) {
		printf("# FAILED: a second granule; n(%d) offset(0x%" PRIx64 ")\n", n, offset);
		goto out;
	}
	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_FREE, 0, &offset, NULL);
	if ((n < 0) || (g.nfrees != 1) || (g.used != 0x1)) {
		printf("# FAILED: a free by the domain; n(%d) nfrees(%u)\n", n, g.nfrees);
		goto out;
	}
	g.short_by = GRANULE_NBYTES - 1024;
	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 4096, &offset, &region);
	if ((n != -EIO) || (g.used != 0x1)) {
		printf("# FAILED: an allocation shorter than asked; n(%d) used(0x%" PRIx64 ")\n",
		       n, g.used);
		goto out;
	}
	g.short_by = 0;
	g.skew = 512;
	g_heap_align = 4096;
	n = heap_op(&srv, UPCIE_IPC_OP_HEAP_ALLOC, 1024, &offset, &region);
	g_heap_align = 0;
	if ((n != -EIO) || (g.used != 0x1)) {
		printf("# FAILED: an allocation off the alignment asked; n(%d)\n", n);
		goto out;
	}
	upcie_server_release(&srv, &srv.conns[0]);
	if (g.used) {
		printf("# FAILED: release left granules 0x%" PRIx64 "\n", g.used);
		goto out;
	}
	ret = 0;
out:
	upcie_server_release(&srv, &srv.conns[0]);
	close(sv[1]);
	upcie_server_term(&srv);
	dmamem_heap_term(&heap);
	dmamem_destroy(&dmem);
	return ret;
}

/**
 * A refusal at VERSION carries the server's own minor version, and the
 * server's reclaim may run from a callback, under the base's lock
 */
static int
test_refusal_and_reclaim_under_the_lock(void)
{
	static struct upcie_server srv;
	struct upcie_ipc_version cmd = {
		.hdr = {.op = UPCIE_IPC_OP_VERSION, .nbytes = sizeof(cmd)},
		.major = UPCIE_IPC_VERSION_MAJOR,
		.minor = 0,
	};
	uint8_t buf[sizeof(struct upcie_ipc_version) + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_version *reply = (void *)buf;
	int n;

	upcie_server_version_refuse(&cmd, UPCIE_IPC_MSG_NBYTES_MAX, UPCIE_IPC_FDS_MAX, -EACCES,
				    "no", reply);
	if (!UPCIE_IPC_VERSION_MAJOR && (reply->minor != UPCIE_IPC_VERSION_MINOR)) {
		printf("# FAILED: a refusal of minor 0 answers minor %u\n", reply->minor);
		return -1;
	}

	if (upcie_server_init(&srv)) {
		return -1;
	}
	pthread_mutex_lock(&srv.lock);
	n = upcie_server_reclaim(&srv);
	if ((n != 0) || (pthread_mutex_unlock(&srv.lock) != 0)) {
		printf("# FAILED: reclaim under the lock; n(%d), or it released the lock\n", n);
		upcie_server_term(&srv);
		return -1;
	}
	upcie_server_term(&srv);

	return 0;
}

struct local {
	struct upcie_server srv;
	struct upcie_server_conn *owed; ///< The connection local_handle() deferred
	pthread_t thread;
	uint32_t releases;
};

static struct local g_local;

struct local_msg {
	struct upcie_ipc_hdr hdr;
	uint8_t payload[8];
};

static void *
local_answer(void *arg)
{
	struct local *l = arg;

	usleep(20000);
	upcie_server_done(&l->srv, l->owed, 0);

	return NULL;
}

/** Echo a domain command, or answer it from another thread when it says 'D' */
static int
local_handle(void *arg, struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
	     size_t UPCIE_UNUSED(buf_nbytes), int *UPCIE_UNUSED(fds), uint32_t UPCIE_UNUSED(nfds),
	     int *UPCIE_UNUSED(reply_fds), uint32_t *UPCIE_UNUSED(reply_nfds))
{
	struct local *l = arg;

	if ((msg->nbytes > sizeof(*msg)) && (((uint8_t *)msg)[sizeof(*msg)] == 'D')) {
		l->owed = conn;
		return pthread_create(&l->thread, NULL, local_answer, l) ? -EAGAIN : -EINPROGRESS;
	}

	return (int)msg->nbytes;
}

static int
local_release(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn))
{
	((struct local *)arg)->releases += 1;

	return 0;
}

/**
 * A client in the server's own process speaks the protocol on one thread: its
 * requests step the server, an answer from another thread wakes it, and its
 * close releases it
 */
static int
test_a_client_in_the_servers_process(void)
{
	struct local *l = &g_local;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_attach attach;
	struct local_msg msg;
	int heap_fd = -1, aspace_fd = -1, err, ret = -1;

	if (upcie_server_init(&l->srv)) {
		return -1;
	}
	l->srv.ndevs = 1;
	l->srv.domain = (struct upcie_server_domain){
		.name = "local 1", .arg = l, .handle = local_handle, .release = local_release};

	err = upcie_server_connect_local(&l->srv, &conn, 0);
	if (err || strcmp(conn.domain_name, "local 1")) {
		printf("# FAILED: upcie_server_connect_local(); err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
	if (err || (attach.arrangement != UPCIE_IPC_ARRANGEMENT_DELEGATED)) {
		printf("# FAILED: attach in the process; err(%d)\n", err);
		goto close;
	}
	msg = (struct local_msg){.hdr = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(msg)},
			    .payload = "echo"};
	err = upcie_ipc_conn_request(&conn, &msg.hdr, sizeof(msg), NULL, 0, NULL, NULL);
	if (err || (msg.hdr.nbytes != sizeof(msg)) || memcmp(msg.payload, "echo", 4)) {
		printf("# FAILED: a domain command in the process; err(%d)\n", err);
		goto close;
	}
	msg = (struct local_msg){.hdr = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(msg)},
			    .payload = "D"};
	err = upcie_ipc_conn_request(&conn, &msg.hdr, sizeof(msg), NULL, 0, NULL, NULL);
	pthread_join(l->thread, NULL);
	if (err) {
		printf("# FAILED: an answer from another thread; err(%d)\n", err);
		goto close;
	}
	ret = 0;
close:
	upcie_ipc_conn_close(&conn);
	// The process steps the server for the close, as for any client
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (l->srv.conns[i].sock >= 0) {
			upcie_server_step(&l->srv, l->srv.conns[i].sock, POLLHUP);
		}
	}
	if (!ret && (l->releases != 1)) {
		printf("# FAILED: the close released %u clients\n", l->releases);
		ret = -1;
	}
out:
	upcie_server_term(&l->srv);
	return ret;
}

/**
 * A server that does not limit the bytes a client pins answers a client that
 * asks to be mediated with EOPNOTSUPP, and mediates it once it does
 */
static int
test_mediated_needs_a_limit_on_bytes(void)
{
	struct upcie_server srv;
	struct upcie_ipc_conn conn;
	struct upcie_ipc_attach attach;
	int heap_fd = -1, aspace_fd = -1, err, ret = -1;

	if (upcie_server_init(&srv)) {
		return -1;
	}
	srv.ndevs = 1;
	srv.domain = (struct upcie_server_domain){.name = "local 1",
						  .arg = &g_local,
						  .handle = local_handle,
						  .release = local_release};

	for (int limit = 0; limit < 2; ++limit) {
		int want = limit ? 0 : -EOPNOTSUPP;

		srv.pin_max_nbytes = limit ? (1ULL << 20) : 0;
		if (upcie_server_connect_local(&srv, &conn, 0)) {
			printf("# FAILED: upcie_server_connect_local()\n");
			goto out;
		}
		err = upcie_ipc_conn_attach_as(&conn, 0, UPCIE_IPC_ARRANGEMENT_MEDIATED, &attach,
					       &heap_fd, &aspace_fd);
		upcie_ipc_conn_close(&conn);
		for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
			if (srv.conns[i].sock >= 0) {
				upcie_server_step(&srv, srv.conns[i].sock, POLLHUP);
			}
		}
		if (err != want) {
			printf("# FAILED: pin_max_nbytes(%" PRIu64 "); err(%d)\n",
			       srv.pin_max_nbytes, err);
			goto out;
		}
	}
	ret = 0;
out:
	upcie_server_term(&srv);
	return ret;
}

/**
 * A domain checks the device its command names as the base checks its own
 */
static int
test_a_domain_checks_the_device_as_the_base_does(void)
{
	static struct upcie_server srv;
	struct upcie_server_conn conn = {.devs = 0x1};
	struct {
		uint32_t dev_index;
		uint32_t failed;
		int expected;
	} cases[] = {
		{0, 0, 0}, {1, 0, -EPERM}, {2, 0, -ENODEV}, {0, 1, -EIO}, {UINT32_MAX, 0, -ENODEV},
	};

	srv.ndevs = 2;
	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		int err;

		srv.devs[0].status.flags = cases[i].failed ? UPCIE_IPC_DEV_FLAG_FAILED : 0;
		err = upcie_server_dev_check(&srv, &conn, cases[i].dev_index);
		if (err != cases[i].expected) {
			printf("# FAILED: dev_index(%u) failed(%u); err(%d) expected(%d)\n",
			       cases[i].dev_index, cases[i].failed, err, cases[i].expected);
			return -1;
		}
	}

	return 0;
}

/**
 * The server's maps_max bounds a client's regions, from the next client on
 */
static int
test_the_server_sets_the_region_limit(void)
{
	static struct upcie_server srv;
	int sv[2][2], ret = -1;

	if (upcie_server_init(&srv)) {
		return -1;
	}
	srv.maps_max = 2;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv[0]) || upcie_server_adopt(&srv, sv[0][0])) {
		upcie_server_term(&srv);
		return -1;
	}
	srv.maps_max = 3;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv[1]) || upcie_server_adopt(&srv, sv[1][0])) {
		goto out;
	}
	for (int c = 0; c < 2; ++c) {
		uint32_t n = 0;

		while (upcie_server_map_add(&srv.conns[c], UPCIE_IPC_MAP_KIND_HOST,
					    0x1000000ULL * (uint64_t)(c + 1) + n * 4096ULL, 4096)) {
			n += 1;
			if (n > 3) {
				break;
			}
		}
		if (n != (uint32_t)(2 + c)) {
			printf("# FAILED: client %d took %u regions; expected %d\n", c, n, 2 + c);
			goto out;
		}
	}
	ret = 0;
out:
	upcie_server_term(&srv);
	close(sv[0][1]);
	close(sv[1][1]);
	return ret;
}

/**
 * A failed VERSION, and a VERSION after the version is settled, end the
 * connection
 */
static int
test_failed_version_closes(void)
{
	int sock, err;

	sock = conn_raw();
	err = version_raw(sock, 100);
	if ((err != -EINVAL) || !closed_by_server(sock)) {
		printf("# FAILED: VERSION with too small a limit; err(%d)\n", err);
		return -1;
	}
	close(sock);

	// While the major version is 0, a minor version is a version of its own
	for (int other = -1; other <= 1; other += 2) {
		uint16_t their_minor = 0;

		sock = conn_raw();
		err = version_raw_minor(sock, UPCIE_IPC_MSG_NBYTES_MAX,
					(uint16_t)(UPCIE_IPC_VERSION_MINOR + other), &their_minor);
		if (UPCIE_IPC_VERSION_MAJOR) {
			close(sock);
			break;
		}
		if ((err != -EPROTONOSUPPORT) || (their_minor != UPCIE_IPC_VERSION_MINOR) ||
		    !closed_by_server(sock)) {
			printf("# FAILED: VERSION of minor %+d; err(%d) minor(%u)\n", other, err,
			       their_minor);
			return -1;
		}
		close(sock);
	}

	sock = conn_raw();
	err = version_raw(sock, SERVER_MSG_NBYTES_MAX);
	if (err) {
		printf("# FAILED: VERSION; err(%d)\n", err);
		return -1;
	}
	err = version_raw(sock, SERVER_MSG_NBYTES_MAX);
	if ((err != -EPROTO) || !closed_by_server(sock)) {
		printf("# FAILED: a second VERSION; err(%d)\n", err);
		return -1;
	}
	close(sock);

	return 0;
}

/**
 * The device's information into info, and its properties in it; NULL on failure
 */
static const struct upcie_ipc_device_props *
device_props(struct upcie_ipc_conn *conn, struct vfio_device_info *info, size_t nbytes)
{
	const struct upcie_ipc_info_cap_hdr *cap;
	size_t cap_nbytes = 0;
	int err;

	memset(info, 0, nbytes);
	err = upcie_ipc_conn_device_info(conn, 0, info, nbytes);
	if (err || (info->argsz != DEV_INFO_NBYTES) || !(info->flags & VFIO_DEVICE_FLAGS_CAPS)) {
		printf("# FAILED: device info; err(%d) argsz(%u)\n", err, info->argsz);
		return NULL;
	}
	cap = upcie_ipc_info_cap(info, info->argsz, info->cap_offset,
				 UPCIE_IPC_DEVICE_INFO_CAP_PROPS, &cap_nbytes);
	if (!cap || (cap_nbytes != sizeof(struct upcie_ipc_device_props)) ||
	    (cap->version != UPCIE_IPC_DEVICE_PROPS_VERSION)) {
		printf("# FAILED: the properties; errno(%d) nbytes(%zu)\n", cap ? 0 : errno,
		       cap_nbytes);
		return NULL;
	}

	return (const void *)cap;
}

static int
test_device_info_carries_capabilities(void)
{
	const size_t short_nbytes[] = {sizeof(struct vfio_device_info),
				       sizeof(struct vfio_device_info) +
					       sizeof(struct upcie_ipc_device_props)};
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ,
		.address = 0x50000000,
		.size = DEV_MAP_NBYTES,
		.page_size = 4096,
	};
	const struct upcie_ipc_device_props *props;
	const struct upcie_ipc_info_cap_hdr *cap;
	uint64_t buf[4096 / 8];
	struct vfio_device_info *info = (void *)buf;
	struct upcie_ipc_conn conn;
	uint64_t free_before;
	size_t cap_nbytes;
	int err, fd = -1;

	if (conn_open_attached(&conn)) {
		return -1;
	}

	for (size_t i = 0; i < sizeof(short_nbytes) / sizeof(*short_nbytes); ++i) {
		memset(buf, 0xff, sizeof(buf));
		err = upcie_ipc_conn_device_info(&conn, 0, info, short_nbytes[i]);
		if ((err != -ENOSPC) || (info->argsz != DEV_INFO_NBYTES) || info->cap_offset ||
		    (info->num_regions != VFIO_PCI_NUM_REGIONS)) {
			printf("# FAILED: %zu bytes of room gave err(%d) argsz(%u) "
			       "cap_offset(%u)\n",
			       short_nbytes[i], err, info->argsz, info->cap_offset);
			return -1;
		}
	}

	props = device_props(&conn, info, sizeof(buf));
	if (!props) {
		return -1;
	}
	free_before = props->mem_free_nbytes;

	fd = memfd_create("upcie-test-dev-mem", MFD_CLOEXEC);
	if ((fd < 0) || ftruncate(fd, DEV_MAP_NBYTES) || upcie_ipc_conn_dma_map(&conn, &map, fd)) {
		printf("# FAILED: mapping memory to see it in the properties\n");
		return -1;
	}
	close(fd);

	props = device_props(&conn, info, sizeof(buf));
	if (!props || (props->vendor_id != 0x1234) || (props->device_id != 0x11e8) ||
	    (props->class_code != 0x010802) || (props->revision != 2) ||
	    (props->numa_node != -1) || strcmp(props->name, "upcie test device") ||
	    strcmp(props->driver, "upcie-test") ||
	    memchr(props->driver + sizeof("upcie-test"), 'G',
		   sizeof(props->driver) - sizeof("upcie-test")) ||
	    (strnlen(props->firmware, sizeof(props->firmware)) != sizeof(props->firmware) - 1) ||
	    (props->mem_nbytes != DEV_MEM_NBYTES) ||
	    (props->mem_granule_nbytes != DEV_MEM_GRANULE_NBYTES) ||
	    (free_before - props->mem_free_nbytes != DEV_MAP_NBYTES)) {
		printf("# FAILED: the properties\n");
		return -1;
	}

	cap = upcie_ipc_info_cap(info, info->argsz, info->cap_offset,
				 UPCIE_IPC_DEVICE_INFO_CAP_DOMAIN, &cap_nbytes);
	if (!cap || (cap->version != 1) || (cap_nbytes != sizeof(struct dev_cap)) ||
	    (((const struct dev_cap *)cap)->pid != getpid())) {
		printf("# FAILED: the domain's capability; errno(%d)\n", cap ? 0 : errno);
		return -1;
	}

	cap = upcie_ipc_info_cap(info, info->argsz, info->cap_offset, 0x1, &cap_nbytes);
	if (cap || (errno != ENOENT)) {
		printf("# FAILED: a capability the server did not send was found\n");
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	return 0;
}

/**
 * Notices as they arrived, and whether they came in order
 */
struct notices_seen {
	uint32_t count;
	uint32_t out_of_order;
};

/**
 * Ask for count notices, and read nothing for 100 ms so the server fills the
 * socket; then read the notices and the reply into cmd
 *
 * @return 0, or the negative errno of a send or a receive, as when the server
 *         ends the connection
 */
static int
notices_ask(struct upcie_ipc_conn *conn, uint32_t count, uint32_t drop_at,
	    struct notices_seen *seen, struct notices_cmd *cmd)
{
	static uint64_t buf[NOTICE_NBYTES / 8];
	struct upcie_ipc_hdr *msg = (void *)buf;
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0;
	int err;

	memset(cmd, 0, sizeof(*cmd));
	memset(seen, 0, sizeof(*seen));
	cmd->hdr.op = UPCIE_IPC_OP_DOMAIN;
	cmd->hdr.nbytes = sizeof(*cmd);
	cmd->hdr.msg_id = 7;
	cmd->hdr.flags = UPCIE_IPC_HDR_TYPE_COMMAND;
	cmd->what = DOMAIN_NOTICES;
	cmd->drop_at = drop_at;
	cmd->count = count;

	err = upcie_ipc_send(conn->sock, &cmd->hdr, NULL, 0);
	if (err) {
		return err;
	}
	usleep(100 * 1000);

	for (;;) {
		err = upcie_ipc_recv(conn->sock, msg, sizeof(buf), fds, &nfds, 0);
		if (err) {
			return err;
		}
		if (!(msg->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
			break;
		}
		if ((msg->nbytes != NOTICE_NBYTES) || (buf[sizeof(*msg) / 8] != seen->count)) {
			seen->out_of_order += 1;
		}
		seen->count += 1;
	}
	if ((msg->msg_id != 7) || msg->error || (msg->nbytes != sizeof(*cmd))) {
		return -EPROTO;
	}
	memcpy(cmd, msg, sizeof(*cmd));

	return 0;
}

static int
test_notices_wait_in_the_outbox(void)
{
	const uint32_t count = SERVER_OUTBOX_MSGS / 2 + 32;
	struct notices_seen seen;
	struct notices_cmd cmd;
	struct upcie_ipc_conn conn;
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	err = notices_ask(&conn, count, 0, &seen, &cmd);
	if (err || (cmd.sent != count) || cmd.dropped || (seen.count != count) ||
	    seen.out_of_order) {
		printf("# FAILED: err(%d) sent(%u) dropped(%u) seen(%u) out_of_order(%u)\n", err,
		       cmd.sent, cmd.dropped, seen.count, seen.out_of_order);
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	return 0;
}

static int
test_droppable_notices_are_dropped(void)
{
	const uint32_t count = SERVER_OUTBOX_MSGS;
	struct notices_seen seen;
	struct notices_cmd cmd;
	struct upcie_ipc_conn conn;
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	err = notices_ask(&conn, count, 8, &seen, &cmd);
	if (err || !cmd.dropped || (cmd.sent + cmd.dropped != count) || (seen.count != cmd.sent) ||
	    seen.out_of_order) {
		printf("# FAILED: err(%d) sent(%u) dropped(%u) seen(%u) out_of_order(%u)\n", err,
		       cmd.sent, cmd.dropped, seen.count, seen.out_of_order);
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	return 0;
}

static int
test_a_full_outbox_ends_the_connection(void)
{
	const uint32_t count = SERVER_OUTBOX_MSGS * 4;
	struct upcie_ipc_conn conn, other;
	struct notices_seen seen;
	struct notices_cmd cmd;
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	err = notices_ask(&conn, count, 0, &seen, &cmd);
	upcie_ipc_conn_close(&conn);
	if (!err || (seen.count >= count) || seen.out_of_order) {
		printf("# FAILED: err(%d) seen(%u) out_of_order(%u)\n", err, seen.count,
		       seen.out_of_order);
		return -1;
	}
	if (conn_open(&other)) {
		printf("# FAILED: the server stopped serving others\n");
		return -1;
	}

	upcie_ipc_conn_close(&other);
	return 0;
}

static int
test_a_held_connection_is_not_read(void)
{
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	uint64_t reply[64];
	struct upcie_ipc_hdr *msg = (void *)cmd;
	struct upcie_ipc_conn held, other;
	struct pollfd pfd;
	uint32_t nfds = 0;
	int err, fds[UPCIE_IPC_FDS_MAX];

	if (conn_open(&held) || conn_open(&other)) {
		return -1;
	}
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_HOLD;
	err = upcie_ipc_conn_request(&held, msg, sizeof(cmd), NULL, 0, NULL, NULL);
	if (err) {
		printf("# FAILED: hold; err(%d)\n", err);
		return -1;
	}

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	msg->msg_id = 77;
	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND;
	msg->nfds = 0;
	cmd[sizeof(*msg)] = 'e';
	err = upcie_ipc_send(held.sock, msg, NULL, 0);
	pfd = (struct pollfd){.fd = held.sock, .events = POLLIN};
	if (err || (poll(&pfd, 1, 200) != 0)) {
		printf("# FAILED: a held connection was answered; err(%d)\n", err);
		return -1;
	}

	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_UNHOLD;
	err = upcie_ipc_conn_request(&other, msg, sizeof(cmd), NULL, 0, NULL, NULL);
	if (err) {
		printf("# FAILED: unhold; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_recv(held.sock, (void *)reply, sizeof(reply), fds, &nfds, 0);
	if (err || (((struct upcie_ipc_hdr *)reply)->msg_id != 77)) {
		printf("# FAILED: no answer once let go; err(%d)\n", err);
		return -1;
	}

	upcie_ipc_conn_close(&held);
	upcie_ipc_conn_close(&other);
	return 0;
}

/**
 * Messages numbered from 0 go to an outbox over a socketpair until the socket
 * is full; then, with room in the socket for one, the next must queue behind
 * them rather than go first
 */
static int
test_outbox_keeps_the_order(void)
{
	static struct upcie_server srv;
	struct upcie_server_conn conn = {0};
	uint64_t buf[NOTICE_NBYTES / 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int fds[UPCIE_IPC_FDS_MAX], sv[2];
	uint32_t nfds = 0, sent = 0, next = 0;
	int err, rc = 0;

	if (upcie_server_init(&srv) ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv)) {
		return -1;
	}
	conn.sock = sv[0];
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = NOTICE_NBYTES;

	while (!conn.out_head) {
		buf[sizeof(*msg) / 8] = sent++;
		err = upcie_server_out_send(&srv, &conn, msg, NULL, 0);
		if (err) {
			printf("# FAILED: filling the socket; err(%d)\n", err);
			return -1;
		}
	}
	err = upcie_ipc_recv(sv[1], msg, sizeof(buf), fds, &nfds, MSG_DONTWAIT);
	if (err || (buf[sizeof(*msg) / 8] != next++)) {
		printf("# FAILED: the first message; err(%d)\n", err);
		return -1;
	}
	msg->nbytes = NOTICE_NBYTES;
	buf[sizeof(*msg) / 8] = sent++;
	err = upcie_server_out_send(&srv, &conn, msg, NULL, 0);
	if (err || (conn.nout != 2)) {
		printf("# FAILED: with room in the socket; err(%d) nout(%u)\n", err, conn.nout);
		return -1;
	}

	while (next < sent) {
		err = upcie_server_out_flush(&conn);
		if (!err) {
			err = upcie_ipc_recv(sv[1], msg, sizeof(buf), fds, &nfds, MSG_DONTWAIT);
		}
		if (err || (buf[sizeof(*msg) / 8] != next)) {
			printf("# FAILED: message %u; err(%d) got(%" PRIu64 ")\n", next, err,
			       buf[sizeof(*msg) / 8]);
			rc = -1;
			break;
		}
		next += 1;
	}

	upcie_server_out_free(&conn);
	close(sv[0]);
	close(sv[1]);
	upcie_server_term(&srv);
	return rc;
}

/**
 * Fill the socket of conn with numbered messages
 *
 * @return How many the socket took, or -1
 */
static int
outbox_fill(struct upcie_server_conn *conn, uint64_t *buf)
{
	struct upcie_ipc_hdr *msg = (void *)buf;
	int sent = 0;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = NOTICE_NBYTES;
	for (;;) {
		buf[sizeof(*msg) / 8] = sent;
		if (upcie_ipc_send(conn->sock, msg, NULL, MSG_DONTWAIT)) {
			break;
		}
		sent += 1;
	}

	return (errno == EAGAIN) && sent ? sent : -1;
}

/**
 * With the socket full, a message queues while the outbox holds fewer than
 * drop_at, and one that would take the outbox past outbox_max_nbytes fails
 * with -ENOBUFS
 */
static int
test_outbox_limits(void)
{
	static struct upcie_server srv;
	struct upcie_server_conn conn = {0};
	uint64_t buf[NOTICE_NBYTES / 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int sv[2], err, rc = -1;

	if (upcie_server_init(&srv) ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv)) {
		return -1;
	}
	srv.outbox_max_nbytes = 6 * NOTICE_NBYTES;
	conn.sock = sv[0];
	if (outbox_fill(&conn, buf) < 0) {
		printf("# FAILED: filling the socket\n");
		goto out;
	}

	for (int i = 0; i < 4; ++i) {
		err = upcie_server_out_send(&srv, &conn, msg, NULL, 4);
		if (err) {
			printf("# FAILED: droppable %d below drop_at; err(%d)\n", i, err);
			goto out;
		}
	}
	err = upcie_server_out_send(&srv, &conn, msg, NULL, 4);
	if ((err != -EAGAIN) || (conn.nout != 4)) {
		printf("# FAILED: droppable at drop_at; err(%d) nout(%u)\n", err, conn.nout);
		goto out;
	}
	for (int i = 0; i < 2; ++i) {
		err = upcie_server_out_send(&srv, &conn, msg, NULL, 0);
		if (err) {
			printf("# FAILED: within outbox_max_nbytes; err(%d)\n", err);
			goto out;
		}
	}
	err = upcie_server_out_send(&srv, &conn, msg, NULL, 0);
	if ((err != -ENOBUFS) || (conn.nout != 6) || (conn.out_nbytes != 6 * NOTICE_NBYTES)) {
		printf("# FAILED: past outbox_max_nbytes; err(%d) nout(%u) out_nbytes(%" PRIu64
		       ")\n",
		       err, conn.nout, conn.out_nbytes);
		goto out;
	}
	upcie_server_out_pop(&conn);
	if (conn.out_nbytes != 5 * NOTICE_NBYTES) {
		printf("# FAILED: out_nbytes(%" PRIu64 ") after a pop\n", conn.out_nbytes);
		goto out;
	}
	rc = 0;

out:
	upcie_server_out_free(&conn);
	close(sv[0]);
	close(sv[1]);
	upcie_server_term(&srv);
	return rc;
}

static int g_drained;

static void
count_drained(void *UPCIE_UNUSED(arg), struct upcie_server_conn *UPCIE_UNUSED(conn))
{
	g_drained += 1;
}

/**
 * A connection the server holds gets its outbox sent on POLLOUT, and the
 * domain hears once, when the last message has gone
 */
static int
test_drained_is_called_once_empty(void)
{
	static struct upcie_server srv;
	uint64_t buf[NOTICE_NBYTES / 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct upcie_server_conn *conn = NULL;
	int fds[UPCIE_IPC_FDS_MAX], sv[2];
	uint32_t nfds = 0, nmsgs = 0;
	uint64_t nbytes = 0;
	int err, steps = 0, rc = -1;

	if (upcie_server_init(&srv) ||
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv)) {
		return -1;
	}
	srv.domain.drained = count_drained;
	g_drained = 0;
	if (upcie_server_adopt(&srv, sv[0])) {
		printf("# FAILED: adopt\n");
		return -1;
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (srv.conns[i].sock == sv[0]) {
			conn = &srv.conns[i];
		}
	}
	if (!conn) {
		goto out;
	}
	// As the VERSION handshake would agree
	conn->msg_nbytes_max = NOTICE_NBYTES;
	if (outbox_fill(conn, buf) < 0) {
		printf("# FAILED: filling the socket\n");
		goto out;
	}
	for (int i = 0; i < 3; ++i) {
		msg->nbytes = NOTICE_NBYTES;
		err = upcie_server_notice(&srv, conn, msg, 0);
		if (err) {
			printf("# FAILED: notice; err(%d)\n", err);
			goto out;
		}
	}
	if (upcie_server_outbox(&srv, conn, &nmsgs, &nbytes) || (nmsgs != 3) ||
	    (nbytes != 3 * NOTICE_NBYTES)) {
		printf("# FAILED: outbox nmsgs(%u) nbytes(%" PRIu64 ")\n", nmsgs, nbytes);
		goto out;
	}

	while (!upcie_ipc_recv(sv[1], msg, sizeof(buf), fds, &nfds, MSG_DONTWAIT)) {
		if (conn->out_head) {
			if (upcie_server_step(&srv, sv[0], POLLOUT)) {
				printf("# FAILED: step\n");
				goto out;
			}
			steps += 1;
			if (conn->out_head && g_drained) {
				printf("# FAILED: drained while %u wait\n", conn->nout);
				goto out;
			}
		}
	}
	if (!steps || conn->out_head || (g_drained != 1)) {
		printf("# FAILED: steps(%d) nout(%u) drained(%d)\n", steps, conn->nout, g_drained);
		goto out;
	}
	rc = 0;

out:
	close(sv[1]);
	upcie_server_term(&srv);
	return rc;
}

static int
post_what(struct upcie_ipc_conn *conn, char what)
{
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = (uint8_t)what;

	return upcie_ipc_conn_post(conn, msg, NULL, 0);
}

/**
 * A failed upcie_server_connect_local() leaves conn->sock at -1, as upcie_ipc_conn_open() does,
 * and not at the number of the socket it closed
 */
static int
test_a_failed_local_connection_leaves_no_socket(void)
{
	static struct upcie_server srv;
	struct upcie_ipc_conn conn;
	int err, ret = -1;

	if (upcie_server_init(&srv)) {
		return -1;
	}
	// Below the base size a client needs, so the client refuses the version
	srv.msg_nbytes_max = 64;
	err = upcie_server_connect_local(&srv, &conn, 0);
	if (!err || (conn.sock != -1)) {
		printf("# FAILED: err(%d) conn.sock(%d)\n", err, conn.sock);
		goto out;
	}
	ret = 0;
out:
	upcie_server_term(&srv);
	return ret;
}

/**
 * Posted commands reach the domain in order and get no reply; a stray reply
 * would fail the request that follows them with -EPROTO
 */
static int
test_posts_are_handled_in_order(void)
{
	const uint32_t count = 200;
	struct upcie_ipc_conn conn;
	struct post_cmd cmd = {0};
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	for (uint32_t i = 0; i < count; ++i) {
		cmd.hdr.op = UPCIE_IPC_OP_DOMAIN;
		cmd.hdr.nbytes = sizeof(cmd);
		cmd.what = DOMAIN_POST_LOG;
		cmd.value = i;
		err = upcie_ipc_conn_post(&conn, &cmd.hdr, NULL, 0);
		if (err) {
			printf("# FAILED: post %u; err(%d)\n", i, err);
			return -1;
		}
	}
	memset(&cmd, 0, sizeof(cmd));
	cmd.hdr.op = UPCIE_IPC_OP_DOMAIN;
	cmd.hdr.nbytes = sizeof(cmd);
	cmd.what = DOMAIN_POST_READ;
	err = upcie_ipc_conn_request(&conn, &cmd.hdr, sizeof(cmd), NULL, 0, NULL, NULL);
	if (err || (cmd.count != count) || cmd.out_of_order) {
		printf("# FAILED: err(%d) count(%u) out_of_order(%u)\n", err, cmd.count,
		       cmd.out_of_order);
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	return 0;
}

/**
 * A posted command that fails ends its connection, and no other; so does a
 * posted command of the base's
 */
static int
test_a_failed_post_ends_the_connection(void)
{
	struct upcie_ipc_conn conn, other;
	struct upcie_ipc_hdr msg = {0};
	int err;

	if (conn_open(&conn) || conn_open(&other)) {
		return -1;
	}
	err = post_what(&conn, DOMAIN_FAIL);
	if (err) {
		printf("# FAILED: post; err(%d)\n", err);
		return -1;
	}
	err = domain_send(&conn, DOMAIN_POST_READ);
	if (!err) {
		printf("# FAILED: the connection outlived a failed post\n");
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	if (conn_open(&conn)) {
		return -1;
	}
	msg.op = UPCIE_IPC_OP_STATUS;
	msg.nbytes = sizeof(msg);
	err = upcie_ipc_conn_post(&conn, &msg, NULL, 0);
	if (err != -EINVAL) {
		printf("# FAILED: post of a base op; err(%d)\n", err);
		return -1;
	}
	msg.flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY;
	err = upcie_ipc_send(conn.sock, &msg, NULL, 0);
	if (err || !domain_send(&conn, DOMAIN_POST_READ)) {
		printf("# FAILED: the connection outlived a posted base op; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	err = domain_send(&other, DOMAIN_POST_READ);
	if (err) {
		printf("# FAILED: the other connection; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&other);
	return 0;
}

/**
 * A posted command the domain defers holds the connection until the domain's
 * thread answers it, and that answer sends nothing
 */
static int
test_a_deferred_post_sends_nothing(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a, b;
	int deferred, err;

	if (conn_open(&a) || conn_open(&b)) {
		return -1;
	}
	status = conn_status(&b, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	deferred = status_counts(status)->deferred;

	err = post_what(&a, DOMAIN_DEFER);
	if (err || !conn_status_deferred(&b, buf, sizeof(buf), deferred + 1)) {
		printf("# FAILED: deferring the post; err(%d)\n", err);
		return -1;
	}
	err = domain_send(&b, DOMAIN_GO);
	if (err) {
		printf("# FAILED: go; err(%d)\n", err);
		return -1;
	}
	err = domain_send(&a, DOMAIN_POST_READ);
	if (err) {
		printf("# FAILED: the request after a deferred post; err(%d)\n", err);
		return -1;
	}

	upcie_ipc_conn_close(&a);
	upcie_ipc_conn_close(&b);
	return 0;
}

static void
notices_tally(void *arg, const struct upcie_ipc_hdr *msg)
{
	uint32_t *n = arg;

	*n += (msg->nbytes == NOTICE_NBYTES);
}

/**
 * Each post makes the domain send two notices. The server stops reading
 * once its outbox for the client is full, and the client's socket then fills
 * with posts; the client goes on only by reading notices while it waits to
 * send
 */
/**
 * A connection that asks to be an observer is one, as a status query that must
 * not become a client, and sends only what an observer may, the domain's
 * subscription included
 */
static int
test_an_observer_by_its_own_asking(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_attach attach;
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn obs;
	int err, heap_fd, aspace_fd, found = 0;

	err = upcie_ipc_conn_open_as(&obs, g_path, UPCIE_IPC_VERSION_FLAG_OBSERVER);
	if (err || !(obs.flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) {
		printf("# FAILED: open as an observer; err(%d) flags(0x%x)\n", err, obs.flags);
		return -1;
	}
	err = upcie_ipc_conn_attach(&obs, 0, &attach, &heap_fd, &aspace_fd);
	if (err != -EPERM) {
		printf("# FAILED: the observer attached; err(%d)\n", err);
		return -1;
	}
	if ((domain_send(&obs, DOMAIN_FAIL) != -EPERM) || domain_send(&obs, DOMAIN_SUBSCRIBE)) {
		printf("# FAILED: the domain's commands of an observer\n");
		return -1;
	}
	status = conn_status(&obs, buf, sizeof(buf));
	for (uint16_t i = 0; status && (i < status->nclients); ++i) {
		struct upcie_ipc_status_client *c =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, i);

		found += (c->flags & UPCIE_IPC_CLIENT_FLAG_OBSERVER) ? 1 : 0;
	}
	if (found != 1) {
		printf("# FAILED: the status lists %d observers\n", found);
		return -1;
	}
	upcie_ipc_conn_close(&obs);

	return 0;
}

/**
 * Notices that wait on the socket come before the end of the connection, so
 * the client takes them before it learns that the server ended it
 */
static int
test_the_end_waits_behind_notices(void)
{
	static uint64_t buf[4096 / 8];
	struct notices_cmd *cmd = (void *)buf;
	struct upcie_ipc_conn conn;
	uint32_t seen = 0;
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	conn.notice = notices_tally;
	conn.notice_arg = &seen;
	err = upcie_ipc_conn_alive(&conn);
	if (err) {
		printf("# FAILED: alive while open; err(%d)\n", err);
		return -1;
	}
	memset(buf, 0, sizeof(buf));
	cmd->hdr.op = UPCIE_IPC_OP_DOMAIN;
	cmd->hdr.nbytes = sizeof(*cmd);
	cmd->what = DOMAIN_NOTICES;
	cmd->count = 3;
	if (upcie_ipc_conn_post(&conn, &cmd->hdr, NULL, 0) || post_what(&conn, DOMAIN_FAIL)) {
		printf("# FAILED: post\n");
		return -1;
	}
	for (int i = 0; (i < 1000) && !err; ++i) {
		err = upcie_ipc_conn_alive(&conn);
		if (!err) {
			usleep(1000);
		}
	}
	if ((err != -ENOTCONN) || (seen != 3)) {
		printf("# FAILED: the end of the connection; err(%d) seen(%u)\n", err, seen);
		return -1;
	}
	upcie_ipc_conn_close(&conn);

	return 0;
}

static int
test_posting_reads_notices_meanwhile(void)
{
	const uint32_t count = 300;
	static uint64_t buf[4096 / 8];
	struct notices_cmd *cmd = (void *)buf;
	struct upcie_ipc_conn conn;
	uint32_t seen = 0;
	int err;

	if (conn_open(&conn)) {
		return -1;
	}
	conn.notice = notices_tally;
	conn.notice_arg = &seen;
	for (uint32_t i = 0; i < count; ++i) {
		memset(buf, 0, sizeof(buf));
		cmd->hdr.op = UPCIE_IPC_OP_DOMAIN;
		cmd->hdr.nbytes = sizeof(buf);
		cmd->what = DOMAIN_NOTICES;
		cmd->count = 2;
		err = upcie_ipc_conn_post(&conn, &cmd->hdr, NULL, 0);
		if (err) {
			printf("# FAILED: post %u; err(%d)\n", i, err);
			return -1;
		}
	}
	err = domain_send(&conn, DOMAIN_POST_READ);
	if (err || (seen != 2 * count)) {
		printf("# FAILED: err(%d) seen(%u) of %u\n", err, seen, 2 * count);
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	return 0;
}

static uid_t g_closed_owner; ///< The owner recorded_close() was given

static void
recorded_close(void *UPCIE_UNUSED(arg), int fd, uid_t owner)
{
	g_closed_owner = owner;
	close(fd);
}

/**
 * Receive a socket of a child that set its uid to `uid` before it created
 * the socket, so SO_PEERCRED reports that uid
 */
static int
foreign_socket(uid_t uid)
{
	char data = 0, cbuf[CMSG_SPACE(sizeof(int))] = {0};
	struct iovec iov = {.iov_base = &data, .iov_len = 1};
	struct msghdr msg = {.msg_iov = &iov,
			     .msg_iovlen = 1,
			     .msg_control = cbuf,
			     .msg_controllen = sizeof(cbuf)};
	struct cmsghdr *cmsg;
	int ctl[2], sock = -1, status;
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, ctl)) {
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		return -1;
	}
	if (!pid) {
		int sv[2];

		close(ctl[0]);
		if (setgid(uid) || setuid(uid) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) {
			_exit(1);
		}
		cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg), &sv[0], sizeof(int));
		_exit(sendmsg(ctl[1], &msg, 0) == 1 ? 0 : 1);
	}
	close(ctl[1]);
	if (recvmsg(ctl[0], &msg, 0) == 1) {
		cmsg = CMSG_FIRSTHDR(&msg);
		if (cmsg && (cmsg->cmsg_type == SCM_RIGHTS)) {
			memcpy(&sock, CMSG_DATA(cmsg), sizeof(int));
		}
	}
	close(ctl[0]);
	if ((waitpid(pid, &status, 0) != pid) || !WIFEXITED(status) || WEXITSTATUS(status)) {
		if (sock >= 0) {
			close(sock);
		}
		return -1;
	}

	return sock;
}

/**
 * A client that has not attached gets EPERM for DEVICE_RESET of a device that has not failed, and
 * the device is not reset
 */
static int
test_reset_needs_an_attachment(void)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_status *status;
	struct upcie_ipc_conn a;
	int err, resets;

	if (conn_open(&a)) {
		return -1;
	}
	status = conn_status(&a, buf, sizeof(buf));
	if (!status) {
		return -1;
	}
	resets = status_counts(status)->resets;

	err = upcie_ipc_conn_device_reset(&a, 0);
	status = conn_status(&a, buf, sizeof(buf));
	if ((err != -EPERM) || !status || (status_counts(status)->resets != resets)) {
		printf("# FAILED: reset without an attachment; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_close(&a);

	return 0;
}

/**
 * Without an admit callback, the server refuses a peer of another uid, as
 * the kernel reports it, and hands its socket to fd_close as that uid's
 */
static int
test_another_user_is_refused_by_default(void)
{
	static struct upcie_server srv;
	const uid_t nobody = 65534;
	int sock, err, ret = -1;

	if (geteuid()) {
		printf("# SKIP: needs root to create a peer of another uid\n");
		return 0;
	}
	if (upcie_server_init(&srv)) {
		return -1;
	}
	srv.fd_close = recorded_close;
	g_closed_owner = 0;
	sock = foreign_socket(nobody);
	if (sock < 0) {
		goto out;
	}
	err = upcie_server_adopt(&srv, sock);
	if ((err != -EPERM) || (g_closed_owner != nobody) || (srv.conns[0].sock >= 0)) {
		printf("# FAILED: adopt(%d) owner(%u)\n", err, (unsigned)g_closed_owner);
		goto out;
	}
	sock = foreign_socket(geteuid());
	if ((sock < 0) || upcie_server_adopt(&srv, sock)) {
		printf("# FAILED: the server's own uid was refused\n");
		goto out;
	}
	ret = 0;
out:
	upcie_server_term(&srv);
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"version_names_the_domain", test_version_names_the_domain},
		{"attach_passes_heap_and_aspace", test_attach_passes_heap_and_aspace},
		{"heap_memory_belongs_to_its_client", test_heap_memory_belongs_to_its_client},
		{"region_needs_attach", test_region_needs_attach},
		{"a_region_range_is_exported", test_a_region_range_is_exported},
		{"an_export_is_checked", test_an_export_is_checked},
		{"device_info_carries_capabilities", test_device_info_carries_capabilities},
		{"notices_wait_in_the_outbox", test_notices_wait_in_the_outbox},
		{"droppable_notices_are_dropped", test_droppable_notices_are_dropped},
		{"a_full_outbox_ends_the_connection", test_a_full_outbox_ends_the_connection},
		{"a_held_connection_is_not_read", test_a_held_connection_is_not_read},
		{"outbox_keeps_the_order", test_outbox_keeps_the_order},
		{"outbox_limits", test_outbox_limits},
		{"drained_is_called_once_empty", test_drained_is_called_once_empty},
		{"a_failed_local_connection_leaves_no_socket",
		 test_a_failed_local_connection_leaves_no_socket},
		{"posts_are_handled_in_order", test_posts_are_handled_in_order},
		{"a_failed_post_ends_the_connection", test_a_failed_post_ends_the_connection},
		{"a_deferred_post_sends_nothing", test_a_deferred_post_sends_nothing},
		{"posting_reads_notices_meanwhile", test_posting_reads_notices_meanwhile},
		{"an_observer_by_its_own_asking", test_an_observer_by_its_own_asking},
		{"the_end_waits_behind_notices", test_the_end_waits_behind_notices},
		{"reset_needs_an_attachment", test_reset_needs_an_attachment},
		{"reset_waits_for_the_only_user", test_reset_waits_for_the_only_user},
		{"dma_maps_go_with_their_client", test_dma_maps_go_with_their_client},
		{"reported_mappings_are_removed_by_report",
		 test_reported_mappings_are_removed_by_report},
		{"a_failed_device_is_detached", test_a_failed_device_is_detached},
		{"a_mapping_holds_the_index_of_its_device",
		 test_a_mapping_holds_the_index_of_its_device},
		{"a_stale_report_unmaps_no_later_mapping",
		 test_a_stale_report_unmaps_no_later_mapping},
		{"dma_map_reads_what_its_policy_needs", test_dma_map_reads_what_its_policy_needs},
		{"observer_reads_only", test_observer_reads_only},
		{"another_user_is_refused_by_default", test_another_user_is_refused_by_default},
		{"a_failure_says_why", test_a_failure_says_why},
		{"deferred_answer_does_not_stall_others",
		 test_deferred_answer_does_not_stall_others},
		{"deferred_release_holds_the_client", test_deferred_release_holds_the_client},
		{"answer_from_a_callback_is_refused", test_answer_from_a_callback_is_refused},
		{"heap_alignment_must_be_a_power_of_two",
		 test_heap_alignment_must_be_a_power_of_two},
		{"reported_mappings_go_with_their_client",
		 test_reported_mappings_go_with_their_client},
		{"send_refuses_an_oversized_reply", test_send_refuses_an_oversized_reply},
		{"failed_version_closes", test_failed_version_closes},
		{"the_server_sets_the_region_limit", test_the_server_sets_the_region_limit},
		{"a_client_in_the_servers_process", test_a_client_in_the_servers_process},
		{"mediated_needs_a_limit_on_bytes", test_mediated_needs_a_limit_on_bytes},
		{"refusal_and_reclaim_under_the_lock", test_refusal_and_reclaim_under_the_lock},
		{"the_domain_allocates_the_heap", test_the_domain_allocates_the_heap},
		{"a_heap_without_an_iommu_translates_per_granule",
		 test_a_heap_without_an_iommu_translates_per_granule},
		{"a_domain_checks_the_device_as_the_base_does",
		 test_a_domain_checks_the_device_as_the_base_does},
		{"a_hostmem_heap_keeps_its_descriptor", test_a_hostmem_heap_keeps_its_descriptor},
		{"short_commands_are_refused", test_short_commands_are_refused},
		{"malformed_commands_end_the_connection",
		 test_malformed_commands_end_the_connection},
		{"status_says_when_maps_are_cut", test_status_says_when_maps_are_cut},
	};
	char dir[] = "/tmp/upcie-test-server-XXXXXX";
	uint8_t cmd[sizeof(struct upcie_ipc_hdr) + 1] = {0};
	struct upcie_ipc_hdr *msg = (void *)cmd;
	struct upcie_ipc_conn conn = {.sock = -1};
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

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(cmd);
	cmd[sizeof(*msg)] = DOMAIN_QUIT;
	if (conn_open(&conn) ||
	    upcie_ipc_conn_request(&conn, msg, sizeof(cmd), NULL, 0, NULL, NULL)) {
		kill(pid, SIGTERM);
	}
	upcie_ipc_conn_close(&conn);
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("# FAILED: the server exited with status(0x%x)\n", status);
		nfailed += 1;
	}
	rmdir(dir);

	return nfailed ? 1 : 0;
}
