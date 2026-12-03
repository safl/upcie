// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The server's end of the protocol of upcie_ipc.h
 *
 * Helpers for answering clients: who is connected, the reply to
 * UPCIE_IPC_OP_VERSION, replies and failures, and notices. On them, the
 * server base, struct upcie_server, answers the protocol's operations for a
 * server, keeps what each client holds and releases it when the client goes,
 * and hands the rest to the server's domain.
 *
 * @file upcie_server.h
 * @version 0.13.0
 */

#ifndef __UPCIE_SERVER_H
#define __UPCIE_SERVER_H

/**
 * Who is on the other end of a connection
 *
 * SO_PEERCRED is vouched for by the kernel, so the peer cannot claim a uid it
 * does not have. What to admit is the server's policy.
 *
 * @param sock A connected unix socket
 * @param cred Pre-allocated credentials to fill
 *
 * @return 0 on success, negative errno on error
 */
static inline int
upcie_server_peer_cred(int sock, struct ucred *cred)
{
	socklen_t nbytes = sizeof(*cred);

	if ((sock < 0) || !cred) {
		return -EINVAL;
	}

	if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, cred, &nbytes)) {
		return -errno;
	}

	return 0;
}

/**
 * Start the reply to a command
 *
 * @param reply The reply's header; zeroed, then given the command's op,
 *              msg_id and dev_index, UPCIE_IPC_HDR_TYPE_REPLY, and nbytes
 * @param cmd The command's header; it may be reply
 * @param nbytes Length of the reply, this header included
 */
static inline void
upcie_server_reply_init(struct upcie_ipc_hdr *reply, const struct upcie_ipc_hdr *cmd,
			uint32_t nbytes)
{
	uint16_t op = cmd->op, msg_id = cmd->msg_id;
	uint32_t dev_index = cmd->dev_index;

	memset(reply, 0, sizeof(*reply));
	reply->op = op;
	reply->msg_id = msg_id;
	reply->dev_index = dev_index;
	reply->flags = UPCIE_IPC_HDR_TYPE_REPLY;
	reply->nbytes = nbytes;
}

/**
 * Make the reply to a command a report of its failure
 *
 * @param reply The reply's header, from upcie_server_reply_init() or the
 *              command itself; it is cut to the header alone
 * @param cmd The command's header; it may be reply
 * @param err The failure, as a negative errno
 */
static inline void
upcie_server_reply_error(struct upcie_ipc_hdr *reply, const struct upcie_ipc_hdr *cmd, int err)
{
	upcie_server_reply_init(reply, cmd, sizeof(*reply));
	reply->flags |= UPCIE_IPC_HDR_FLAG_ERROR;
	reply->error = (err < 0) ? (uint32_t)-err : (uint32_t)err;
}

/**
 * Fill the reply to UPCIE_IPC_OP_VERSION
 *
 * The reply carries the server's own version and limits. On success both ends
 * then use the smaller of each limit, which are returned in agreed_nbytes and
 * agreed_fds.
 *
 * @param cmd The command
 * @param msg_nbytes_max The longest message the server accepts
 * @param fds_max The most descriptors the server accepts in a message
 * @param pgsizes The IOMMU page sizes, a bit per size, 0 without one
 * @param domain_name The domain's name and version, as in "xnvme-homi 1"
 * @param flags UPCIE_IPC_VERSION_FLAG_*
 * @param reply The reply to fill; it may be cmd
 * @param agreed_nbytes Set to the longest message either end may send from
 *                      now on, UPCIE_IPC_MSG_NBYTES_BASE when refused
 * @param agreed_fds Set to the most descriptors either end may send from now
 *                   on, UPCIE_IPC_FDS_BASE when refused
 *
 * @return 0 when the client may continue, or the negative errno the reply
 *         reports; close the connection after sending a failed reply
 */
static inline int
upcie_server_version_reply(const struct upcie_ipc_version *cmd, uint32_t msg_nbytes_max,
			   uint32_t fds_max, uint64_t pgsizes, const char *domain_name,
			   uint32_t flags, struct upcie_ipc_version *reply,
			   uint32_t *agreed_nbytes, uint32_t *agreed_fds)
{
	uint16_t major = cmd->major, minor = cmd->minor;
	uint32_t their_nbytes = cmd->msg_nbytes_max, their_fds = cmd->fds_max;
	int err = 0;

	*agreed_nbytes = UPCIE_IPC_MSG_NBYTES_BASE;
	*agreed_fds = UPCIE_IPC_FDS_BASE;

	if (major != UPCIE_IPC_VERSION_MAJOR) {
		err = -EPROTONOSUPPORT;
	} else if ((their_nbytes < UPCIE_IPC_MSG_NBYTES_BASE) ||
		   (msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_BASE) ||
		   (their_fds < UPCIE_IPC_FDS_BASE) || (fds_max < UPCIE_IPC_FDS_BASE)) {
		err = -EINVAL;
	}

	upcie_server_reply_init(&reply->hdr, &cmd->hdr, sizeof(*reply));
	memset((uint8_t *)reply + sizeof(reply->hdr), 0, sizeof(*reply) - sizeof(reply->hdr));
	reply->major = UPCIE_IPC_VERSION_MAJOR;
	reply->minor = (minor > UPCIE_IPC_VERSION_MINOR) ? UPCIE_IPC_VERSION_MINOR : minor;
	reply->msg_nbytes_max = msg_nbytes_max;
	reply->fds_max = fds_max;
	if (err) {
		reply->hdr.flags |= UPCIE_IPC_HDR_FLAG_ERROR;
		reply->hdr.error = -err;
		return err;
	}

	reply->flags = flags;
	reply->pgsizes = pgsizes;
	snprintf(reply->domain_name, sizeof(reply->domain_name), "%s", domain_name);
	*agreed_nbytes = (their_nbytes < msg_nbytes_max) ? their_nbytes : msg_nbytes_max;
	*agreed_fds = (their_fds < fds_max) ? their_fds : fds_max;

	return 0;
}

/**
 * Send a notice: a command of the server's that wants no reply
 *
 * It does not wait, so a client that stops reading does not stall the server.
 *
 * @param sock The client's connection
 * @param msg The message; its op, msg_id and nbytes are kept, and its flags
 *            become UPCIE_IPC_HDR_TYPE_COMMAND with UPCIE_IPC_HDR_FLAG_NO_REPLY
 *
 * @return As upcie_ipc_send() with MSG_DONTWAIT
 */
static inline int
upcie_server_notify(int sock, struct upcie_ipc_hdr *msg)
{
	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY;
	msg->error = 0;
	msg->nfds = 0;

	return upcie_ipc_send(sock, msg, NULL, MSG_DONTWAIT);
}

#define UPCIE_SERVER_CONNS_MAX 64  ///< Connections a server holds at once, observers included
#define UPCIE_SERVER_DEVS_MAX 64   ///< Devices a server serves, a bit each in a client's devs
#define UPCIE_SERVER_MAPS_MAX 1024 ///< Mappings and heap allocations, of all clients
#define UPCIE_SERVER_OUTBOX_NBYTES (64ULL << 20) ///< Default outbox_max_nbytes
#define UPCIE_SERVER_OUTBOX_READ_MAX 64          ///< Default outbox_read_max

/**
 * A message the client's socket could not take yet, in a connection's outbox
 */
struct upcie_server_out {
	struct upcie_server_out *next;
	uint32_t nfds;              ///< Descriptors in fds, the base's duplicates
	int fds[UPCIE_IPC_FDS_MAX]; ///< Closed once the message is sent or dropped
	uint64_t msg[];             ///< The message, msg->nbytes long
};

/**
 * What a server makes of a connecting peer
 */
enum upcie_server_admit {
	UPCIE_SERVER_ADMIT_REFUSE = 0,   ///< Close the connection
	UPCIE_SERVER_ADMIT_FULL = 1,     ///< A client
	UPCIE_SERVER_ADMIT_OBSERVER = 2, ///< An observer; see upcie_ipc_op_observable()
};

/**
 * A connection of the server base
 */
struct upcie_server_conn {
	int sock;                ///< -1 when the slot is free
	uint32_t id;             ///< The client's id in the status, from 1
	struct ucred cred;       ///< From SO_PEERCRED at connect
	char comm[16];           ///< The peer's command name at connect
	uint64_t connected_s;    ///< When it connected, in seconds since the epoch
	uint64_t devs;           ///< The devices it attached to, a bit per device index
	uint32_t msg_nbytes_max; ///< Agreed in UPCIE_IPC_OP_VERSION
	uint32_t fds_max;        ///< Agreed in UPCIE_IPC_OP_VERSION
	int observer;            ///< Admitted as an observer
	int version_done;        ///< UPCIE_IPC_OP_VERSION succeeded
	void *domain; ///< The domain's state for the connection; the base does not touch it
	int owed;     ///< A callback returned -EINPROGRESS, and the domain owes the answer
	int closing;  ///< The owed answer is the end of a release
	struct upcie_ipc_hdr owed_cmd;     ///< The header of the command owed an answer
	struct upcie_server_out *out_head; ///< The outbox, oldest first; NULL when empty
	struct upcie_server_out *out_tail; ///< Its newest
	uint32_t nout;                     ///< Messages in it
	uint64_t out_nbytes;               ///< Their bytes
};

/**
 * A mapping or a heap allocation the base keeps for a client
 */
struct upcie_server_map {
	struct upcie_ipc_status_map status; ///< As the status lists it
	uint64_t heap_offset;               ///< UPCIE_IPC_MAP_KIND_HEAP: offset in the heap
	int reported;                       ///< Made by the client, from UPCIE_IPC_OP_MAP_REPORT
	int used;                           ///< 0 when the slot is free
};

/**
 * A device the server serves, as the server opened it
 */
struct upcie_server_dev {
	struct upcie_ipc_status_dev status;  ///< As the status lists it
	struct vfio_device_info info;        ///< The reply to UPCIE_IPC_OP_DEVICE_GET_INFO
	struct upcie_ipc_device_props props; ///< Its first capability; the base fills hdr
};

/**
 * How the server maps memory passed in UPCIE_IPC_OP_DMA_MAP
 *
 * The base checks the command, the overlap and the ownership; these map and
 * unmap. The base closes the descriptor after dma_map returns, so a mapping
 * has to hold the memory by other means, as IOMMU_IOAS_MAP_FILE does.
 */
struct upcie_server_aspace_ops {
	/**
	 * Map fd as cmd says; set *iova unless the address space takes
	 * UPCIE_IPC_IOVA_POLICY_VA, and *desc_offset; return 0 or a negative
	 * errno, -ERANGE for an IOVA the address space does not allow
	 */
	int (*dma_map)(void *arg, int fd, const struct upcie_ipc_dma_map *cmd, uint64_t *iova,
		       uint64_t *desc_offset);
	int (*dma_unmap)(void *arg, uint64_t iova, uint64_t size); ///< Remove what dma_map made
	void *arg;                                                 ///< Passed to both
};

/**
 * The server's domain, which the base hands what is not the protocol's
 *
 * The callbacks run on the thread that calls upcie_server_step(), with the
 * base's lock held. handle, region_info, reset and release may return
 * -EINPROGRESS to answer later from another thread, with upcie_server_send()
 * or upcie_server_done(); until then the base reads nothing more from that
 * connection and frees nothing of it. A callback must not call those two
 * itself, nor wait for a thread that does.
 */
struct upcie_server_domain {
	const char *name; ///< As in "xnvme-homi 1", sent in reply to UPCIE_IPC_OP_VERSION
	void *arg;        ///< Passed to every callback

	/**
	 * Answer UPCIE_IPC_OP_DOMAIN: msg holds the command, buf_nbytes long;
	 * write the reply's payload after the header and return the reply's
	 * nbytes, or a negative errno. Keep a received descriptor by setting
	 * its slot in fds to -1; the base closes the rest. Descriptors put in
	 * reply_fds are sent and not closed. For a command with
	 * UPCIE_IPC_HDR_FLAG_NO_REPLY in msg->flags nothing is sent, and a
	 * negative errno ends the connection; a domain that reports such a
	 * failure in a notice returns 0
	 */
	int (*handle)(void *arg, struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
		      size_t buf_nbytes, int *fds, uint32_t nfds, int *reply_fds,
		      uint32_t *reply_nfds);

	/**
	 * Fill a region's information, info_nbytes of room, as
	 * VFIO_DEVICE_GET_REGION_INFO; return the bytes of info filled, or a
	 * negative errno; set *fd to the region's descriptor, which is sent
	 * and not closed, or -1
	 */
	int (*region_info)(void *arg, uint32_t dev_index, struct vfio_region_info *info,
			   size_t info_nbytes, int *fd);

	int (*reset)(void *arg, uint32_t dev_index); ///< Reset a device; 0 or a negative errno

	/**
	 * Called when a client goes, before the base removes its mappings and
	 * frees its heap memory, so the domain can stop the device using them;
	 * return 0, or -EINPROGRESS and finish with upcie_server_done()
	 */
	int (*release)(void *arg, struct upcie_server_conn *conn);

	/**
	 * Write the domain's blob of the status, nbytes of room; return its
	 * bytes, or a negative errno
	 */
	int (*status)(void *arg, void *buf, size_t nbytes);

	/**
	 * Whether the base reads conn's next command; NULL reads every
	 * connection. Asked at each upcie_server_pollfds(); a domain that
	 * makes a connection readable from another thread calls
	 * upcie_server_wake() after
	 */
	int (*readable)(void *arg, struct upcie_server_conn *conn);

	/**
	 * Called when conn's outbox has emptied into its socket, so the domain
	 * can send what it held back with upcie_server_notice(); NULL for none
	 */
	void (*drained)(void *arg, struct upcie_server_conn *conn);

	/**
	 * Answer conn for a device in UPCIE_IPC_OP_DEVICE_GET_INFO: update what
	 * changes in props, as mem_free_nbytes, and write the domain's
	 * capability at cap, nbytes of room, setting its version and its
	 * payload after the header. Return the capability's bytes, header
	 * included, 0 for none, or a negative errno; bytes beyond nbytes say
	 * the room needed, and the base sends no capability
	 */
	int (*device_info)(void *arg, struct upcie_server_conn *conn, uint32_t dev_index,
			   struct upcie_ipc_device_props *props,
			   struct upcie_ipc_info_cap_hdr *cap, size_t nbytes);
};

/**
 * The server base: connections, admission, the protocol's operations, status
 *
 * The base has no thread and no loop. A server polls the descriptors
 * upcie_server_pollfds() gives and calls upcie_server_step() with each that
 * is ready. It answers each command before it reads the next and never waits
 * for a client. A reply or a notice that the client's socket cannot take
 * waits in the connection's outbox and goes out in order once the socket
 * takes it. The base stops reading a connection whose outbox holds
 * outbox_read_max messages, and ends one whose outbox would hold more than
 * outbox_max_nbytes.
 *
 * The server sets ndevs and devs, the address space in aspace, aspace_fd,
 * heap, heap_desc_offset, ops, domain and admit, after
 * upcie_server_init() and before the first step. upcie_server_send() and
 * upcie_server_done() may be called from any thread; every other function
 * from the thread that steps.
 */
struct upcie_server {
	int sock;                   ///< The listening socket, -1 when there is none
	char path[108];             ///< Where it listens
	uint32_t msg_nbytes_max;    ///< The longest message the server accepts, at most
				    ///< UPCIE_IPC_MSG_NBYTES_MAX
	uint32_t fds_max;           ///< The most descriptors per message it accepts, at most
				    ///< UPCIE_IPC_FDS_MAX
	uint64_t pgsizes;           ///< The IOMMU page sizes, a bit per size, 0 without one
	uint64_t outbox_max_nbytes; ///< Bytes a connection's outbox holds at most
	uint32_t outbox_read_max;   ///< Messages in an outbox that stop reading the connection
	uint64_t started_s;         ///< When upcie_server_init() ran
	uint32_t client_id_next;

	struct upcie_server_dev devs[UPCIE_SERVER_DEVS_MAX];
	uint32_t ndevs;

	struct upcie_ipc_status_aspace
		aspace;            ///< kind, iova_policy, ioas_id; the base counts the rest
	int aspace_fd;             ///< Passed in ATTACH to clients when >= 0
	struct iommufd *iommufd;   ///< Set by upcie_server_use_iommufd()
	struct dmamem_heap *heap;  ///< Shared with clients, NULL for none
	uint64_t heap_desc_offset; ///< The heap's description, in the heap
	struct upcie_server_aspace_ops ops; ///< NULL dma_map refuses UPCIE_IPC_OP_DMA_MAP
	struct upcie_server_domain domain;

	/**
	 * Decide what a peer is, from its credentials; NULL admits the
	 * server's own uid as a client and refuses every other
	 */
	enum upcie_server_admit (*admit)(void *arg, const struct ucred *cred);
	void *admit_arg; ///< Passed to admit

	struct upcie_server_conn conns[UPCIE_SERVER_CONNS_MAX];
	struct upcie_server_map maps[UPCIE_SERVER_MAPS_MAX];
	pthread_mutex_t lock; ///< Held by a step, and by an answer from another thread
	int wake[2];          ///< A pipe; an answer from another thread wakes the poll with it
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
};

/**
 * Initialize a server base with no devices, no heap, no domain and no socket
 *
 * @return 0 on success, negative errno on error
 */
static inline int
upcie_server_init(struct upcie_server *srv)
{
	pthread_mutexattr_t attr;
	int err;

	memset(srv, 0, sizeof(*srv));
	srv->wake[0] = srv->wake[1] = -1;
	if (pipe2(srv->wake, O_NONBLOCK | O_CLOEXEC)) {
		return -errno;
	}
	err = pthread_mutexattr_init(&attr);
	if (!err) {
		// Error-checking, so that a callback calling upcie_server_send() or
		// upcie_server_done() gets -EDEADLK rather than hanging the server
		err = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
		if (!err) {
			err = pthread_mutex_init(&srv->lock, &attr);
		}
		pthread_mutexattr_destroy(&attr);
	}
	if (err) {
		close(srv->wake[0]);
		close(srv->wake[1]);
		return -err;
	}
	srv->sock = -1;
	srv->aspace_fd = -1;
	srv->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX;
	srv->fds_max = UPCIE_IPC_FDS_MAX;
	srv->outbox_max_nbytes = UPCIE_SERVER_OUTBOX_NBYTES;
	srv->outbox_read_max = UPCIE_SERVER_OUTBOX_READ_MAX;
	srv->started_s = (uint64_t)time(NULL);
	srv->client_id_next = 1;
	srv->aspace.kind = UPCIE_IPC_ASPACE_KIND_NONE;
	srv->aspace.iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		srv->conns[i].sock = -1;
	}
	for (int i = 0; i < UPCIE_SERVER_DEVS_MAX; ++i) {
		srv->devs[i].props.numa_node = -1;
	}

	return 0;
}

/**
 * Wake the thread that polls, so that it asks upcie_server_pollfds() again
 */
static inline void
upcie_server_wake(struct upcie_server *srv)
{
	ssize_t UPCIE_UNUSED(rc) = write(srv->wake[1], "", 1);
}

static inline void
upcie_server_out_pop(struct upcie_server_conn *conn)
{
	struct upcie_server_out *out = conn->out_head;

	conn->out_head = out->next;
	if (!conn->out_head) {
		conn->out_tail = NULL;
	}
	conn->nout -= 1;
	conn->out_nbytes -= ((struct upcie_ipc_hdr *)out->msg)->nbytes;
	upcie_ipc_fds_close(out->fds, &out->nfds);
	free(out);
}

/**
 * Drop what a connection's outbox holds
 */
static inline void
upcie_server_out_free(struct upcie_server_conn *conn)
{
	while (conn->out_head) {
		upcie_server_out_pop(conn);
	}
}

/**
 * Send what a connection's outbox holds, in order, until its socket takes no
 * more
 *
 * @return 0 when the socket took all of it or is full, negative errno when
 *         sending failed
 */
static inline int
upcie_server_out_flush(struct upcie_server_conn *conn)
{
	while (conn->out_head) {
		struct upcie_server_out *out = conn->out_head;
		int err;

		err = upcie_ipc_send(conn->sock, (void *)out->msg, out->nfds ? out->fds : NULL,
				     MSG_DONTWAIT);
		if (err == -EAGAIN) {
			return 0;
		}
		if (err) {
			return err;
		}
		upcie_server_out_pop(conn);
	}

	return 0;
}

/**
 * Send a message to a connection, after what its outbox holds
 *
 * What the socket cannot take now goes to the outbox, with duplicates of the
 * descriptors, so the caller keeps fds either way. Called with srv->lock held.
 *
 * @param srv The server
 * @param conn The connection
 * @param msg The message, its header complete
 * @param fds Its msg->nfds descriptors, or NULL
 * @param drop_at Drop the message rather than queue it when the outbox holds
 *                this many messages; 0 never drops
 *
 * @return 0 when sent or queued, -EAGAIN when dropped, -ENOBUFS when the
 *         outbox would hold more than outbox_max_nbytes, negative errno when
 *         sending failed
 */
static inline int
upcie_server_out_send(struct upcie_server *srv, struct upcie_server_conn *conn,
		      const struct upcie_ipc_hdr *msg, const int *fds, uint32_t drop_at)
{
	struct upcie_server_out *out;
	int err;

	if (!conn->out_head) {
		err = upcie_ipc_send(conn->sock, msg, fds, MSG_DONTWAIT);
		if (err != -EAGAIN) {
			return err;
		}
	}
	if (drop_at && (conn->nout >= drop_at)) {
		return -EAGAIN;
	}
	if (conn->out_nbytes + msg->nbytes > srv->outbox_max_nbytes) {
		return -ENOBUFS;
	}

	out = calloc(1, sizeof(*out) + msg->nbytes);
	if (!out) {
		return -ENOMEM;
	}
	memcpy(out->msg, msg, msg->nbytes);
	for (uint32_t i = 0; i < msg->nfds; ++i) {
		out->fds[i] = fcntl(fds[i], F_DUPFD_CLOEXEC, 0);
		if (out->fds[i] < 0) {
			err = -errno;
			upcie_ipc_fds_close(out->fds, &out->nfds);
			free(out);
			return err;
		}
		out->nfds += 1;
	}

	if (conn->out_tail) {
		conn->out_tail->next = out;
	} else {
		conn->out_head = out;
	}
	conn->out_tail = out;
	conn->nout += 1;
	conn->out_nbytes += msg->nbytes;

	return 0;
}

static inline struct upcie_server_map *
upcie_server_map_add(struct upcie_server *srv, const struct upcie_server_conn *conn, uint8_t kind,
		     uint64_t iova, uint64_t nbytes)
{
	for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
		struct upcie_server_map *map = &srv->maps[i];

		if (map->used) {
			continue;
		}
		memset(map, 0, sizeof(*map));
		map->used = 1;
		map->status.client = conn->id;
		map->status.kind = kind;
		map->status.iova = iova;
		map->status.nbytes = nbytes;

		return map;
	}

	return NULL;
}

static inline struct upcie_server_map *
upcie_server_map_find(struct upcie_server *srv, const struct upcie_server_conn *conn, uint8_t kind,
		      uint64_t iova, uint64_t nbytes)
{
	for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
		struct upcie_server_map *map = &srv->maps[i];

		if (map->used && (map->status.client == conn->id) && (map->status.kind == kind) &&
		    (map->status.iova == iova) && (map->status.nbytes == nbytes)) {
			return map;
		}
	}

	return NULL;
}

static inline int
upcie_server_map_overlaps(const struct upcie_server *srv, uint64_t iova, uint64_t nbytes)
{
	for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
		const struct upcie_server_map *map = &srv->maps[i];

		// A reported mapping is the client's word only; the kernel refuses a
		// real collision in the address space
		if (map->used && !map->reported &&
		    (iova < map->status.iova + map->status.nbytes) &&
		    (map->status.iova < iova + nbytes)) {
			return 1;
		}
	}

	return 0;
}

static inline void
upcie_server_release_finish(struct upcie_server *srv, struct upcie_server_conn *conn)
{
	for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
		struct upcie_server_map *map = &srv->maps[i];

		if (!map->used || (map->status.client != conn->id)) {
			continue;
		}
		switch (map->status.kind) {
		case UPCIE_IPC_MAP_KIND_HOST_FD:
		case UPCIE_IPC_MAP_KIND_DMABUF:
			if (!map->reported && srv->ops.dma_unmap) {
				srv->ops.dma_unmap(srv->ops.arg, map->status.iova,
						   map->status.nbytes);
			}
			break;
		case UPCIE_IPC_MAP_KIND_HEAP:
			dmamem_heap_free(srv->heap, map->heap_offset);
			break;
		default:
			break;
		}
		map->used = 0;
	}

	upcie_server_out_free(conn);
	close(conn->sock);
	conn->sock = -1;
	conn->domain = NULL;
	conn->owed = 0;
	conn->closing = 0;
}

/**
 * End a connection and release what its client held
 *
 * The domain's release runs first, then the base unmaps the client's
 * UPCIE_IPC_OP_DMA_MAP mappings, frees its heap memory and forgets the
 * mappings it reported. When release returns -EINPROGRESS, the rest waits
 * for upcie_server_done(), and the connection keeps its place until then.
 */
static inline void
upcie_server_release(struct upcie_server *srv, struct upcie_server_conn *conn)
{
	if ((conn->sock < 0) || conn->closing) {
		return;
	}
	if (srv->domain.release && !conn->observer &&
	    (srv->domain.release(srv->domain.arg, conn) == -EINPROGRESS)) {
		conn->owed = 1;
		conn->closing = 1;
		return;
	}

	upcie_server_release_finish(srv, conn);
}

/**
 * Add a connected socket as a connection, after admitting its peer
 *
 * @return 0 on success, -EPERM when the peer is refused, -EMFILE when the
 *         server holds UPCIE_SERVER_CONNS_MAX connections, negative errno on
 *         error; on error sock is closed
 */
static inline int
upcie_server_adopt(struct upcie_server *srv, int sock)
{
	enum upcie_server_admit admit;
	struct upcie_server_conn *conn = NULL;
	struct ucred cred;
	char path[64];
	FILE *fp;
	int err;

	err = upcie_server_peer_cred(sock, &cred);
	if (err) {
		close(sock);
		return err;
	}
	if (srv->admit) {
		admit = srv->admit(srv->admit_arg, &cred);
	} else {
		admit = (cred.uid == geteuid()) ? UPCIE_SERVER_ADMIT_FULL
						: UPCIE_SERVER_ADMIT_REFUSE;
	}
	if (admit == UPCIE_SERVER_ADMIT_REFUSE) {
		close(sock);
		return -EPERM;
	}

	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (srv->conns[i].sock < 0) {
			conn = &srv->conns[i];
			break;
		}
	}
	if (!conn) {
		close(sock);
		return -EMFILE;
	}

	memset(conn, 0, sizeof(*conn));
	conn->sock = sock;
	conn->id = srv->client_id_next++;
	conn->cred = cred;
	conn->connected_s = (uint64_t)time(NULL);
	conn->observer = (admit == UPCIE_SERVER_ADMIT_OBSERVER);
	conn->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE;
	conn->fds_max = UPCIE_IPC_FDS_BASE;

	snprintf(path, sizeof(path), "/proc/%d/comm", (int)cred.pid);
	fp = fopen(path, "r");
	if (fp) {
		if (fgets(conn->comm, sizeof(conn->comm), fp)) {
			conn->comm[strcspn(conn->comm, "\n")] = '\0';
		}
		fclose(fp);
	}

	return 0;
}

/**
 * Listen for clients on a unix socket at path, replacing a stale one
 *
 * @return 0 on success, negative errno on error
 */
static inline int
upcie_server_listen(struct upcie_server *srv, const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock, err;

	if (!path || (strlen(path) >= sizeof(addr.sun_path)) || (srv->sock >= 0)) {
		return -EINVAL;
	}

	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) {
		return -errno;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	unlink(path);
	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) || listen(sock, 16)) {
		err = -errno;
		close(sock);
		return err;
	}

	srv->sock = sock;
	snprintf(srv->path, sizeof(srv->path), "%s", path);

	return 0;
}

/**
 * Release every client, and stop listening
 *
 * Waits for answers owed by the domain, so the thread that answers has to
 * run until this returns.
 */
static inline void
upcie_server_term(struct upcie_server *srv)
{
	pthread_mutex_lock(&srv->lock);
	for (;;) {
		struct pollfd pfd = {.fd = srv->wake[0], .events = POLLIN};
		char drain[64];
		int owed = 0;

		for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
			if (!srv->conns[i].owed) {
				upcie_server_release(srv, &srv->conns[i]);
			}
			owed += srv->conns[i].owed ? 1 : 0;
		}
		if (!owed) {
			break;
		}
		pthread_mutex_unlock(&srv->lock);
		poll(&pfd, 1, 1000);
		while (read(srv->wake[0], drain, sizeof(drain)) > 0) {
		}
		pthread_mutex_lock(&srv->lock);
	}
	if (srv->sock >= 0) {
		close(srv->sock);
		unlink(srv->path);
		srv->sock = -1;
	}
	pthread_mutex_unlock(&srv->lock);

	close(srv->wake[0]);
	close(srv->wake[1]);
	srv->wake[0] = srv->wake[1] = -1;
	pthread_mutex_destroy(&srv->lock);
}

/**
 * Fill the descriptors to poll: the wake pipe, the listening socket, and the
 * connections
 *
 * A connection is polled for POLLOUT while its outbox holds messages, and for
 * POLLIN unless it is owed an answer, its outbox holds outbox_read_max
 * messages, or the domain's readable says not to. One owed an answer with an
 * empty outbox is left out.
 *
 * @return How many were filled, at most max
 */
static inline int
upcie_server_pollfds(struct upcie_server *srv, struct pollfd *fds, int max)
{
	int n = 0;

	pthread_mutex_lock(&srv->lock);
	if (n < max) {
		fds[n++] = (struct pollfd){.fd = srv->wake[0], .events = POLLIN};
	}
	if ((srv->sock >= 0) && (n < max)) {
		fds[n++] = (struct pollfd){.fd = srv->sock, .events = POLLIN};
	}
	for (int i = 0; (i < UPCIE_SERVER_CONNS_MAX) && (n < max); ++i) {
		struct upcie_server_conn *conn = &srv->conns[i];
		short events = 0;

		if (conn->sock < 0) {
			continue;
		}
		if (conn->out_head) {
			events |= POLLOUT;
		}
		if (!conn->owed && (conn->nout < srv->outbox_read_max) &&
		    (!srv->domain.readable || srv->domain.readable(srv->domain.arg, conn))) {
			events |= POLLIN;
		}
		// An owed connection reports a hang-up without asking, and until its
		// answer nothing can end it
		if (conn->owed && !events) {
			continue;
		}
		fds[n++] = (struct pollfd){.fd = conn->sock, .events = events};
	}
	pthread_mutex_unlock(&srv->lock);

	return n;
}

static inline int
upcie_server_status_fill(struct upcie_server *srv, struct upcie_ipc_hdr *msg, size_t buf_nbytes)
{
	struct upcie_ipc_status *status = (void *)((uint8_t *)msg + sizeof(*msg));
	size_t avail = buf_nbytes - sizeof(*msg);
	uint16_t nmaps = 0, nclients = 0, nmaps_fit;
	uint64_t heap_used = 0;
	int err, n;

	for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
		nmaps += srv->maps[i].used ? 1 : 0;
		if (srv->maps[i].used && (srv->maps[i].status.kind == UPCIE_IPC_MAP_KIND_HEAP)) {
			heap_used += srv->maps[i].status.nbytes;
		}
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		nclients += (srv->conns[i].sock >= 0) ? 1 : 0;
	}

	nmaps_fit = nmaps;
	for (;;) {
		err = upcie_ipc_status_init(status, avail, srv->ndevs, 1, nmaps_fit, nclients);
		if (!err || !nmaps_fit) {
			break;
		}
		nmaps_fit /= 2;
	}
	if (err) {
		return err;
	}
	status->pid = getpid();
	status->started_s = srv->started_s;
	if (nmaps_fit < nmaps) {
		status->flags |= UPCIE_IPC_STATUS_FLAG_MAPS_CUT;
	}

	for (uint32_t d = 0; d < srv->ndevs; ++d) {
		struct upcie_ipc_status_dev *dev =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_DEV, d);

		*dev = srv->devs[d].status;
		dev->aspace = 0;
		upcie_ipc_str_pad(dev->bdf, sizeof(dev->bdf));
	}

	{
		struct upcie_ipc_status_aspace *aspace =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_ASPACE, 0);

		*aspace = srv->aspace;
		aspace->ndevs = (uint16_t)srv->ndevs;
		aspace->heap_nbytes = srv->heap ? srv->heap->dmem->size : 0;
		aspace->heap_used = heap_used;
	}

	n = 0;
	for (int i = 0; (i < UPCIE_SERVER_MAPS_MAX) && (n < nmaps_fit); ++i) {
		struct upcie_ipc_status_map *map;

		if (!srv->maps[i].used) {
			continue;
		}
		map = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, n++);
		*map = srv->maps[i].status;
	}

	n = 0;
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		const struct upcie_server_conn *conn = &srv->conns[i];
		struct upcie_ipc_status_client *client;

		if (conn->sock < 0) {
			continue;
		}
		client = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, n++);
		client->id = conn->id;
		client->pid = conn->cred.pid;
		client->uid = conn->cred.uid;
		client->flags = conn->observer ? UPCIE_IPC_CLIENT_FLAG_OBSERVER : 0;
		memcpy(client->comm, conn->comm, sizeof(client->comm));
		client->connected_s = conn->connected_s;
		client->devs = conn->devs;
		for (int m = 0; m < UPCIE_SERVER_MAPS_MAX; ++m) {
			const struct upcie_server_map *map = &srv->maps[m];

			if (map->used && (map->status.client == conn->id) &&
			    (map->status.kind < UPCIE_IPC_MAP_KIND_COUNT)) {
				client->nmaps[map->status.kind] += 1;
				client->map_nbytes[map->status.kind] += map->status.nbytes;
			}
		}
	}

	if (srv->domain.status) {
		n = srv->domain.status(srv->domain.arg, (uint8_t *)status + status->nbytes,
				       avail - status->nbytes);
		if (n < 0) {
			return n;
		}
		status->domain_nbytes = (uint32_t)n;
	}

	return (int)(sizeof(*msg) + status->nbytes + status->domain_nbytes);
}

/**
 * Answer UPCIE_IPC_OP_DEVICE_GET_INFO: the device's information, its
 * properties, and the domain's capability; return the reply's nbytes or a
 * negative errno
 */
static inline int
upcie_server_device_info(struct upcie_server *srv, struct upcie_server_conn *conn,
			 uint32_t dev_index, struct upcie_ipc_device_info *msg, size_t buf_nbytes)
{
	const size_t props_at = sizeof(msg->info);
	const size_t domain_at = props_at + sizeof(struct upcie_ipc_device_props);
	struct upcie_ipc_device_props *props;
	struct upcie_ipc_info_cap_hdr *domain;
	size_t room = buf_nbytes - sizeof(msg->hdr);
	size_t need = domain_at;
	int n = 0;

	if (msg->info.argsz < sizeof(msg->info)) {
		return -EINVAL;
	}
	if (msg->info.argsz < room) {
		room = msg->info.argsz;
	}

	props = (void *)((uint8_t *)&msg->info + props_at);
	domain = (void *)((uint8_t *)&msg->info + domain_at);
	memcpy(props, &srv->devs[dev_index].props, sizeof(*props));
	upcie_ipc_str_pad(props->name, sizeof(props->name));
	upcie_ipc_str_pad(props->driver, sizeof(props->driver));
	upcie_ipc_str_pad(props->firmware, sizeof(props->firmware));
	props->hdr.id = UPCIE_IPC_DEVICE_INFO_CAP_PROPS;
	props->hdr.version = UPCIE_IPC_DEVICE_PROPS_VERSION;
	props->hdr.next = 0;

	if (srv->domain.device_info) {
		size_t cap_room = (room > domain_at) ? (room - domain_at) : 0;

		memset(domain, 0, cap_room);
		n = srv->domain.device_info(srv->domain.arg, conn, dev_index, props, domain,
					    cap_room);
		if (n < 0) {
			return n;
		}
		if (n && ((size_t)n < sizeof(*domain))) {
			return -EPROTO;
		}
		need += (size_t)((n + 7) & ~7);
	}

	memcpy(&msg->info, &srv->devs[dev_index].info, sizeof(msg->info));
	msg->info.flags |= VFIO_DEVICE_FLAGS_CAPS;
	msg->info.argsz = need;
	if (need > room) {
		msg->info.cap_offset = 0;
		return sizeof(*msg);
	}
	msg->info.cap_offset = props_at;
	if (n) {
		props->hdr.next = domain_at;
		domain->id = UPCIE_IPC_DEVICE_INFO_CAP_DOMAIN;
		domain->next = 0;
	}

	return (int)(sizeof(msg->hdr) + need);
}

/**
 * Answer one command of a client; return the reply's nbytes or a negative errno
 */
static inline int
upcie_server_dispatch(struct upcie_server *srv, struct upcie_server_conn *conn,
		      struct upcie_ipc_hdr *msg, int *fds, uint32_t nfds, int *reply_fds,
		      uint32_t *reply_nfds)
{
	struct upcie_ipc_hdr cmd = *msg;
	size_t buf_nbytes = conn->msg_nbytes_max;

	if ((cmd.op == UPCIE_IPC_OP_DEVICE_GET_INFO) || (cmd.op == UPCIE_IPC_OP_DEVICE_RESET) ||
	    (cmd.op == UPCIE_IPC_OP_DEVICE_GET_REGION_INFO) || (cmd.op == UPCIE_IPC_OP_ATTACH)) {
		if (cmd.dev_index >= srv->ndevs) {
			return -ENODEV;
		}
		if ((cmd.op != UPCIE_IPC_OP_DEVICE_GET_INFO) && (cmd.op != UPCIE_IPC_OP_ATTACH) &&
		    !(conn->devs & (1ULL << cmd.dev_index))) {
			return -EPERM;
		}
	}

	switch (cmd.op) {
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
		return upcie_server_device_info(srv, conn, cmd.dev_index, (void *)msg, buf_nbytes);

	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO: {
		struct upcie_ipc_region_info *ri = (void *)msg;
		size_t room;
		int fd = -1, n;

		if (!srv->domain.region_info) {
			return -ENOSYS;
		}
		if (ri->info.argsz < sizeof(ri->info)) {
			return -EINVAL;
		}
		room = buf_nbytes - sizeof(*msg);
		if (ri->info.argsz < room) {
			room = ri->info.argsz;
		}
		n = srv->domain.region_info(srv->domain.arg, cmd.dev_index,
					    (struct vfio_region_info *)&ri->info, room, &fd);
		if (n < 0) {
			return n;
		}
		if (fd >= 0) {
			reply_fds[(*reply_nfds)++] = fd;
		}
		return (int)sizeof(*msg) + n;
	}

	case UPCIE_IPC_OP_DEVICE_RESET:
		for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
			const struct upcie_server_conn *other = &srv->conns[i];

			if ((other != conn) && (other->sock >= 0) &&
			    (other->devs & (1ULL << cmd.dev_index))) {
				return -EBUSY;
			}
		}
		if (!srv->domain.reset) {
			return -ENOSYS;
		}
		{
			int err = srv->domain.reset(srv->domain.arg, cmd.dev_index);

			return err ? err : (int)sizeof(*msg);
		}

	case UPCIE_IPC_OP_ATTACH: {
		struct upcie_ipc_attach *attach = (void *)msg;

		memset((uint8_t *)attach + sizeof(*msg), 0, sizeof(*attach) - sizeof(*msg));
		conn->devs |= 1ULL << cmd.dev_index;
		attach->ioas_id = srv->aspace.ioas_id;
		attach->aspace_kind = srv->aspace.kind;
		attach->iova_policy = srv->aspace.iova_policy;
		snprintf(attach->bdf, sizeof(attach->bdf), "%s",
			 srv->devs[cmd.dev_index].status.bdf);
		if (srv->heap) {
			attach->heap_nbytes = srv->heap->dmem->size;
			attach->heap_desc_offset = srv->heap_desc_offset;
			reply_fds[(*reply_nfds)++] = srv->heap->dmem->fd;
		}
		if (srv->aspace_fd >= 0) {
			attach->aspace_fd = 1;
			reply_fds[(*reply_nfds)++] = srv->aspace_fd;
		}
		if (*reply_nfds > conn->fds_max) {
			*reply_nfds = 0;
			conn->devs &= ~(1ULL << cmd.dev_index);
			return -EMSGSIZE;
		}
		return sizeof(*attach);
	}

	case UPCIE_IPC_OP_HEAP_ALLOC:
	case UPCIE_IPC_OP_HEAP_FREE: {
		struct upcie_ipc_heap_alloc *alloc = (void *)msg;
		struct upcie_server_map *map;

		if (!srv->heap) {
			return -EOPNOTSUPP;
		}
		if (cmd.op == UPCIE_IPC_OP_HEAP_FREE) {
			for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
				map = &srv->maps[i];
				if (map->used && (map->status.client == conn->id) &&
				    (map->status.kind == UPCIE_IPC_MAP_KIND_HEAP) &&
				    (map->heap_offset == alloc->offset)) {
					dmamem_heap_free(srv->heap, map->heap_offset);
					map->used = 0;
					return sizeof(*msg);
				}
			}
			return -ENOENT;
		}
		{
			size_t offset = 0, nbytes;
			int err;

			if (!alloc->nbytes || (alloc->align & (alloc->align - 1))) {
				return -EINVAL;
			}
			if (alloc->nbytes > srv->heap->dmem->size) {
				return -ENOMEM;
			}
			err = dmamem_heap_alloc_aligned(
				srv->heap, alloc->nbytes,
				alloc->align ? alloc->align : srv->heap->alignment, &offset);
			if (err) {
				return err;
			}
			nbytes = ((alloc->nbytes + srv->heap->alignment - 1) /
				  srv->heap->alignment) *
				 srv->heap->alignment;
			map = upcie_server_map_add(srv, conn, UPCIE_IPC_MAP_KIND_HEAP,
						   dmamem_heap_at_iova(srv->heap, offset), nbytes);
			if (!map) {
				dmamem_heap_free(srv->heap, offset);
				return -ENOSPC;
			}
			map->heap_offset = offset;
			alloc->offset = offset;
			return sizeof(*alloc);
		}
	}

	case UPCIE_IPC_OP_DMA_MAP: {
		struct upcie_ipc_dma_map *dma = (void *)msg;
		struct upcie_server_map *map;
		uint64_t iova, desc_offset = 0;
		struct stat st = {0};
		int err;

		if (!srv->ops.dma_map) {
			return -EOPNOTSUPP;
		}
		if ((dma->argsz < sizeof(*dma) - sizeof(dma->hdr)) || (nfds != 1) || !dma->size ||
		    (dma->address + dma->size < dma->address)) {
			return -EINVAL;
		}
		iova = dma->address;
		if ((srv->aspace.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) &&
		    upcie_server_map_overlaps(srv, iova, dma->size)) {
			return -EEXIST;
		}
		if ((dma->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) && fstat(fds[0], &st)) {
			return -errno;
		}
		map = upcie_server_map_add(srv, conn,
					   (dma->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF)
						   ? UPCIE_IPC_MAP_KIND_DMABUF
						   : UPCIE_IPC_MAP_KIND_HOST_FD,
					   iova, dma->size);
		if (!map) {
			return -ENOSPC;
		}
		err = srv->ops.dma_map(srv->ops.arg, fds[0], dma, &iova, &desc_offset);
		if (err) {
			map->used = 0;
			return err;
		}
		map->status.iova = iova;
		map->status.st_dev = (uint64_t)st.st_dev;
		map->status.st_ino = (uint64_t)st.st_ino;
		dma->address = iova;
		dma->desc_offset = desc_offset;
		return sizeof(*dma);
	}

	case UPCIE_IPC_OP_DMA_UNMAP: {
		struct upcie_ipc_dma_unmap *unmap = (void *)msg;
		struct upcie_server_map *map;
		int err;

		if (unmap->argsz < sizeof(*unmap) - sizeof(unmap->hdr)) {
			return -EINVAL;
		}
		map = upcie_server_map_find(srv, conn, UPCIE_IPC_MAP_KIND_HOST_FD, unmap->address,
					    unmap->size);
		if (!map || map->reported) {
			map = upcie_server_map_find(srv, conn, UPCIE_IPC_MAP_KIND_DMABUF,
						    unmap->address, unmap->size);
		}
		if (map && map->reported) {
			map = NULL;
		}
		if (!map) {
			return -ENOENT;
		}
		err = srv->ops.dma_unmap
			      ? srv->ops.dma_unmap(srv->ops.arg, unmap->address, unmap->size)
			      : 0;
		if (err) {
			return err;
		}
		map->used = 0;
		return sizeof(*msg);
	}

	case UPCIE_IPC_OP_MAP_REPORT: {
		struct upcie_ipc_map_report *rep = (void *)msg;
		struct upcie_server_map *map;

		if (srv->aspace_fd < 0) {
			return -EOPNOTSUPP;
		}
		if (!rep->nbytes || (rep->nbytes > UINT64_MAX - rep->iova) ||
		    ((rep->kind != UPCIE_IPC_MAP_KIND_HOST) &&
		     (rep->kind != UPCIE_IPC_MAP_KIND_DMABUF))) {
			return -EINVAL;
		}
		if (rep->removed) {
			for (int i = 0; i < UPCIE_SERVER_MAPS_MAX; ++i) {
				map = &srv->maps[i];
				if (map->used && (map->status.client == conn->id) &&
				    (map->status.kind == rep->kind) &&
				    (map->status.iova == rep->iova) &&
				    (map->status.nbytes == rep->nbytes) && map->reported) {
					map->used = 0;
					return sizeof(*msg);
				}
			}
			return -ENOENT;
		}
		map = upcie_server_map_add(srv, conn, (uint8_t)rep->kind, rep->iova, rep->nbytes);
		if (!map) {
			return -ENOSPC;
		}
		map->status.st_dev = rep->st_dev;
		map->status.st_ino = rep->st_ino;
		map->reported = 1;
		return sizeof(*msg);
	}

	case UPCIE_IPC_OP_STATUS:
		return upcie_server_status_fill(srv, msg, buf_nbytes);

	case UPCIE_IPC_OP_DOMAIN:
		if (!srv->domain.handle) {
			return -ENOSYS;
		}
		return srv->domain.handle(srv->domain.arg, conn, msg, buf_nbytes, fds, nfds,
					  reply_fds, reply_nfds);

	default:
		return -ENOSYS;
	}
}

static inline int
upcie_server_step_locked(struct upcie_server *srv, int fd, short revents)
{
	struct upcie_ipc_hdr *msg = (void *)srv->buf;
	struct upcie_server_conn *conn = NULL;
	int fds[UPCIE_IPC_FDS_MAX], reply_fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0, reply_nfds = 0;
	struct upcie_ipc_hdr cmd;
	int n, err, close_after = 0;

	if (fd == srv->sock) {
		int sock = accept4(srv->sock, NULL, NULL, SOCK_CLOEXEC);

		if (sock < 0) {
			return ((errno == EAGAIN) || (errno == EINTR)) ? 0 : -errno;
		}
		err = upcie_server_adopt(srv, sock);
		return (err == -EPERM) ? 0 : err;
	}

	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (srv->conns[i].sock == fd) {
			conn = &srv->conns[i];
			break;
		}
	}
	if (!conn) {
		return -ENOENT;
	}
	if (revents & POLLOUT) {
		int queued = (conn->out_head != NULL);

		if (upcie_server_out_flush(conn)) {
			revents |= POLLERR;
			revents &= ~POLLIN;
		} else if (queued && !conn->out_head && srv->domain.drained) {
			srv->domain.drained(srv->domain.arg, conn);
		}
	}
	if ((revents & (POLLERR | POLLHUP | POLLNVAL)) && !(revents & POLLIN)) {
		// Nothing more reaches the client; an owed connection ends with its answer
		if (conn->owed) {
			upcie_server_out_free(conn);
			shutdown(conn->sock, SHUT_RDWR);
		} else {
			upcie_server_release(srv, conn);
		}
		return 0;
	}
	if (!(revents & POLLIN)) {
		return 0;
	}

	err = upcie_ipc_recv(conn->sock, msg, conn->msg_nbytes_max, fds, &nfds, MSG_DONTWAIT);
	if (err == -EAGAIN) {
		return 0;
	}
	if (err) {
		upcie_server_release(srv, conn);
		return 0;
	}
	cmd = *msg;

	if ((cmd.flags & UPCIE_IPC_HDR_TYPE_MASK) != UPCIE_IPC_HDR_TYPE_COMMAND) {
		n = -EPROTO;
		close_after = 1;
	} else if ((cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) &&
		   ((cmd.op != UPCIE_IPC_OP_DOMAIN) || !conn->version_done || conn->observer)) {
		upcie_ipc_fds_close(fds, &nfds);
		upcie_server_release(srv, conn);
		return 0;
	} else if ((cmd.op == UPCIE_IPC_OP_VERSION) && conn->version_done) {
		n = -EPROTO;
		close_after = 1;
	} else if (cmd.op == UPCIE_IPC_OP_VERSION) {
		struct upcie_ipc_version *version = (void *)msg;

		if (cmd.nbytes < sizeof(*version)) {
			n = -EINVAL;
			close_after = 1;
		} else {
			uint32_t nbytes_max = (srv->msg_nbytes_max < sizeof(srv->buf))
						      ? srv->msg_nbytes_max
						      : (uint32_t)sizeof(srv->buf);
			uint32_t fds_max = (srv->fds_max < UPCIE_IPC_FDS_MAX) ? srv->fds_max
									      : UPCIE_IPC_FDS_MAX;

			err = upcie_server_version_reply(
				version, nbytes_max, fds_max, srv->pgsizes,
				srv->domain.name ? srv->domain.name : "",
				conn->observer ? UPCIE_IPC_VERSION_FLAG_OBSERVER : 0, version,
				&conn->msg_nbytes_max, &conn->fds_max);
			conn->version_done = !err;
			close_after = (err != 0);
			n = (int)version->hdr.nbytes;
			upcie_ipc_fds_close(fds, &nfds);
			goto send;
		}
	} else if (!conn->version_done) {
		n = -EPROTO;
		close_after = 1;
	} else if (conn->observer && !upcie_ipc_op_observable(cmd.op)) {
		n = -EPERM;
	} else if (cmd.nbytes < upcie_ipc_op_cmd_nbytes(cmd.op)) {
		n = -EINVAL;
	} else {
		n = upcie_server_dispatch(srv, conn, msg, fds, nfds, reply_fds, &reply_nfds);
		if ((n >= 0) && (reply_nfds > conn->fds_max)) {
			n = -EMSGSIZE;
		}
	}

	for (uint32_t i = 0; i < nfds; ++i) {
		if (fds[i] >= 0) {
			close(fds[i]);
		}
	}
	nfds = 0;

	if (n == -EINPROGRESS) {
		conn->owed = 1;
		conn->owed_cmd = cmd;
		return 0;
	}
	if (cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) {
		if (n < 0) {
			upcie_server_release(srv, conn);
		}
		return 0;
	}
	if (n < 0) {
		upcie_server_reply_error(msg, &cmd, n);
		reply_nfds = 0;
	} else {
		upcie_server_reply_init(msg, &cmd, (uint32_t)n);
	}

send:
	msg->nfds = reply_nfds;
	err = upcie_server_out_send(srv, conn, msg, reply_fds, 0);
	if (err || close_after) {
		upcie_server_release(srv, conn);
	}

	return 0;
}

/**
 * Accept a connection, or read and answer one message of a connection
 *
 * @param srv The server
 * @param fd A descriptor from upcie_server_pollfds() that poll() found ready
 * @param revents What poll() found
 *
 * @return 0 on success, also when a connection ended, negative errno when
 *         accepting failed; the server goes on either way
 */
static inline int
upcie_server_step(struct upcie_server *srv, int fd, short revents)
{
	int err;

	if (fd == srv->wake[0]) {
		char drain[64];

		while (read(srv->wake[0], drain, sizeof(drain)) > 0) {
		}
		return 0;
	}

	pthread_mutex_lock(&srv->lock);
	err = upcie_server_step_locked(srv, fd, revents);
	pthread_mutex_unlock(&srv->lock);

	return err;
}

/**
 * Send the answer a callback owed with -EINPROGRESS
 *
 * May be called from any thread, but not from inside a callback, which returns
 * its answer instead. A reply the client's socket cannot take waits in the
 * connection's outbox. For a command with UPCIE_IPC_HDR_FLAG_NO_REPLY nothing
 * is sent.
 *
 * @param srv The server
 * @param conn The connection the answer is owed to
 * @param reply The reply; its header is filled here from the owed command,
 *              and nbytes and fds are what is sent
 * @param nbytes Length of the reply, its header included
 * @param fds Descriptors to send with it, not closed here, or NULL
 * @param nfds How many
 *
 * @return 0 on success, -EINVAL when nothing is owed on conn, -EMSGSIZE when
 *         the reply is longer or carries more descriptors than agreed,
 *         -EDEADLK when called from inside a callback, negative errno when
 *         sending failed
 */
static inline int
upcie_server_send(struct upcie_server *srv, struct upcie_server_conn *conn,
		  struct upcie_ipc_hdr *reply, uint32_t nbytes, const int *fds, uint32_t nfds)
{
	int refused = 0;
	int err;

	err = pthread_mutex_lock(&srv->lock);
	if (err) {
		return -err;
	}
	if (!conn->owed || conn->closing) {
		pthread_mutex_unlock(&srv->lock);
		return -EINVAL;
	}
	if (conn->owed_cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) {
		conn->owed = 0;
		upcie_server_wake(srv);
		pthread_mutex_unlock(&srv->lock);
		return 0;
	}
	if ((nbytes < sizeof(*reply)) || (nbytes > conn->msg_nbytes_max) ||
	    (nfds > conn->fds_max)) {
		upcie_server_reply_error(reply, &conn->owed_cmd, -EMSGSIZE);
		nfds = 0;
		refused = -EMSGSIZE;
	} else {
		upcie_server_reply_init(reply, &conn->owed_cmd, nbytes);
	}
	reply->nfds = nfds;

	err = upcie_server_out_send(srv, conn, reply, fds, 0);
	if (err) {
		shutdown(conn->sock, SHUT_RDWR);
	}
	conn->owed = 0;
	upcie_server_wake(srv);
	pthread_mutex_unlock(&srv->lock);

	return err ? err : refused;
}

/**
 * Finish what a callback owed with -EINPROGRESS, with no payload
 *
 * May be called from any thread, but not from inside a callback, which returns
 * its answer instead. After a release, the base removes the
 * client's mappings, frees its heap memory and ends the connection; after a
 * command, it replies with err, or with no payload when err is 0. After a
 * command with UPCIE_IPC_HDR_FLAG_NO_REPLY it sends nothing, and a negative
 * err ends the connection.
 *
 * @param srv The server
 * @param conn The connection the answer is owed to
 * @param err 0, or the negative errno the command failed with
 *
 * @return 0 on success, -EINVAL when nothing is owed on conn, -EDEADLK when
 *         called from inside a callback, negative errno when sending failed
 */
static inline int
upcie_server_done(struct upcie_server *srv, struct upcie_server_conn *conn, int err)
{
	struct upcie_ipc_hdr reply;
	int rc;

	rc = pthread_mutex_lock(&srv->lock);
	if (rc) {
		return -rc;
	}
	if (!conn->owed) {
		pthread_mutex_unlock(&srv->lock);
		return -EINVAL;
	}
	if (conn->closing) {
		upcie_server_release_finish(srv, conn);
	} else if (conn->owed_cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) {
		if (err) {
			shutdown(conn->sock, SHUT_RDWR);
		}
		conn->owed = 0;
	} else {
		if (err) {
			upcie_server_reply_error(&reply, &conn->owed_cmd, err);
		} else {
			upcie_server_reply_init(&reply, &conn->owed_cmd, sizeof(reply));
		}
		rc = upcie_server_out_send(srv, conn, &reply, NULL, 0);
		if (rc) {
			shutdown(conn->sock, SHUT_RDWR);
		}
		conn->owed = 0;
	}
	upcie_server_wake(srv);
	pthread_mutex_unlock(&srv->lock);

	return rc;
}

/**
 * Send a connection a notice, a command of the server's that wants no reply
 *
 * The notice goes out after what the connection's outbox holds. May be called
 * from any thread, and from inside a callback, as before the reply to the
 * command it answers. conn must be one whose release the domain has not seen.
 *
 * @param srv The server
 * @param conn The connection
 * @param msg The notice; its op, msg_id and nbytes are kept, and its flags
 *            become UPCIE_IPC_HDR_TYPE_COMMAND with UPCIE_IPC_HDR_FLAG_NO_REPLY
 * @param drop_at Drop the notice rather than queue it when the outbox holds
 *                this many messages, for a notice the domain may drop; 0
 *                never drops
 *
 * @return 0 when sent or queued, -EAGAIN when the notice was dropped,
 *         -EMSGSIZE when it is longer than agreed, -ENOTCONN when conn has
 *         ended, -ENOBUFS when the outbox would hold more than
 *         outbox_max_nbytes, which ends the connection, negative errno when
 *         sending failed, which ends it too
 */
static inline int
upcie_server_notice(struct upcie_server *srv, struct upcie_server_conn *conn,
		    struct upcie_ipc_hdr *msg, uint32_t drop_at)
{
	int locked, err;

	// Error-checking, so a callback, which holds the lock, gets EDEADLK
	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}

	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY;
	msg->error = 0;
	msg->nfds = 0;
	if ((conn->sock < 0) || conn->closing) {
		err = -ENOTCONN;
	} else if ((msg->nbytes < sizeof(*msg)) || (msg->nbytes > conn->msg_nbytes_max)) {
		err = -EMSGSIZE;
	} else {
		err = upcie_server_out_send(srv, conn, msg, NULL, drop_at);
		if (err && (err != -EAGAIN)) {
			shutdown(conn->sock, SHUT_RDWR);
		}
		upcie_server_wake(srv);
	}

	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return err;
}

/**
 * How much waits in a connection's outbox
 *
 * May be called from any thread, and from inside a callback.
 *
 * @param srv The server
 * @param conn The connection
 * @param nmsgs Set to the messages waiting
 * @param nbytes Set to their bytes
 *
 * @return 0 on success, negative errno when the lock fails
 */
static inline int
upcie_server_outbox(struct upcie_server *srv, struct upcie_server_conn *conn, uint32_t *nmsgs,
		    uint64_t *nbytes)
{
	int locked = pthread_mutex_lock(&srv->lock);

	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	*nmsgs = conn->nout;
	*nbytes = conn->out_nbytes;
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return 0;
}

/**
 * Map memory passed in UPCIE_IPC_OP_DMA_MAP into the IOAS of srv->iommufd
 *
 * The dma_map of struct upcie_server_aspace_ops that upcie_server_use_iommufd()
 * sets, with the server as arg. The IOAS holds the memory by the file, so the
 * descriptor may be closed after.
 */
static inline int
upcie_server_iommufd_dma_map(void *arg, int fd, const struct upcie_ipc_dma_map *cmd,
			     uint64_t *iova, uint64_t *desc_offset)
{
#ifdef UPCIE_HAVE_IOMMUFD
	struct upcie_server *srv = arg;
	uint32_t flags = 0;

	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) {
		return -EOPNOTSUPP;
	}
	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_READ) {
		flags |= IOMMU_IOAS_MAP_READABLE;
	}
	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) {
		flags |= IOMMU_IOAS_MAP_WRITEABLE;
	}
	if (!flags) {
		return -EINVAL;
	}
	if (srv->aspace.iova_policy == UPCIE_IPC_IOVA_POLICY_VA) {
		flags |= IOMMU_IOAS_MAP_FIXED_IOVA;
		*iova = cmd->address;
	}
	*desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;

	return iommufd_ioas_map_file(srv->iommufd, fd, cmd->offset, cmd->size, flags, iova);
#else
	(void)arg;
	(void)fd;
	(void)cmd;
	(void)iova;
	(void)desc_offset;

	return -ENOTSUP;
#endif
}

/**
 * Remove a mapping made by upcie_server_iommufd_dma_map()
 */
static inline int
upcie_server_iommufd_dma_unmap(void *arg, uint64_t iova, uint64_t size)
{
	struct upcie_server *srv = arg;

	return iommufd_ioas_unmap(srv->iommufd, iova, size);
}

/**
 * Serve the IOAS of an iommufd as the address space
 *
 * @param srv The server
 * @param iommufd An iommufd with an allocated IOAS, which the devices are attached to
 * @param iova_policy UPCIE_IPC_IOVA_POLICY_VA or UPCIE_IPC_IOVA_POLICY_ALLOC
 * @param pass_fd 1 to pass the iommufd to clients in UPCIE_IPC_OP_ATTACH, so
 *                they can map memory of their own and report it
 */
static inline void
upcie_server_use_iommufd(struct upcie_server *srv, struct iommufd *iommufd,
			 enum upcie_ipc_iova_policy iova_policy, int pass_fd)
{
	srv->iommufd = iommufd;
	srv->aspace.kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	srv->aspace.iova_policy = iova_policy;
	srv->aspace.ioas_id = iommufd->ioas_id;
	srv->aspace_fd = pass_fd ? iommufd->fd : -1;
	srv->ops = (struct upcie_server_aspace_ops){.dma_map = upcie_server_iommufd_dma_map,
						    .dma_unmap = upcie_server_iommufd_dma_unmap,
						    .arg = srv};
}

#endif /* __UPCIE_SERVER_H */
