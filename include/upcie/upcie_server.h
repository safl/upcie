// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The server of the uPCIe device server protocol
 *
 * Helpers for answering clients: who is connected, the reply to
 * UPCIE_IPC_OP_VERSION, replies and failures, and notices. On them, the
 * server base, struct upcie_server, answers the protocol's operations for a
 * server, keeps what each client holds and releases it when the client goes,
 * and hands the rest to the server's domain.
 *
 * @file upcie_server.h
 * @version 0.13.1
 */

#ifndef __UPCIE_SERVER_H
#define __UPCIE_SERVER_H

// The server passes a device's backend and an address space's kind on the wire as they are
UPCIE_STATIC_ASSERT(((int)UPCIE_BACKEND_VFIO_CDEV == (int)UPCIE_IPC_BACKEND_VFIO_CDEV) &&
			    ((int)UPCIE_BACKEND_VFIO_TYPE1 == (int)UPCIE_IPC_BACKEND_VFIO_TYPE1) &&
			    ((int)UPCIE_BACKEND_UIO == (int)UPCIE_IPC_BACKEND_UIO),
		    "enum upcie_backend")
UPCIE_STATIC_ASSERT(((int)UPCIE_ASPACE_KIND_NONE == (int)UPCIE_IPC_ASPACE_KIND_NONE) &&
			    ((int)UPCIE_ASPACE_KIND_IOMMUFD ==
			     (int)UPCIE_IPC_ASPACE_KIND_IOMMUFD) &&
			    ((int)UPCIE_ASPACE_KIND_TYPE1 == (int)UPCIE_IPC_ASPACE_KIND_TYPE1),
		    "enum upcie_aspace_kind")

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
 * Refuse a peer at its UPCIE_IPC_OP_VERSION, with a reason text
 *
 * The reply carries the server's version and limits, zeros elsewhere, and the
 * text after them. Close the connection after sending it.
 *
 * @param cmd The command
 * @param msg_nbytes_max The longest message the server accepts
 * @param fds_max The most descriptors the server accepts in a message
 * @param err The refusal, as -EACCES
 * @param text The reason, or NULL; a longer one is cut
 * @param reply The reply, with room for UPCIE_IPC_ERROR_TEXT_NBYTES after the
 *              structure; it may be cmd
 *
 * @return The reply's nbytes
 */
static inline uint32_t
upcie_server_version_refuse(const struct upcie_ipc_version *cmd, uint32_t msg_nbytes_max,
			    uint32_t fds_max, int err, const char *text,
			    struct upcie_ipc_version *reply)
{
	uint16_t minor = cmd->minor;
	size_t n = text ? strnlen(text, UPCIE_IPC_ERROR_TEXT_NBYTES - 1) : 0;
	uint8_t *after = (uint8_t *)reply + sizeof(*reply);

	upcie_server_reply_init(&reply->hdr, &cmd->hdr, sizeof(*reply));
	memset((uint8_t *)reply + sizeof(reply->hdr), 0, sizeof(*reply) - sizeof(reply->hdr));
	reply->major = UPCIE_IPC_VERSION_MAJOR;
	reply->minor = ((minor > UPCIE_IPC_VERSION_MINOR) || !UPCIE_IPC_VERSION_MAJOR)
			       ? UPCIE_IPC_VERSION_MINOR
			       : minor;
	reply->msg_nbytes_max = msg_nbytes_max;
	reply->fds_max = fds_max;
	reply->hdr.flags |= UPCIE_IPC_HDR_FLAG_ERROR;
	reply->hdr.error = (err < 0) ? (uint32_t)-err : (uint32_t)err;
	if (n) {
		memcpy(after, text, n);
		after[n] = '\0';
		reply->hdr.nbytes += (uint32_t)(n + 1);
	}

	return reply->hdr.nbytes;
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
 * @param domain_name The domain's name and version, as in "nvme 1"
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

	if ((major != UPCIE_IPC_VERSION_MAJOR) ||
	    (!UPCIE_IPC_VERSION_MAJOR && (minor != UPCIE_IPC_VERSION_MINOR))) {
		err = -EPROTONOSUPPORT;
		minor = UPCIE_IPC_VERSION_MINOR;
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
/** Descriptors the base keeps open for owners whose closes are at the server's bound */
#define UPCIE_SERVER_PARKED_MAX 1024
#define UPCIE_SERVER_DEVS_MAX 64   ///< Devices a server serves, a bit each in a client's devs
/** The most descriptors upcie_server_pollfds() fills */
#define UPCIE_SERVER_POLLFDS_MAX (2 + 2 * UPCIE_SERVER_DEVS_MAX + UPCIE_SERVER_CONNS_MAX)
#define UPCIE_SERVER_MAPS_MAX 1024 ///< The default of upcie_server.maps_max
#define UPCIE_SERVER_OUTBOX_NBYTES (64ULL << 20) ///< Default outbox_max_nbytes
#define UPCIE_SERVER_OUTBOX_READ_MAX 64          ///< Default outbox_read_max
#define UPCIE_SERVER_CHANNELS_MAX 32     ///< Channels of one client; each holds a descriptor
#define UPCIE_SERVER_WAKES_MAX 64        ///< Wake-ups upcie_server_channel_drain() takes at once
/** Descriptors a channel may not take: room to accept clients and receive one message */
#define UPCIE_SERVER_FDS_RESERVE (UPCIE_SERVER_CONNS_MAX + UPCIE_IPC_RECV_FDS_MAX + 16)
#define UPCIE_SERVER_RING_NSLOTS 256   ///< A ring's entries when the client leaves it to the server
#define UPCIE_SERVER_RING_NSLOTS_MAX 4096 ///< A ring's slots at most, unless the domain says
#define UPCIE_SERVER_ASPACES_MAX (UPCIE_SERVER_CONNS_MAX + 1) ///< One per client and the base's
#define UPCIE_SERVER_ASPACE_HEAP \
	0x1U ///< The address space holds the heap where its description says
/** The device's addresses in it reach the bus untranslated by an IOMMU, as a GPU's without one */
#define UPCIE_SERVER_ASPACE_UNTRANSLATED 0x2U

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
	/**
	 * A client in UPCIE_IPC_ARRANGEMENT_MEDIATED; refused unless the server
	 * sets pin_max_nbytes. Without an IOMMU the domain checks every address
	 * a request names against the client's regions
	 */
	UPCIE_SERVER_ADMIT_MEDIATED = 3,
};

/** In the region state of a mapping: requests may name it */
#define UPCIE_SERVER_REGION_VALID (1ULL << 31)
/** In the region state of a mapping: the requests that hold it */
#define UPCIE_SERVER_REGION_HELD_MASK (UPCIE_SERVER_REGION_VALID - 1)

struct upcie_server;
struct upcie_server_channel;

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
	uint8_t aspaces[UPCIE_SERVER_DEVS_MAX]; ///< Each attachment's address space
	uint32_t msg_nbytes_max; ///< Agreed in UPCIE_IPC_OP_VERSION
	uint32_t fds_max;        ///< Agreed in UPCIE_IPC_OP_VERSION
	int observer;            ///< An observer, as admitted or as it asked
	int sees_all;            ///< Admitted as an observer: the status hides nothing from it
	int mediated;            ///< In UPCIE_IPC_ARRANGEMENT_MEDIATED
	int arranged;            ///< Its first UPCIE_IPC_OP_ATTACH fixed the arrangement
	int version_done;        ///< UPCIE_IPC_OP_VERSION succeeded
	void *domain; ///< The domain's state for the connection; the base clears it after released
	int owed;     ///< A callback returned -EINPROGRESS, and the domain owes the answer
	int closing;  ///< The owed answer is the end of a release
	struct upcie_ipc_hdr owed_cmd;     ///< The header of the command owed an answer
	struct upcie_server_channel *owed_channel; ///< Freed with the owed answer to its destroy
	struct upcie_server_map *maps;             ///< nmaps of them
	uint32_t nmaps; ///< The server's maps_max when the client was admitted; 0 for an observer
	uint32_t maps_hi; ///< One past the highest slot of maps ever used; the slots from it are
			  ///< unused
	struct upcie_server_channel *channels[UPCIE_SERVER_CHANNELS_MAX]; ///< NULL when free
	int kept; ///< Ended, but its channels and mappings are kept, and the slot with them
	int stranded; ///< Kept until the server ends: its release failed and no stop took
	struct upcie_server_out *out_head; ///< The outbox, oldest first; NULL when empty
	struct upcie_server_out *out_tail; ///< Its newest
	uint32_t nout;                     ///< Messages in it
	uint64_t out_nbytes;               ///< Their bytes
	/** The reason text of the command failing now; see upcie_server_error_text() */
	char error_text[UPCIE_IPC_ERROR_TEXT_NBYTES];
};

/**
 * Give the command a callback is failing a reason text for a person to read
 *
 * Called from the callback before it returns a negative errno, or before
 * upcie_server_done() or upcie_server_send() fail a command it owed. The base
 * sends the text with the failed reply. A text that does not fit is cut.
 */
static inline void
upcie_server_error_text(struct upcie_server_conn *conn, const char *text)
{
	size_t n = strnlen(text, sizeof(conn->error_text) - 1);

	memcpy(conn->error_text, text, n);
	conn->error_text[n] = '\0';
}

/**
 * Append the connection's reason text, if any, to a failed reply, and forget it
 *
 * @param conn The connection whose command failed
 * @param reply The failed reply
 * @param room The bytes reply may hold, its header included
 */
static inline void
upcie_server_error_text_put(struct upcie_server_conn *conn, struct upcie_ipc_hdr *reply,
			    size_t room)
{
	size_t n = strnlen(conn->error_text, sizeof(conn->error_text) - 1);

	if (n && (reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) &&
	    (reply->nbytes + n + 1 <= room) && (reply->nbytes + n + 1 <= conn->msg_nbytes_max)) {
		memcpy((uint8_t *)reply + reply->nbytes, conn->error_text, n);
		((uint8_t *)reply)[reply->nbytes + n] = '\0';
		reply->nbytes += (uint32_t)(n + 1);
	}
	conn->error_text[0] = '\0';
}

/**
 * A mapping, a heap allocation or memory of the domain's, kept for a client
 *
 * Each is a region, a mapping the client reported too, and is named by its
 * handle: the generation in region_state and its slot. region_state holds the
 * generation in bits 32 to 63, UPCIE_SERVER_REGION_VALID, and the holds on
 * the region, and is accessed atomically, since the domain holds a region
 * while the thread that steps unmaps it. The generation outlives the slot's
 * uses, so that no handle is given twice.
 */
struct upcie_server_map {
	struct upcie_ipc_status_map status; ///< As the status lists it
	uint64_t heap_offset;               ///< UPCIE_IPC_MAP_KIND_HEAP: offset in the heap
	uint64_t desc_offset; ///< Its description in the heap, or UPCIE_IPC_DMA_MAP_NO_DESC
	int reported;                       ///< Made by the client, from UPCIE_IPC_OP_MAP_REPORT
	int used;                           ///< 0 when the slot is free
	uint64_t region_state;
	uint32_t region_access; ///< Its UPCIE_IPC_DMA_MAP_FLAG_READ and UPCIE_IPC_DMA_MAP_FLAG_WRITE
	uint32_t dev_index;     ///< A mapping: the device its command named
	uint64_t cookie;        ///< A mapping made by dma_map: what dma_map set, for dma_unmap
	/** A heap allocation in a heap without an IOMMU: the heap's dmamem, whose table the
	 * server holds in memory no client maps */
	struct dmamem *lut;
	/** A report by physical addresses: one per page, in memory no client maps; NULL otherwise
	 */
	uint64_t *pages;
	uint32_t page_shift; ///< With pages: log2 of the bytes each address covers
};

/**
 * A channel of a client: its rings, in memory the server shares with it
 *
 * The base creates and frees it, and the domain takes requests and places
 * completions with upcie_server_channel_take(), upcie_server_channel_complete()
 * and upcie_server_channel_publish(), from one thread at a time, without the
 * base's lock; the taker waits on upcie_server_channel_wake_fd() and takes the
 * client's wake-ups with upcie_server_channel_drain(). The fields under "the
 * taker's" belong to that thread. The server keeps its own indices there and
 * never reads them back from the channel's memory, which the client can write.
 */
struct upcie_server_channel {
	struct upcie_server *srv;
	struct upcie_server_conn *conn;
	uint32_t id;        ///< The client's name for it: its slot in the client's channels, plus 1
	uint32_t dev_index; ///< The device it was created for
	int memfd;          ///< The channel's memory until the reply passed it, then -1
	void *mem;          ///< Mapped shared
	uint64_t mem_nbytes;
	struct upcie_ring *sq; ///< The submission ring, the client its producer
	struct upcie_ring *cq; ///< The completion ring, the server its producer
	uint8_t *sq_slots;
	uint8_t *cq_slots;
	uint32_t sq_nslots;
	uint32_t cq_nslots;
	uint32_t sq_slot_nbytes;
	uint32_t cq_slot_nbytes;
	uint32_t sq_entry_slots_max;
	void *domain; ///< The domain's state for the channel; the base does not touch it
	int wake_fd;   ///< The server's end of the channel's wake socket
	int wake_peer; ///< The client's end until the reply passed it, then -1

	// The taker's
	uint64_t sq_head;      ///< Slots taken from the submission ring
	uint64_t cq_tail;      ///< Completions placed, published or not
	uint64_t cq_published; ///< Completions published
	uint32_t inflight;     ///< Requests taken and not yet completed
};

/**
 * A device the server serves, as the server opened it
 */
struct upcie_server_dev {
	struct upcie_ipc_status_dev status;  ///< As the status lists it
	struct vfio_device_info info;        ///< The reply to UPCIE_IPC_OP_DEVICE_GET_INFO
	struct upcie_ipc_device_props props; ///< Its first capability; the base fills hdr
	struct upcie_device *device;         ///< From upcie_server_dev_add(); NULL otherwise
	int req_fd; ///< With device: signalled by vfio-pci's request interrupt, or -1
	int err_fd; ///< With device: signalled by vfio-pci's error interrupt, or -1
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
	 * Map fd as cmd says, for the device cmd->hdr.dev_index names, into
	 * aspace, the index in srv->aspaces of the client's attachment,
	 * choosing the IOVA by policy, which is the address space's, or
	 * UPCIE_IPC_IOVA_POLICY_ALLOC for a mediated client and with
	 * UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA; set *iova unless policy is
	 * UPCIE_IPC_IOVA_POLICY_VA, and *desc_offset, and *cookie to what
	 * dma_unmap needs to tell this mapping from another of the same range,
	 * as for one dma-buf mapped for two devices; return 0 or a negative
	 * errno, -EINVAL for an IOVA the address space does not allow, as
	 * iommufd answers for one in a reserved range
	 */
	int (*dma_map)(void *arg, int fd, const struct upcie_ipc_dma_map *cmd, uint8_t aspace,
		       enum upcie_ipc_iova_policy policy, uint64_t *iova, uint64_t *desc_offset,
		       uint64_t *cookie);
	/**
	 * Remove a mapping: one dma_map made, with its cookie, or one the client
	 * made itself through the passed address space and reported, which
	 * map->reported tells and which has no cookie; return 0 or a negative
	 * errno
	 */
	int (*dma_unmap)(void *arg, const struct upcie_server_map *map);
	void *arg; ///< Passed to both
	/**
	 * 1 when the device cannot lose a page of a client's memfd before
	 * dma_unmap: dma_map holds a long-term pin on every page it gives the
	 * device, as pin_user_pages() with FOLL_LONGTERM, or the device reaches
	 * the memory only through the server's own mapping, as a device emulated
	 * in software does. In an address space of UPCIE_IPC_ASPACE_KIND_NONE,
	 * or one with UPCIE_SERVER_ASPACE_UNTRANSLATED, the base maps a
	 * mediated client's memfd only then, since the client can free an
	 * unpinned page by punching a hole in the memfd, and the kernel can move
	 * one, while the device keeps its physical address
	 */
	int holds_pages;
};

/**
 * The server's domain, which the base hands what is not the protocol's
 *
 * The callbacks run on the thread that calls upcie_server_step(), with the
 * base's lock held. What finishes a release, stop, heap_free, released and the
 * mapper's dma_unmap, also runs on a thread that calls upcie_server_done() or
 * upcie_server_reclaim(), with the lock held. handle, region_info, reset,
 * channel_close and release may return -EINPROGRESS to answer
 * later from another thread, with upcie_server_send()
 * or upcie_server_done(); until then the base reads nothing more from that
 * connection and frees nothing of it. A callback must not call those two
 * itself, nor wait for a thread that does.
 */
/** The domain's stop stopped all of the device's DMA */
#define UPCIE_SERVER_STOPPED 1

struct upcie_server_domain {
	const char *name; ///< As in "nvme 1", sent in reply to UPCIE_IPC_OP_VERSION
	void *arg;        ///< Passed to every callback

	/**
	 * 1 when an observer's UPCIE_IPC_OP_DOMAIN goes to handle, which then
	 * answers what an observer may not send, by conn->observer, with
	 * -EPERM; release is then called for observers too, as for one that
	 * subscribed to the domain's notices
	 */
	int observable;

	/**
	 * Answer UPCIE_IPC_OP_DOMAIN: msg holds the command, buf_nbytes long;
	 * write the reply's payload after the header and return the reply's
	 * nbytes, or a negative errno. Keep a received descriptor by setting
	 * its slot in fds to -1; the base closes the rest. Descriptors put in
	 * reply_fds are sent and not closed. For a command with
	 * UPCIE_IPC_HDR_FLAG_NO_REPLY in msg->flags nothing is sent, and a
	 * negative errno ends the connection; a domain that reports such a
	 * failure in a notice returns 0. A command that acts on a device names
	 * it in msg->dev_index; check it with upcie_server_dev_check()
	 */
	int (*handle)(void *arg, struct upcie_server_conn *conn, struct upcie_ipc_hdr *msg,
		      size_t buf_nbytes, int *fds, uint32_t nfds, int *reply_fds,
		      uint32_t *reply_nfds);

	/**
	 * Allocate from the server's heap for UPCIE_IPC_OP_HEAP_ALLOC: nbytes,
	 * aligned to align, which is 0 for the domain's own alignment. Set
	 * *offset and *alloc_nbytes, what the allocation took, and return 0 or a
	 * negative errno. NULL allocates from heap with the base's allocator.
	 * Set it and heap_free together. Both are called with the server's lock
	 * held. A domain that allocates from the heap for itself takes the same
	 * lock, so that one lock guards the heap, or guards the heap with a lock
	 * of its own, taken inside the server's lock, and sets heap_used
	 */
	int (*heap_alloc)(void *arg, struct upcie_server_conn *conn, uint64_t nbytes,
			  uint64_t align, uint64_t *offset, uint64_t *alloc_nbytes);
	/** Free what heap_alloc gave, at offset */
	void (*heap_free)(void *arg, struct upcie_server_conn *conn, uint64_t offset);
	/**
	 * Return the bytes allocated from the heap, for UPCIE_IPC_OP_STATUS,
	 * called with the server's lock held. NULL counts dmamem_heap_used() of
	 * heap under the server's lock alone; a domain that guards the heap with
	 * a lock of its own sets it and counts under that lock
	 */
	uint64_t (*heap_used)(void *arg);

	/**
	 * Fill a region's information, info_nbytes of room, as
	 * VFIO_DEVICE_GET_REGION_INFO; return the bytes of info filled, or a
	 * negative errno; set *fd to the region's descriptor, which is sent
	 * and not closed, or -1. When NULL, the base answers with
	 * upcie_device_region_info() for a device of upcie_server_dev_add()
	 */
	int (*region_info)(void *arg, uint32_t dev_index, struct vfio_region_info *info,
			   size_t info_nbytes, int *fd);

	/**
	 * Export nbytes at offset of region index of a device as a dma-buf, for
	 * UPCIE_IPC_OP_DEVICE_REGION_EXPORT; return 0 with *fd set to the
	 * dma-buf, which the base closes once the reply is sent, or a negative
	 * errno, -EACCES for a range the domain does not export to the client.
	 * upcie_device_region_export() exports from a device of
	 * upcie_server_dev_add(). When NULL, the base answers EOPNOTSUPP
	 */
	int (*region_export)(void *arg, struct upcie_server_conn *conn, uint32_t dev_index,
			     uint32_t index, uint64_t offset, uint64_t nbytes, int *fd);

	/**
	 * Reset a device; 0 or a negative errno. When NULL, the base resets a
	 * device of upcie_server_dev_add() with upcie_device_reset()
	 */
	int (*reset)(void *arg, uint32_t dev_index);

	/**
	 * The kernel asked for a device of upcie_server_dev_add() back, by
	 * vfio-pci's request interrupt, as for an unbind or a surprise removal,
	 * and its unbind waits until the device is closed: stop the device's
	 * DMA, fail what it held of every client, remove it with
	 * upcie_server_dev_remove() and close it. It runs on the thread of
	 * upcie_server_step() and under the base's lock, so it may hand the
	 * work to a thread of its own. vfio-pci repeats the request every 10
	 * seconds until the device is closed, and the base calls dev_request
	 * for each, so it must do nothing new for a device whose removal it
	 * already started. Set it before upcie_server_dev_add(),
	 * which arms the request interrupt only when it is set; without it, an
	 * unbind waits until the server closes the device of its own accord.
	 */
	void (*dev_request)(void *arg, uint32_t dev_index, struct upcie_device *device);

	/**
	 * An error was reported for a device of upcie_server_dev_add(), by
	 * vfio-pci's error interrupt, as AER and DPC report one, and the base
	 * marked it failed with upcie_server_dev_fail(); on the thread of
	 * upcie_server_step() and under the base's lock. May be NULL.
	 */
	void (*dev_error)(void *arg, uint32_t dev_index);

	/**
	 * Make a device reach none of a client's memory, for a client that went
	 * while regions of it are still held, or whose release failed, after
	 * release: return 0 when the
	 * device no longer reaches the client's memory and goes on serving the
	 * other clients, as when the domain aborted only that client's queues,
	 * UPCIE_SERVER_STOPPED when the domain stopped all of the device's DMA,
	 * as by a function reset, or a negative errno. The base then frees the
	 * client's memory. NULL, or an errno, has the base clear Bus Master
	 * Enable in the device's configuration space; after that, or after
	 * UPCIE_SERVER_STOPPED, the device is failed until a reset. It runs on
	 * the thread that ends the release, which after release returned
	 * -EINPROGRESS is the caller of upcie_server_done(), and after release
	 * for the same conn, so what it needs of the connection must outlive
	 * release. It runs for every device of the client, on that one thread
	 * and under the base's lock, so it must not wait for a thread of another
	 * device; it returns an errno for a device it cannot stop from there
	 */
	int (*stop)(void *arg, struct upcie_server_conn *conn, uint32_t dev_index);

	/**
	 * Called when a client goes, before the base removes its mappings,
	 * frees its heap memory and frees its channels, so the domain can stop
	 * the device using them, put the regions it holds, free the memory it
	 * entered and stop using the channels. A region the domain still holds,
	 * as under a queue whose deletion failed, keeps every mapping of the
	 * client in place. A domain without released frees what conn->domain
	 * points to here. Return 0; a negative errno when a device may still
	 * reach the client's memory, as after a failed delete of a queue in heap
	 * memory, for which the base calls stop as for a held region; or
	 * -EINPROGRESS and finish with upcie_server_done(), whose err works the same. A domain
	 * that waits for a thread that takes the base's lock, as upcie_server_done() does, returns
	 * -EINPROGRESS
	 */
	int (*release)(void *arg, struct upcie_server_conn *conn);

	/**
	 * Called once the base has removed a gone client's mappings, freed its
	 * heap memory and forgotten its regions, after release, or after
	 * upcie_server_reclaim() for a client whose regions were held. The
	 * domain removes here the address spaces it gave the client with
	 * upcie_server_conn_aspace(), which it keeps valid, with the device's
	 * translation behind them, until then, since the base's dma_unmap still
	 * names them, and frees what conn->domain points to, which the base
	 * clears after. Runs with the base's lock held, on the thread that steps
	 * or that calls upcie_server_done() or upcie_server_reclaim(). NULL for
	 * none
	 */
	void (*released)(void *arg, struct upcie_server_conn *conn);

	/**
	 * Called for the first UPCIE_IPC_OP_ATTACH of a device by a client that
	 * the base would answer with success, before it changes anything of the
	 * client's; arrangement is
	 * the one the client would have. Return 0, or a negative errno, as
	 * -EBUSY or -EDQUOT, with which the base answers. NULL accepts every
	 * attachment
	 */
	int (*attach)(void *arg, struct upcie_server_conn *conn, uint32_t dev_index,
		      uint8_t arrangement);

	/**
	 * Called for UPCIE_IPC_OP_DETACH of a device by a client that has no
	 * channel on it, before the base ends the attachment; undo what attach
	 * did. Return 0, or a negative errno, as -EBUSY while the client holds
	 * something of the domain's on the device, and the attachment stays.
	 * NULL ends every attachment
	 */
	int (*detach)(void *arg, struct upcie_server_conn *conn, uint32_t dev_index);

	/**
	 * A slot of a channel's submission ring, a power of two of at least
	 * UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN; 0 when the domain takes no requests
	 */
	uint32_t sq_slot_nbytes;
	uint32_t cq_slot_nbytes;     ///< A slot of the completion ring, and a completion, likewise
	uint32_t sq_entry_slots_max; ///< The most slots a request may take; 0 for 1
	/** The most slots of a ring, a power of two; 0 for UPCIE_SERVER_RING_NSLOTS_MAX */
	uint32_t ring_nslots_max;

	/**
	 * A channel was created; start taking from it. msg holds the reply's
	 * structure, and after it the domain's payload of the command,
	 * msg->hdr.nbytes - sizeof(*msg) bytes long; write the reply's payload
	 * there, at most room bytes, and return its length, or a negative
	 * errno, and the base frees the channel. A domain that takes no payload
	 * returns -EINVAL for one. A domain that completes the channel's
	 * requests in the order of their submission sets
	 * UPCIE_IPC_CHANNEL_FLAG_IN_ORDER in msg->flags, which is zero at the
	 * call; the base does not check the order
	 */
	int (*channel_open)(void *arg, struct upcie_server_channel *ch,
			    struct upcie_ipc_channel_info *msg, size_t room);

	/**
	 * The client destroys a channel: stop taking from it and finish what
	 * the device holds of it; return 0 when done, or -EINPROGRESS and call
	 * upcie_server_done() when done, after which the base frees it. The
	 * domain either waits for the device or aborts what the device holds.
	 * It completes an aborted request with error ECANCELED, and only once
	 * the device no longer reaches the request's regions and
	 * upcie_server_region_put() has let go of them
	 */
	int (*channel_close)(void *arg, struct upcie_server_channel *ch);

	/**
	 * Write the domain's blob of the status, nbytes of room, at least
	 * status_nbytes when the message has that much; return its bytes, or a
	 * negative errno
	 */
	int (*status)(void *arg, void *buf, size_t nbytes);

	/** The most bytes status writes, which the base keeps from the map entries */
	uint32_t status_nbytes;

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
 * The server adds its devices with upcie_server_dev_add(), or sets ndevs and
 * devs itself before the first step, and adds and removes devices at any time
 * with upcie_server_dev_add() and upcie_server_dev_remove(). It sets its address space in
 * aspaces[0] with upcie_server_use_aspace(), or aspace_fd and ops itself, sets heap,
 * heap_desc_offset, domain and admit, and adds address spaces with
 * upcie_server_aspace_add(), after
 * upcie_server_init() and before the first step. upcie_server_send(),
 * upcie_server_done(), upcie_server_notice(), upcie_server_outbox(),
 * upcie_server_reclaim(), upcie_server_dev_add(), upcie_server_dev_remove(),
 * upcie_server_dev_fail(), upcie_server_dev_recovered() and
 * upcie_server_dev_find() may be called from any thread; every other function
 * from the thread that steps.
 */
struct upcie_server {
	/**
	 * Close a descriptor a peer sent, or a connection's socket, on a thread
	 * that serves no client, without waiting; NULL closes it on the thread
	 * that steps. close() waits on the peer for a file of a FUSE file system
	 * the peer serves, without bound when the peer never answers. A server
	 * that waits on the thread that steps serves no client meanwhile, and a
	 * close that waits holds back every close queued behind it, so the
	 * server queues the closes of each owner, the uid of the peer that sent
	 * the descriptor, apart from other owners' and bounds what waits per
	 * owner. The base starts no thread, so the server brings its own, and
	 * sets this after upcie_server_init().
	 */
	void (*fd_close)(void *arg, int fd, uid_t owner);

	/**
	 * 1 when the closes of owner that wait are at the server's bound; the
	 * base then reads no connection of owner, keeps what owner closes
	 * instead of calling fd_close, up to UPCIE_SERVER_PARKED_MAX, and
	 * accepts no connection while that could fill. The server calls
	 * upcie_server_wake() when one of owner's closes is done. NULL for no
	 * bound
	 */
	int (*fd_close_full)(void *arg, uid_t owner);
	void *fd_close_arg; ///< Passed to fd_close and fd_close_full
	/**
	 * The most descriptors fd_close holds at once, queued or closing, across
	 * owners; 0 when fd_close is NULL. A channel is created only while the
	 * process has room for these besides the parked ones and
	 * UPCIE_SERVER_FDS_RESERVE
	 */
	uint32_t fd_close_max;

	/**
	 * Where the base finds a device's configuration space, as
	 * "<pci_sysfs>/<bdf>/config", to clear Bus Master Enable when the
	 * domain cannot stop the device; NULL for /sys/bus/pci/devices
	 */
	const char *pci_sysfs;

	int sock;                   ///< The listening socket, -1 when there is none
	char path[108];             ///< Where it listens
	dev_t path_dev;             ///< st_dev of the socket at path, to unlink only its own
	ino_t path_ino;             ///< st_ino of the socket at path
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

	/**
	 * kind, iova_policy, ioas_id; the base counts the rest; kind 0 for an
	 * index not in use. Devices are in aspaces[0] unless
	 * upcie_server_dev_aspace() says otherwise, and an attachment is in its
	 * device's unless the domain says otherwise; aspace_fd and the iommufd
	 * are those of aspaces[0]
	 */
	struct upcie_ipc_status_aspace aspaces[UPCIE_SERVER_ASPACES_MAX];
	uint8_t aspace_flags[UPCIE_SERVER_ASPACES_MAX]; ///< UPCIE_SERVER_ASPACE_*
	uint32_t naspaces;                              ///< One past the highest index in use
	int aspace_fd;             ///< Passed in ATTACH to clients of aspaces[0] when >= 0
	struct iommufd *iommufd;   ///< Set by upcie_server_use_iommufd()
	struct vfio_container *container; ///< Set by upcie_server_use_aspace() for type1
	struct dmamem_heap *heap;  ///< Shared with clients, NULL for none
	uint64_t heap_desc_offset; ///< The heap's description, in the heap
	struct upcie_server_aspace_ops ops; ///< NULL dma_map refuses UPCIE_IPC_OP_DMA_MAP
	struct upcie_server_domain domain;
	/**
	 * Bytes a client may map with UPCIE_IPC_OP_DMA_MAP; 0 for no limit,
	 * which refuses UPCIE_SERVER_ADMIT_MEDIATED
	 */
	uint64_t pin_max_nbytes;
	/**
	 * Regions one client may have: its mappings, heap allocations and domain
	 * memory together; UPCIE_SERVER_MAPS_MAX by default. A change applies to
	 * clients admitted after it
	 */
	uint32_t maps_max;

	/**
	 * Decide what a peer is, from its credentials; NULL admits the
	 * server's own uid as a client and refuses every other
	 */
	enum upcie_server_admit (*admit)(void *arg, const struct ucred *cred);
	void *admit_arg; ///< Passed to admit

	struct upcie_server_conn conns[UPCIE_SERVER_CONNS_MAX];
	pthread_mutex_t lock; ///< Held by a step, and by an answer from another thread
	int wake[2];          ///< A pipe; an answer from another thread wakes the poll with it
	struct {
		int fd;
		uid_t owner;
	} parked[UPCIE_SERVER_PARKED_MAX]; ///< Kept from fd_close while their owner is at its bound
	uint32_t nparked;
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX] __attribute__((aligned(8))); ///< Holds a message, so aligned as one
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
	srv->maps_max = UPCIE_SERVER_MAPS_MAX;
	srv->started_s = (uint64_t)time(NULL);
	srv->client_id_next = 1;
	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_NONE;
	srv->aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
	srv->naspaces = 1;
	srv->aspace_flags[0] = UPCIE_SERVER_ASPACE_HEAP;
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
 * Close a descriptor a peer sent, or a connection's socket, with fd_close when
 * the server has one
 *
 * A socket stops lingering first, which reaches no file system and fails with
 * ENOTSOCK for anything else, so that only a FUSE file can make the close wait.
 */
static inline void
upcie_server_fd_close(struct upcie_server *srv, int fd, uid_t owner)
{
	const struct linger off = {0};

	setsockopt(fd, SOL_SOCKET, SO_LINGER, &off, sizeof(off));
	// The server bounds what waits per owner, so the base keeps what the
	// owner closes past its bound, as from connections it keeps opening
	if (srv->fd_close_full && (srv->nparked < UPCIE_SERVER_PARKED_MAX) &&
	    srv->fd_close_full(srv->fd_close_arg, owner)) {
		srv->parked[srv->nparked].fd = fd;
		srv->parked[srv->nparked].owner = owner;
		srv->nparked += 1;
		return;
	}
	if (srv->fd_close) {
		srv->fd_close(srv->fd_close_arg, fd, owner);
	} else {
		close(fd);
	}
}

/**
 * Hand fd_close what the base kept of owners now below their bound; with all,
 * everything it kept, as when the server ends
 */
static inline void
upcie_server_parked_close(struct upcie_server *srv, int all)
{
	uint32_t kept = 0;

	for (uint32_t i = 0; i < srv->nparked; ++i) {
		int fd = srv->parked[i].fd;
		uid_t owner = srv->parked[i].owner;

		if (!all && srv->fd_close_full(srv->fd_close_arg, owner)) {
			srv->parked[kept++] = srv->parked[i];
			continue;
		}
		if (srv->fd_close) {
			srv->fd_close(srv->fd_close_arg, fd, owner);
		} else {
			close(fd);
		}
	}
	srv->nparked = kept;
}

/**
 * Whether the base takes more from peers, a connection or a message: not
 * while what it keeps of owners at their bound could fill with the
 * descriptors of one message and the socket of every connection, since
 * closing a peer's socket can wait as closing what the peer sent can
 */
static inline int
upcie_server_parking_room(const struct upcie_server *srv)
{
	return srv->nparked + UPCIE_SERVER_CONNS_MAX + UPCIE_IPC_RECV_FDS_MAX <
	       UPCIE_SERVER_PARKED_MAX;
}

/**
 * Whether the closes of the connection's owner are at the server's bound, so
 * that the base reads nothing more from it
 */
static inline int
upcie_server_closes_full(const struct upcie_server *srv, const struct upcie_server_conn *conn)
{
	return srv->fd_close_full && srv->fd_close_full(srv->fd_close_arg, conn->cred.uid);
}

/**
 * Close descriptors a peer sent with upcie_server_fd_close(), and forget them;
 * a descriptor of -1 was taken and is skipped
 */
static inline void
upcie_server_fds_close(struct upcie_server *srv, uid_t owner, int *fds, uint32_t *nfds)
{
	for (uint32_t i = 0; i < *nfds; ++i) {
		if (fds[i] >= 0) {
			upcie_server_fd_close(srv, fds[i], owner);
		}
	}
	*nfds = 0;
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
 * Seal the heap's memfd against a change of its size and of its seals, as
 * before UPCIE_IPC_OP_ATTACH passes it to a client, which could otherwise
 * shrink it under the server and every other client
 *
 * @return 0 when the memfd has F_SEAL_SHRINK, F_SEAL_GROW and F_SEAL_SEAL,
 *         negative errno as fcntl(), -EPERM for a memfd made without
 *         MFD_ALLOW_SEALING or sealed without them
 */
static inline int
upcie_server_heap_seal(struct upcie_server *srv)
{
	const int want = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	int seals = fcntl(srv->heap->dmem->fd, F_GET_SEALS);

	if (seals < 0) {
		return -errno;
	}
	if ((seals & want) == want) {
		return 0;
	}
	if (seals & F_SEAL_SEAL) {
		return -EPERM;
	}
	if (fcntl(srv->heap->dmem->fd, F_ADD_SEALS, want & ~seals)) {
		return -errno;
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

static inline int
upcie_server_heap_alloc(struct upcie_server *srv, struct upcie_server_conn *conn, uint64_t nbytes,
			uint64_t align, uint64_t *offset, uint64_t *alloc_nbytes)
{
	size_t at = 0;
	int err;

	if (srv->domain.heap_alloc && !srv->domain.heap_free) {
		return -ENOSYS;
	}
	if (srv->domain.heap_alloc) {
		err = srv->domain.heap_alloc(srv->domain.arg, conn, nbytes, align, offset,
					     alloc_nbytes);
		if (!err && ((*offset >= srv->heap->dmem->size) ||
			     (align && (*offset & (align - 1))) || (*alloc_nbytes < nbytes) ||
			     (*alloc_nbytes > srv->heap->dmem->size - *offset))) {
			srv->domain.heap_free(srv->domain.arg, conn, *offset);
			return -EIO;
		}
		return err;
	}
	err = dmamem_heap_alloc_aligned(srv->heap, nbytes, align ? align : srv->heap->alignment,
					&at);
	if (err) {
		return err;
	}
	*offset = at;
	*alloc_nbytes = ((nbytes + srv->heap->alignment - 1) / srv->heap->alignment) *
			srv->heap->alignment;

	return 0;
}

static inline void
upcie_server_heap_free(struct upcie_server *srv, struct upcie_server_conn *conn, uint64_t offset)
{
	if (srv->domain.heap_alloc) {
		srv->domain.heap_free(srv->domain.arg, conn, offset);
		return;
	}
	dmamem_heap_free(srv->heap, offset);
}

static inline struct upcie_server_map *
upcie_server_map_add(struct upcie_server_conn *conn, uint8_t kind, uint64_t iova,
		     uint64_t nbytes)
{
	for (uint32_t i = 0; i < conn->nmaps; ++i) {
		struct upcie_server_map *map = &conn->maps[i];
		uint64_t state = __atomic_load_n(&map->region_state, __ATOMIC_ACQUIRE);

		if (map->used || ((state >> 32) == UINT32_MAX)) {
			continue;
		}
		memset(map, 0, sizeof(*map));
		map->region_state = state;
		map->desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;
		map->used = 1;
		conn->maps_hi = (i >= conn->maps_hi) ? i + 1 : conn->maps_hi;
		map->status.client = conn->id;
		map->status.kind = kind;
		map->status.iova = iova;
		map->status.nbytes = nbytes;

		return map;
	}

	return NULL;
}

/**
 * Forget a mapping's slot, and the physical addresses a report gave
 */
static inline void
upcie_server_map_clear(struct upcie_server_map *map)
{
	free(map->pages);
	map->pages = NULL;
	map->used = 0;
}

/**
 * Whether a range of an address space overlaps a mapping the server knows of
 * there: its heap, and the mappings, allocations and domain memory of every
 * client
 */
static inline int
upcie_server_map_overlaps(const struct upcie_server *srv, uint8_t aspace, uint64_t iova,
			  uint64_t nbytes)
{
	if ((srv->aspace_flags[aspace] & UPCIE_SERVER_ASPACE_HEAP) && srv->heap &&
	    (srv->heap->dmem->translator == DMAMEM_XLATE_ARITHMETIC) &&
	    (iova < srv->heap->dmem->base_iova + srv->heap->dmem->size) &&
	    (srv->heap->dmem->base_iova < iova + nbytes)) {
		return 1;
	}
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		const struct upcie_server_map *maps = srv->conns[c].maps;

		for (uint32_t i = 0; maps && (i < srv->conns[c].maps_hi); ++i) {
			const struct upcie_server_map *map = &maps[i];

			// A report by physical addresses holds no range of an IOVA
			if (map->used && !map->pages && (map->status.aspace == aspace) &&
			    (iova < map->status.iova + map->status.nbytes) &&
			    (map->status.iova < iova + nbytes)) {
				return 1;
			}
		}
	}

	return 0;
}

/**
 * Let requests and the domain name a mapping, whose status is complete, and
 * return its handle
 */
static inline uint64_t
upcie_server_region_set(struct upcie_server_conn *conn, struct upcie_server_map *map,
			uint32_t flags)
{
	uint64_t gen = (__atomic_load_n(&map->region_state, __ATOMIC_ACQUIRE) >> 32) + 1;

	map->region_access = flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
	__atomic_store_n(&map->region_state, (gen << 32) | UPCIE_SERVER_REGION_VALID,
			 __ATOMIC_RELEASE);

	return (gen << 32) | (uint64_t)(map - conn->maps);
}

/**
 * Hold the region a request names, and give the address of its range
 *
 * Called by the domain's taker, without the base's lock, for each range a
 * request names, on a copy of the request; and by the domain for memory the
 * device uses outside requests, as under a queue it created for the client. A
 * held region cannot be unmapped or freed until upcie_server_region_put(),
 * and its memory outlives the client's connection.
 *
 * @param conn The client
 * @param buf The range, as the request names it
 * @param access UPCIE_IPC_DMA_MAP_FLAG_WRITE when the device writes the range,
 *               UPCIE_IPC_DMA_MAP_FLAG_READ when it reads it, or both
 * @param iova Set to the range's address in the address space, when the
 *             mapping is contiguous there; when (*held)->desc_offset is not
 *             UPCIE_IPC_DMA_MAP_NO_DESC, the domain translates the range
 *             itself. A heap allocation in a heap without an IOMMU is
 *             translated from the server's own table of the heap's addresses,
 *             and a report by physical addresses from the addresses it gave
 * @param held Set to the region held, for upcie_server_region_put(); for a
 *             mapping, (*held)->dev_index names the device it was made for,
 *             which a domain whose devices do not share the address space
 *             checks
 *
 * @return 0 on success, with the region held; -ESTALE when the handle names no
 *         current mapping of the client, -EFAULT when the range is empty,
 *         lies outside the mapping or wraps around, -EACCES when the mapping
 *         does not allow the access, -EOPNOTSUPP when the range lies in a
 *         heap without an IOMMU, or in a report by physical addresses, and
 *         the device does not reach it at one address; on error nothing is
 *         held
 */
static inline int
upcie_server_region_get(struct upcie_server_conn *conn, const struct upcie_ipc_ring_buf *buf,
			uint32_t access, uint64_t *iova, struct upcie_server_map **held)
{
	uint64_t index = buf->region & UINT32_MAX, gen = buf->region >> 32;
	struct upcie_server_map *map;
	uint64_t state;

	if (!conn->maps || (index >= conn->nmaps)) {
		return -ESTALE;
	}
	map = &conn->maps[index];

	state = __atomic_load_n(&map->region_state, __ATOMIC_ACQUIRE);
	do {
		if (!(state & UPCIE_SERVER_REGION_VALID) || ((state >> 32) != gen) ||
		    ((state & UPCIE_SERVER_REGION_HELD_MASK) == UPCIE_SERVER_REGION_HELD_MASK)) {
			return -ESTALE;
		}
	} while (!__atomic_compare_exchange_n(&map->region_state, &state, state + 1, 0,
					      __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE));

	if (!buf->nbytes || (buf->offset >= map->status.nbytes) ||
	    (buf->nbytes > map->status.nbytes - buf->offset)) {
		__atomic_fetch_sub(&map->region_state, 1, __ATOMIC_RELEASE);
		return -EFAULT;
	}
	if (access & ~map->region_access) {
		__atomic_fetch_sub(&map->region_state, 1, __ATOMIC_RELEASE);
		return -EACCES;
	}
	*iova = map->status.iova + buf->offset;
	if (map->pages) {
		const uint64_t page_mask = (1ULL << map->page_shift) - 1;
		const uint64_t first = buf->offset, last = first + buf->nbytes - 1;

		*iova = map->pages[first >> map->page_shift] + (first & page_mask);
		for (uint64_t at = (first | page_mask) + 1; at <= last; at += page_mask + 1) {
			if (map->pages[at >> map->page_shift] != *iova + (at - first)) {
				__atomic_fetch_sub(&map->region_state, 1, __ATOMIC_RELEASE);
				return -EOPNOTSUPP;
			}
		}
	}
	if (map->lut) {
		uint64_t first = map->heap_offset + buf->offset, last = first + buf->nbytes - 1;
		uint64_t base = (uintptr_t)map->lut->base_va,
			 gran_mask = map->lut->registry.gran_mask;

		// The table resolves per granule of the heap's virtual addresses
		*iova = dmamem_offset_to_iova(map->lut, first);
		for (uint64_t at = (((base + first) | gran_mask) + 1) - base;
		     *iova && (at <= last); at += gran_mask + 1) {
			if (dmamem_offset_to_iova(map->lut, at) != *iova + (at - first)) {
				*iova = 0;
			}
		}
		if (!*iova) {
			__atomic_fetch_sub(&map->region_state, 1, __ATOMIC_RELEASE);
			return -EOPNOTSUPP;
		}
	}
	*held = map;

	return 0;
}

/**
 * Let go of a region held by upcie_server_region_get(), once the device has
 * completed the request, and before upcie_server_channel_publish() makes the
 * request's completion visible, so that a client that has reaped it can unmap
 */
static inline void
upcie_server_region_put(struct upcie_server_map *held)
{
	uint64_t state = __atomic_load_n(&held->region_state, __ATOMIC_ACQUIRE);

	do {
		if (!(state & UPCIE_SERVER_REGION_HELD_MASK)) {
			UPCIE_DEBUG("FAILED: put of a region that is not held");
			return;
		}
	} while (!__atomic_compare_exchange_n(&held->region_state, &state, state - 1, 0,
					      __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
}

/**
 * Stop requests and the domain naming a mapping, unless it is held
 *
 * @return 0 on success, also for a mapping that is no region, -EBUSY when it
 *         is held
 */
static inline int
upcie_server_region_retire(struct upcie_server_map *map)
{
	uint64_t state = __atomic_load_n(&map->region_state, __ATOMIC_ACQUIRE);

	do {
		if (!(state & UPCIE_SERVER_REGION_VALID)) {
			return 0;
		}
		if (state & UPCIE_SERVER_REGION_HELD_MASK) {
			return -EBUSY;
		}
	} while (!__atomic_compare_exchange_n(&map->region_state, &state,
					      state & ~UPCIE_SERVER_REGION_VALID, 0,
					      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));

	return 0;
}

/**
 * The client's current mapping that a region handle names
 *
 * Called with the base's lock held.
 *
 * @return The mapping, or NULL when the handle names no current mapping
 */
static inline struct upcie_server_map *
upcie_server_region_find(struct upcie_server_conn *conn, uint64_t handle)
{
	uint64_t index = handle & UINT32_MAX;
	struct upcie_server_map *map;
	uint64_t state;

	if (!conn->maps || !handle || (index >= conn->nmaps)) {
		return NULL;
	}
	map = &conn->maps[index];
	state = __atomic_load_n(&map->region_state, __ATOMIC_ACQUIRE);
	if (!map->used || !(state & UPCIE_SERVER_REGION_VALID) || ((state >> 32) != (handle >> 32))) {
		return NULL;
	}

	return map;
}

/**
 * Enter memory of the server's into a client's regions, for the client's
 * requests and the domain to name by handle, as they name its mappings
 *
 * Called by the domain with the base's lock held, as from its callbacks. The
 * device reaches the memory at iova in the address space aspace, where a
 * client's report or a mapping at an IOVA the client chose then may not
 * overlap it, or through the description at desc_offset in the heap. The
 * domain keeps the memory until it removes the region with
 * upcie_server_region_remove(), or until its release of the client, which
 * runs before the base forgets the region.
 *
 * @param srv The server
 * @param conn The client
 * @param aspace The address space, an index into srv->aspaces
 * @param iova Where the device reaches the memory
 * @param nbytes How much
 * @param desc_offset Its description in the heap, or UPCIE_IPC_DMA_MAP_NO_DESC
 * @param access UPCIE_IPC_DMA_MAP_FLAG_READ and _WRITE, as the client's
 *               requests may have the device reach it
 * @param handle Set to the region's handle
 *
 * @return 0 on success, -EINVAL for an empty range, one that wraps around, or
 *         an address space the server does not have, -ENOSPC when the client
 *         holds as many mappings as it may
 */
static inline int
upcie_server_region_enter(const struct upcie_server *srv, struct upcie_server_conn *conn,
			  uint8_t aspace, uint64_t iova, uint64_t nbytes, uint64_t desc_offset,
			  uint32_t access, uint64_t *handle)
{
	struct upcie_server_map *map;

	if (!nbytes || (nbytes > UINT64_MAX - iova) || (aspace >= srv->naspaces) ||
	    !srv->aspaces[aspace].kind) {
		return -EINVAL;
	}
	map = conn->maps ? upcie_server_map_add(conn, UPCIE_IPC_MAP_KIND_DOMAIN, iova, nbytes)
			 : NULL;
	if (!map) {
		return -ENOSPC;
	}
	map->desc_offset = desc_offset;
	map->status.aspace = aspace;
	*handle = upcie_server_region_set(conn, map, access);

	return 0;
}

/**
 * Remove a region that upcie_server_region_enter() entered, unless it is held
 *
 * Called with the base's lock held. The domain may free the memory after.
 *
 * @return 0 on success, -ENOENT when the handle names no current region the
 *         domain entered, -EBUSY when the region is held
 */
static inline int
upcie_server_region_remove(struct upcie_server_conn *conn, uint64_t handle)
{
	struct upcie_server_map *map = upcie_server_region_find(conn, handle);

	if (!map || (map->status.kind != UPCIE_IPC_MAP_KIND_DOMAIN)) {
		return -ENOENT;
	}
	if (upcie_server_region_retire(map)) {
		return -EBUSY;
	}
	map->used = 0;

	return 0;
}

/**
 * Add an address space besides the base's own in srv->aspaces[0], as a GPU's
 * virtual addresses of a context or an IOMMU domain of one device
 *
 * The base maps nothing into it; the domain enters memory with
 * upcie_server_region_enter(), and ops.dma_map maps into it for the
 * attachments in it. Called before the first step, or with the base's lock
 * held, as from the domain's attach.
 *
 * @param srv The server
 * @param kind An enum upcie_ipc_aspace_kind
 * @param iova_policy An enum upcie_ipc_iova_policy, for UPCIE_IPC_OP_DMA_MAP
 * @param ioas_id The IOAS, with UPCIE_IPC_ASPACE_KIND_IOMMUFD
 * @param flags UPCIE_SERVER_ASPACE_HEAP when the server mapped the heap into
 *              it at the addresses the heap's description gives, so that
 *              clients of it get the heap, and UPCIE_SERVER_ASPACE_UNTRANSLATED
 * @param aspace Set to its index
 *
 * @return 0 on success, -EINVAL for an unknown kind, policy or flag, -ENOSPC
 *         when the server has UPCIE_SERVER_ASPACES_MAX
 */
static inline int
upcie_server_aspace_add(struct upcie_server *srv, uint8_t kind, uint8_t iova_policy,
			uint32_t ioas_id, uint32_t flags, uint8_t *aspace)
{
	uint32_t a = 1;

	if ((kind < UPCIE_IPC_ASPACE_KIND_NONE) || (kind > UPCIE_IPC_ASPACE_KIND_DEVICE) ||
	    (iova_policy < UPCIE_IPC_IOVA_POLICY_PHYS) ||
	    (iova_policy > UPCIE_IPC_IOVA_POLICY_ALLOC) ||
	    (flags & ~(UPCIE_SERVER_ASPACE_HEAP | UPCIE_SERVER_ASPACE_UNTRANSLATED))) {
		return -EINVAL;
	}
	while ((a < UPCIE_SERVER_ASPACES_MAX) && srv->aspaces[a].kind) {
		a += 1;
	}
	if (a == UPCIE_SERVER_ASPACES_MAX) {
		return -ENOSPC;
	}
	memset(&srv->aspaces[a], 0, sizeof(srv->aspaces[a]));
	srv->aspaces[a].kind = kind;
	srv->aspaces[a].iova_policy = iova_policy;
	srv->aspaces[a].ioas_id = ioas_id;
	srv->aspace_flags[a] = (uint8_t)flags;
	if (a >= srv->naspaces) {
		srv->naspaces = a + 1;
	}
	*aspace = (uint8_t)a;

	return 0;
}

/**
 * Whether a device is at the index, not removed
 */
static inline int
upcie_server_dev_present(const struct upcie_server *srv, uint32_t dev_index)
{
	return (dev_index < srv->ndevs) &&
	       !(srv->devs[dev_index].status.flags & UPCIE_IPC_DEV_FLAG_REMOVED);
}

/**
 * Remove an address space that upcie_server_aspace_add() added, once no
 * device, attachment or mapping is in it, as after the release of its last
 * client; with the base's lock held
 *
 * @return 0 on success, -EINVAL for aspaces[0] or an index not in use, -EBUSY
 *         while something is in it
 */
static inline int
upcie_server_aspace_remove(struct upcie_server *srv, uint8_t aspace)
{
	if (!aspace || (aspace >= srv->naspaces) || !srv->aspaces[aspace].kind) {
		return -EINVAL;
	}
	for (uint32_t d = 0; d < srv->ndevs; ++d) {
		if (upcie_server_dev_present(srv, d) && (srv->devs[d].status.aspace == aspace)) {
			return -EBUSY;
		}
	}
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		const struct upcie_server_conn *conn = &srv->conns[c];

		// A released client keeps its devs until the slot is taken again
		for (uint32_t d = 0; ((conn->sock >= 0) || conn->maps) && (d < srv->ndevs); ++d) {
			if ((conn->devs & (1ULL << d)) && (conn->aspaces[d] == aspace)) {
				return -EBUSY;
			}
		}
		for (uint32_t i = 0; conn->maps && (i < conn->nmaps); ++i) {
			if (conn->maps[i].used && (conn->maps[i].status.aspace == aspace)) {
				return -EBUSY;
			}
		}
	}
	memset(&srv->aspaces[aspace], 0, sizeof(srv->aspaces[aspace]));
	srv->aspace_flags[aspace] = 0;
	while ((srv->naspaces > 1) && !srv->aspaces[srv->naspaces - 1].kind) {
		srv->naspaces -= 1;
	}

	return 0;
}

static inline int
upcie_server_notice(struct upcie_server *srv, struct upcie_server_conn *conn,
		    struct upcie_ipc_hdr *msg, uint32_t drop_at);

/**
 * Whether a client is attached to the device at the index, a client whose
 * release waits for its regions included, or holds a mapping made for it,
 * whose dev_index a domain checks
 */
static inline int
upcie_server_dev_held(const struct upcie_server *srv, uint32_t dev_index)
{
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		const struct upcie_server_conn *conn = &srv->conns[c];

		// A released client keeps its devs until the slot is taken again
		if (((conn->sock >= 0) || conn->maps) && (conn->devs & (1ULL << dev_index))) {
			return 1;
		}
		for (uint32_t i = 0; conn->maps && (i < conn->maps_hi); ++i) {
			const struct upcie_server_map *map = &conn->maps[i];

			if (map->used && (map->dev_index == dev_index) &&
			    ((map->status.kind == UPCIE_IPC_MAP_KIND_HOST) ||
			     (map->status.kind == UPCIE_IPC_MAP_KIND_HOST_FD) ||
			     (map->status.kind == UPCIE_IPC_MAP_KIND_DMABUF))) {
				return 1;
			}
		}
	}

	return 0;
}

/**
 * Tell every connected client that a device was added, removed or failed;
 * with the base's lock held
 */
static inline void
upcie_server_dev_event(struct upcie_server *srv, uint32_t dev_index, uint32_t event)
{
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		struct upcie_server_conn *conn = &srv->conns[c];
		struct upcie_ipc_device_event msg = {
			.hdr = {.op = UPCIE_IPC_OP_DEVICE_EVENT,
				.nbytes = sizeof(msg),
				.dev_index = dev_index},
			.event = event,
		};

		// upcie_server_notice() skips a connection that ended or closes
		if (!conn->version_done) {
			continue;
		}
		snprintf(msg.bdf, sizeof(msg.bdf), "%s", srv->devs[dev_index].status.bdf);
		upcie_server_notice(srv, conn, &msg.hdr, 0);
	}
}

/**
 * Stop polling a device's request and error interrupts; with the base's lock
 * held
 */
static inline void
upcie_server_dev_irqs_close(struct upcie_server *srv, uint32_t dev_index)
{
	struct upcie_server_dev *d = &srv->devs[dev_index];

	// A domain may fill a device by hand, with neither descriptor set
	if (!d->device) {
		return;
	}
	if (d->req_fd >= 0) {
		upcie_device_irq_disable(d->device, VFIO_PCI_REQ_IRQ_INDEX);
		close(d->req_fd);
		d->req_fd = -1;
	}
	if (d->err_fd >= 0) {
		upcie_device_irq_disable(d->device, VFIO_PCI_ERR_IRQ_INDEX);
		close(d->err_fd);
		d->err_fd = -1;
	}
}

/**
 * Mark a device failed, as when it reported an error or its domain found it
 * broken, and send every connected client UPCIE_IPC_OP_DEVICE_EVENT with
 * UPCIE_IPC_DEVICE_EVENT_FAILED; at any time, from any thread and from inside
 * a callback
 *
 * The base answers the operations that name the device with EIO, but
 * UPCIE_IPC_OP_DEVICE_GET_INFO, UPCIE_IPC_OP_DEVICE_RESET,
 * UPCIE_IPC_OP_MAP_REPORT and UPCIE_IPC_OP_DETACH, until a
 * UPCIE_IPC_OP_DEVICE_RESET succeeds or the domain calls
 * upcie_server_dev_recovered(). A device already failed is not announced
 * again.
 *
 * @return 0, -ENODEV for an index with no device, or a negative errno when
 *         taking the base's lock failed
 */
static inline int
upcie_server_dev_fail(struct upcie_server *srv, uint32_t dev_index)
{
	int locked, err = 0;

	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	if (!upcie_server_dev_present(srv, dev_index)) {
		err = -ENODEV;
	} else if (!(srv->devs[dev_index].status.flags & UPCIE_IPC_DEV_FLAG_FAILED)) {
		srv->devs[dev_index].status.flags |= UPCIE_IPC_DEV_FLAG_FAILED;
		upcie_server_dev_event(srv, dev_index, UPCIE_IPC_DEVICE_EVENT_FAILED);
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return err;
}

/**
 * Serve a device the server opened, at the lowest free device index; at any
 * time, from any thread and from inside a callback
 *
 * An index is free when no device was added at it, or when its device was
 * removed and no client is attached to it or holds a mapping made for it any
 * more. The status, the device
 * information and the properties are filled from the device, and the base
 * answers UPCIE_IPC_OP_DEVICE_GET_REGION_INFO and UPCIE_IPC_OP_DEVICE_RESET
 * from it where the domain does not, and clears Bus Master Enable through it.
 * For a device open through vfio-pci, the base polls the error interrupt, and
 * the request interrupt when the domain has dev_request, and handles them in
 * upcie_server_step() as the domain's dev_error and dev_request say. Every
 * connected client is sent UPCIE_IPC_OP_DEVICE_EVENT with
 * UPCIE_IPC_DEVICE_EVENT_ADDED. The device stays the caller's, open until the
 * server ends or upcie_server_dev_remove() returns.
 *
 * @return The device index, -ENOSPC when no index is free, the errno of
 *         upcie_device_info(), or a negative errno when taking the base's lock
 *         failed
 */
static inline int
upcie_server_dev_add(struct upcie_server *srv, struct upcie_device *device)
{
	struct upcie_server_dev *d;
	uint32_t index;
	int locked, err;

	// Error-checking, so a callback, which holds the lock, gets EDEADLK
	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	for (index = 0; index < srv->ndevs; ++index) {
		if ((srv->devs[index].status.flags & UPCIE_IPC_DEV_FLAG_REMOVED) &&
		    !upcie_server_dev_held(srv, index)) {
			break;
		}
	}
	if (index >= UPCIE_SERVER_DEVS_MAX) {
		err = -ENOSPC;
		goto out;
	}
	d = &srv->devs[index];
	memset(d, 0, sizeof(*d));
	d->req_fd = d->err_fd = -1;
	err = upcie_device_info(device, &d->info);
	if (err) {
		d->status.flags = UPCIE_IPC_DEV_FLAG_REMOVED;
		goto out;
	}
	d->device = device;
	snprintf(d->status.bdf, sizeof(d->status.bdf), "%s", device->func.bdf);
	d->status.vendor_id = device->func.ident.vendor_id;
	d->status.device_id = device->func.ident.device_id;
	d->status.backend = device->backend;
	d->status.iommu_group = device->iommu_group;
	for (int i = 0; i < PCI_NBARS; ++i) {
		d->status.bars[i].nbytes = device->func.bars[i].size;
		d->status.bars[i].mapped = device->func.bars[i].region ? 1 : 0;
	}
	d->props.vendor_id = device->func.ident.vendor_id;
	d->props.device_id = device->func.ident.device_id;
	d->props.class_code = device->func.ident.classcode & 0xFFFFFF;
	d->props.numa_node = -1;
	// Without them the server learns of a removal or an error only by a
	// failing command, so a device that has neither is served all the same
	d->req_fd = srv->domain.dev_request
			    ? upcie_device_irq_eventfd(device, VFIO_PCI_REQ_IRQ_INDEX)
			    : -1;
	d->err_fd = upcie_device_irq_eventfd(device, VFIO_PCI_ERR_IRQ_INDEX);
	d->req_fd = (d->req_fd < 0) ? -1 : d->req_fd;
	d->err_fd = (d->err_fd < 0) ? -1 : d->err_fd;
	if (index == srv->ndevs) {
		srv->ndevs += 1;
	}
	upcie_server_dev_event(srv, index, UPCIE_IPC_DEVICE_EVENT_ADDED);
	// The thread that polls takes the new device's interrupts from the next
	// upcie_server_pollfds()
	upcie_server_wake(srv);
	err = (int)index;
out:
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return err;
}

/**
 * Stop serving a device, as when it was unplugged; at any time, from any
 * thread and from inside a callback
 *
 * The server first stops the device's DMA, when the device is still there,
 * and has its domain fail what the device held of every client. The base then
 * marks the device UPCIE_IPC_DEV_FLAG_REMOVED, answers every operation that
 * names it with ENODEV, but UPCIE_IPC_OP_DETACH and
 * UPCIE_IPC_OP_CHANNEL_DESTROY, and sends every connected client
 * UPCIE_IPC_OP_DEVICE_EVENT with UPCIE_IPC_DEVICE_EVENT_REMOVED. The index
 * stays the removed device's until no client is attached to it or holds a
 * mapping made for it; only then may upcie_server_dev_add() give it to another
 * device. The device is the
 * caller's to close once this returns.
 *
 * @return 0 on success, -ENODEV for an index with no device, or a negative
 *         errno when taking the base's lock failed
 */
static inline int
upcie_server_dev_remove(struct upcie_server *srv, uint32_t dev_index)
{
	int locked, err = 0;

	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	if (!upcie_server_dev_present(srv, dev_index)) {
		err = -ENODEV;
	} else {
		upcie_server_dev_irqs_close(srv, dev_index);
		srv->devs[dev_index].status.flags |= UPCIE_IPC_DEV_FLAG_REMOVED;
		srv->devs[dev_index].device = NULL;
		upcie_server_dev_event(srv, dev_index, UPCIE_IPC_DEVICE_EVENT_REMOVED);
		upcie_server_wake(srv);
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return err;
}

/**
 * Find the device the server serves at bdf, as an event of upcie_hotplug.h
 * names it; at any time, from any thread and from inside a callback
 *
 * @return The device index, -ENODEV when no device that is not removed is at
 *         bdf, or a negative errno when taking the base's lock failed
 */
static inline int
upcie_server_dev_find(struct upcie_server *srv, const char *bdf)
{
	int locked, index = -ENODEV;

	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	for (uint32_t i = 0; i < srv->ndevs; ++i) {
		if (upcie_server_dev_present(srv, i) &&
		    !strncmp(srv->devs[i].status.bdf, bdf, sizeof(srv->devs[i].status.bdf))) {
			index = (int)i;
			break;
		}
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return index;
}

/**
 * Put a device in an address space, as the IOMMU or the device itself puts
 * it; before the first step
 *
 * Its clients' attachments are in it, unless the domain puts one in another
 * with upcie_server_conn_aspace().
 *
 * @return 0 on success, -ENODEV for a device the server does not have,
 *         -EINVAL for an address space it does not have
 */
static inline int
upcie_server_dev_aspace(struct upcie_server *srv, uint32_t dev_index, uint8_t aspace)
{
	if (!upcie_server_dev_present(srv, dev_index)) {
		return -ENODEV;
	}
	if ((aspace >= srv->naspaces) || !srv->aspaces[aspace].kind) {
		return -EINVAL;
	}
	srv->devs[dev_index].status.aspace = aspace;

	return 0;
}

/**
 * Put a client's attachment to a device in another address space than the
 * device's, as a GPU context per client; from the domain's attach, before the
 * attachment exists
 *
 * The client learns the address space in the reply to UPCIE_IPC_OP_ATTACH,
 * and its mappings for the device land there. Only attachments in
 * srv->aspaces[0] get srv->aspace_fd and report mappings of their own.
 *
 * @return 0 on success, -ENODEV for a device the server does not have,
 *         -EINVAL for an address space it does not have, -EBUSY when the
 *         client is attached to the device already
 */
static inline int
upcie_server_conn_aspace(struct upcie_server *srv, struct upcie_server_conn *conn,
			 uint32_t dev_index, uint8_t aspace)
{
	if (dev_index >= srv->ndevs) {
		return -ENODEV;
	}
	if ((aspace >= srv->naspaces) || !srv->aspaces[aspace].kind) {
		return -EINVAL;
	}
	if (conn->devs & (1ULL << dev_index)) {
		return -EBUSY;
	}
	conn->aspaces[dev_index] = aspace;

	return 0;
}

static inline void
upcie_server_channel_free(struct upcie_server_channel *ch)
{
	if (ch->id) {
		ch->conn->channels[ch->id - 1] = NULL;
	}
	if (ch->mem) {
		munmap(ch->mem, ch->mem_nbytes);
	}
	if (ch->memfd >= 0) {
		close(ch->memfd);
	}
	if (ch->wake_fd >= 0) {
		close(ch->wake_fd);
	}
	if (ch->wake_peer >= 0) {
		close(ch->wake_peer);
	}
	free(ch);
}

static inline int
upcie_server_regions_held(const struct upcie_server_conn *conn)
{
	for (uint32_t i = 0; conn->maps && (i < conn->nmaps); ++i) {
		if (__atomic_load_n(&conn->maps[i].region_state, __ATOMIC_ACQUIRE) &
		    UPCIE_SERVER_REGION_HELD_MASK) {
			return 1;
		}
	}

	return 0;
}

/**
 * Clear Bus Master Enable of a device through its configuration space: that of
 * its upcie_device, or else the one in sysfs
 *
 * @return 0 on success, negative errno as open() or pci_config_bus_master_set()
 */
static inline int
upcie_server_bus_master_clear(const struct upcie_server *srv, uint32_t dev_index)
{
	char path[512];
	int fd, err;

	if (srv->devs[dev_index].device) {
		return upcie_device_bus_master_set(srv->devs[dev_index].device, 0);
	}

	snprintf(path, sizeof(path), "%s/%.*s/config",
		 srv->pci_sysfs ? srv->pci_sysfs : "/sys/bus/pci/devices", PCI_BDF_LEN,
		 srv->devs[dev_index].status.bdf);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	err = pci_config_bus_master_set(fd, 0, 0);
	close(fd);

	return err;
}

/**
 * Stop the devices a client attached to, by the domain's stop or else by
 * clearing Bus Master Enable, and mark them failed
 *
 * @return 0 when every one was stopped, -ENODEV when the client attached to
 *         none, or the errno of the device that could not be stopped
 */
static inline int
upcie_server_devices_stop(struct upcie_server *srv, struct upcie_server_conn *conn)
{
	if (!conn->devs) {
		return -ENODEV;
	}
	for (uint32_t i = 0; i < srv->ndevs; ++i) {
		int err = -ENOSYS;

		// The server stopped a removed device before it removed it
		if (!(conn->devs & (1ULL << i)) || !upcie_server_dev_present(srv, i)) {
			continue;
		}
		if (srv->domain.stop) {
			err = srv->domain.stop(srv->domain.arg, conn, i);
		}
		if (!err) {
			continue;
		}
		if (err < 0) {
			UPCIE_DEBUG("FAILED: the domain did not stop dev(%u); err(%d)", i, err);
			err = upcie_server_bus_master_clear(srv, i);
			if (err) {
				return err;
			}
		}
		upcie_server_dev_fail(srv, i);
	}

	return 0;
}

static inline void
upcie_server_release_finish(struct upcie_server *srv, struct upcie_server_conn *conn, int failed)
{
	int held, keep_memory = 0;

	// Invalid first, so that no request takes a hold after the check
	for (uint32_t i = 0; conn->maps && (i < conn->nmaps); ++i) {
		__atomic_fetch_and(&conn->maps[i].region_state, ~UPCIE_SERVER_REGION_VALID,
				   __ATOMIC_ACQ_REL);
	}
	held = upcie_server_regions_held(conn);
	conn->owed_channel = NULL;
	// The device still holds the client's memory after the domain's release.
	// Once the device is stopped the memory is freed; without that it is kept,
	// as unmapping would hand its IOVAs to the next client while the device
	// reaches them. Either way the region table, the channels and the slot
	// wait for upcie_server_reclaim(), since the taker still puts the regions
	// and completes the requests through ch->conn, which must not name
	// another client. No region is valid any more, so later requests of the
	// channels fail
	// A release that failed leaves the device reaching the memory as a held
	// region does, but no put tells when it stops, so a failed stop keeps the
	// memory until the server ends
	if (held || (failed && conn->devs)) {
		int err = upcie_server_devices_stop(srv, conn);

		keep_memory = err != 0;
		UPCIE_DEBUG("FAILED: client(%u) released with regions held(%d) or failed(%d); "
			    "stop(%d)",
			    conn->id, held, failed, err);
		conn->stranded = keep_memory && !held;
		// The domain's stop may have put the last hold already
		held = keep_memory || upcie_server_regions_held(conn);
		conn->kept = held;
	}
	for (int i = 0; !held && (i < UPCIE_SERVER_CHANNELS_MAX); ++i) {
		if (conn->channels[i]) {
			upcie_server_channel_free(conn->channels[i]);
		}
	}
	for (uint32_t i = 0; !keep_memory && conn->maps && (i < conn->nmaps); ++i) {
		struct upcie_server_map *map = &conn->maps[i];

		if (!map->used) {
			continue;
		}
		switch (map->status.kind) {
		case UPCIE_IPC_MAP_KIND_HOST:
		case UPCIE_IPC_MAP_KIND_HOST_FD:
		case UPCIE_IPC_MAP_KIND_DMABUF:
			// A reported mapping too, as the client cannot remove it any
			// more; unless its range was unmapped and given to another
			// mapping, which the unmap would remove with it
			map->used = 0;
			// A report by physical addresses mapped nothing
			if (map->pages) {
				break;
			}
			if (map->reported &&
			    upcie_server_map_overlaps(srv, map->status.aspace, map->status.iova,
						      map->status.nbytes)) {
				UPCIE_DEBUG("FAILED: client(%u) reported a mapping that overlaps "
					    "another; not unmapped",
					    conn->id);
				break;
			}
			if (srv->ops.dma_unmap) {
				srv->ops.dma_unmap(srv->ops.arg, map);
			}
			break;
		case UPCIE_IPC_MAP_KIND_HEAP:
			upcie_server_heap_free(srv, conn, map->heap_offset);
			break;
		default:
			break;
		}
		upcie_server_map_clear(map);
	}
	if (!held) {
		free(conn->maps);
		conn->maps = NULL;
	}

	upcie_server_out_free(conn);
	if (conn->sock >= 0) {
		upcie_server_fd_close(srv, conn->sock, conn->cred.uid);
	}
	conn->sock = -1;
	conn->owed = 0;
	conn->closing = 0;
	if (!held) {
		if (srv->domain.released) {
			srv->domain.released(srv->domain.arg, conn);
		}
		conn->domain = NULL;
	}
}

/**
 * Finish the release of the clients whose regions were held when they went
 *
 * Their mappings, channels and slots were kept. The domain calls this after it
 * puts the last hold on such a client's memory and no longer uses its
 * channels, as after deleting a queue that held the memory. Takes the base's
 * lock, or runs under it when called from a callback, as from stop or reset.
 *
 * @return The number of clients whose release was finished, or a negative
 *         errno of pthread_mutex_lock()
 */
static inline int
upcie_server_reclaim(struct upcie_server *srv)
{
	int n = 0, locked;

	locked = pthread_mutex_lock(&srv->lock);
	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		struct upcie_server_conn *conn = &srv->conns[i];

		if (conn->kept && !conn->stranded && !upcie_server_regions_held(conn)) {
			conn->kept = 0;
			upcie_server_release_finish(srv, conn, 0);
			n += 1;
		}
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return n;
}

/**
 * End a connection and release what its client held
 *
 * The domain's release runs first, then the base unmaps the client's
 * mappings, those it reported too, frees its heap memory and forgets the
 * regions the domain entered. When release returns -EINPROGRESS, the rest waits
 * for upcie_server_done(), and the connection keeps its place until then.
 */
static inline void
upcie_server_release(struct upcie_server *srv, struct upcie_server_conn *conn)
{
	int err = 0;

	if ((conn->sock < 0) || conn->closing) {
		return;
	}
	if (srv->domain.release && (!conn->observer || srv->domain.observable)) {
		err = srv->domain.release(srv->domain.arg, conn);
	}
	if (err == -EINPROGRESS) {
		conn->owed = 1;
		conn->closing = 1;
		return;
	}

	upcie_server_release_finish(srv, conn, err < 0);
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
	struct upcie_server_map *maps = NULL;
	struct ucred cred;
	char path[64];
	FILE *fp;
	int err;

	err = upcie_server_peer_cred(sock, &cred);
	if (err) {
		upcie_server_fd_close(srv, sock, (uid_t)-1);
		return err;
	}
	if (srv->admit) {
		admit = srv->admit(srv->admit_arg, &cred);
	} else {
		admit = (cred.uid == geteuid()) ? UPCIE_SERVER_ADMIT_FULL
						: UPCIE_SERVER_ADMIT_REFUSE;
	}
	// Without a pin limit one client could pin all memory
	if ((admit == UPCIE_SERVER_ADMIT_REFUSE) ||
	    ((admit == UPCIE_SERVER_ADMIT_MEDIATED) && !srv->pin_max_nbytes)) {
		upcie_server_fd_close(srv, sock, cred.uid);
		return -EPERM;
	}

	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if ((srv->conns[i].sock < 0) && !srv->conns[i].kept) {
			conn = &srv->conns[i];
			break;
		}
	}
	if (!conn) {
		upcie_server_fd_close(srv, sock, cred.uid);
		return -EMFILE;
	}

	if (admit != UPCIE_SERVER_ADMIT_OBSERVER) {
		maps = srv->maps_max ? calloc(srv->maps_max, sizeof(*maps)) : NULL;
		if (!maps) {
			upcie_server_fd_close(srv, sock, cred.uid);
			return -ENOMEM;
		}
	}
	memset(conn, 0, sizeof(*conn));
	conn->maps = maps;
	conn->nmaps = maps ? srv->maps_max : 0;
	conn->sock = sock;
	conn->id = srv->client_id_next++;
	conn->cred = cred;
	conn->connected_s = (uint64_t)time(NULL);
	conn->observer = (admit == UPCIE_SERVER_ADMIT_OBSERVER);
	conn->sees_all = conn->observer;
	conn->mediated = (admit == UPCIE_SERVER_ADMIT_MEDIATED);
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
 * Whether a server listens on the unix socket at path
 */
static inline int
upcie_server_listened(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock, err;

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) {
		return 0;
	}
	// A full backlog answers EAGAIN, and a listener is still there
	err = connect(sock, (struct sockaddr *)&addr, sizeof(addr)) ? errno : 0;
	close(sock);

	return !err || (err == EAGAIN);
}

/**
 * Listen for clients on a unix socket at path, replacing a stale one
 *
 * The socket is bound to path with ".new" appended and renamed to path once it
 * listens, so a client never finds path bound but not yet listening. The name
 * with ".new" must fit in sun_path.
 *
 * @return 0 on success, -EADDRINUSE when a server listens at path, negative
 *         errno on other errors
 */
static inline int
upcie_server_listen(struct upcie_server *srv, const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	struct stat st;
	int sock, err;

	if (!path || (srv->sock >= 0)) {
		return -EINVAL;
	}
	if (snprintf(addr.sun_path, sizeof(addr.sun_path), "%s.new", path) >=
	    (int)sizeof(addr.sun_path)) {
		return -ENAMETOOLONG;
	}

	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (sock < 0) {
		return -errno;
	}
	if (upcie_server_listened(path)) {
		close(sock);
		return -EADDRINUSE;
	}
	unlink(addr.sun_path);
	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		err = -errno;
		close(sock);
		return err;
	}
	if (listen(sock, 16) || rename(addr.sun_path, path)) {
		err = -errno;
		unlink(addr.sun_path);
		close(sock);
		return err;
	}

	srv->sock = sock;
	snprintf(srv->path, sizeof(srv->path), "%s", path);
	if (!stat(path, &st)) {
		srv->path_dev = st.st_dev;
		srv->path_ino = st.st_ino;
	}

	return 0;
}

/**
 * Release every client, and stop listening
 *
 * Waits for answers owed by the domain, so the thread that answers has to
 * run until this returns. Every connection is shut down first, so no client
 * receives an answer owed to it; it sees its connection end instead, and
 * upcie_server_done() returns -EPIPE.
 */
static inline void
upcie_server_term(struct upcie_server *srv)
{
	pthread_mutex_lock(&srv->lock);
	// Every client learns that the server is going before the domain's
	// release deletes its queues, so that it fails what it has in flight
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (srv->conns[i].sock >= 0) {
			shutdown(srv->conns[i].sock, SHUT_RDWR);
		}
	}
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
	// A client whose release and stop failed was kept until the server ends;
	// its memory stays mapped, as the device may still reach it
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		struct upcie_server_conn *conn = &srv->conns[i];

		if (!conn->stranded) {
			continue;
		}
		for (int c = 0; c < UPCIE_SERVER_CHANNELS_MAX; ++c) {
			if (conn->channels[c]) {
				upcie_server_channel_free(conn->channels[c]);
			}
		}
		free(conn->maps);
		conn->maps = NULL;
		conn->kept = 0;
		conn->stranded = 0;
		if (srv->domain.released) {
			srv->domain.released(srv->domain.arg, conn);
		}
		conn->domain = NULL;
	}
	if (srv->sock >= 0) {
		struct stat st;

		close(srv->sock);
		// Another server may have taken the path once this one's was removed
		if (!stat(srv->path, &st) && (st.st_dev == srv->path_dev) &&
		    (st.st_ino == srv->path_ino)) {
			unlink(srv->path);
		}
		srv->sock = -1;
	}
	upcie_server_parked_close(srv, 1);
	for (uint32_t i = 0; i < srv->ndevs; ++i) {
		upcie_server_dev_irqs_close(srv, i);
	}
	pthread_mutex_unlock(&srv->lock);

	close(srv->wake[0]);
	close(srv->wake[1]);
	srv->wake[0] = srv->wake[1] = -1;
	pthread_mutex_destroy(&srv->lock);
}

/**
 * Fill the descriptors to poll: the wake pipe, the listening socket, the
 * request and error interrupts of the devices, and the connections
 *
 * A connection is polled for POLLOUT while its outbox holds messages, and for
 * POLLIN unless it is owed an answer, its outbox holds outbox_read_max
 * messages, or the domain's readable says not to. One owed an answer with an
 * empty outbox is left out. UPCIE_SERVER_POLLFDS_MAX holds them all; with a
 * smaller max, the connections are left out first.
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
	if ((srv->sock >= 0) && (n < max) && upcie_server_parking_room(srv)) {
		fds[n++] = (struct pollfd){.fd = srv->sock, .events = POLLIN};
	}
	for (uint32_t i = 0; i < srv->ndevs; ++i) {
		if (!srv->devs[i].device) {
			continue;
		}
		if ((srv->devs[i].req_fd >= 0) && (n < max)) {
			fds[n++] = (struct pollfd){.fd = srv->devs[i].req_fd, .events = POLLIN};
		}
		if ((srv->devs[i].err_fd >= 0) && (n < max)) {
			fds[n++] = (struct pollfd){.fd = srv->devs[i].err_fd, .events = POLLIN};
		}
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
		    !upcie_server_closes_full(srv, conn) && upcie_server_parking_room(srv) &&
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

/**
 * Whether the status withholds a client's identity and addresses from the asker:
 * from one of another user, unless the asker is root or was admitted as an
 * observer
 */
static inline int
upcie_server_status_hides(const struct upcie_server_conn *asker,
			  const struct upcie_server_conn *conn)
{
	return !asker->sees_all && asker->cred.uid && (conn->cred.uid != asker->cred.uid);
}

static inline int
upcie_server_status_fill(struct upcie_server *srv, const struct upcie_server_conn *asker,
			 struct upcie_ipc_hdr *msg, size_t buf_nbytes)
{
	struct upcie_ipc_status *status = (void *)((uint8_t *)msg + sizeof(*msg));
	size_t avail = buf_nbytes - sizeof(*msg);
	size_t blob = srv->domain.status ? srv->domain.status_nbytes : 0;
	uint32_t nmaps = 0;
	uint16_t nclients = 0, nclients_fit, nmaps_fit;
	int err, n;

	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		const struct upcie_server_map *maps = srv->conns[c].maps;

		nclients += (srv->conns[c].sock >= 0) ? 1 : 0;
		for (uint32_t i = 0; maps && (i < srv->conns[c].nmaps); ++i) {
			nmaps += maps[i].used ? 1 : 0;
		}
	}

	nmaps_fit = (nmaps < UINT16_MAX) ? (uint16_t)nmaps : UINT16_MAX;
	nclients_fit = nclients;
	// The maps, then the clients, give way to the domain's blob, which a reader
	// may need whole
	for (;;) {
		err = upcie_ipc_status_init(status, (blob < avail) ? avail - blob : 0, srv->ndevs,
					    srv->naspaces, nmaps_fit, nclients_fit);
		if (!err || (!nmaps_fit && !nclients_fit)) {
			break;
		}
		if (nmaps_fit) {
			nmaps_fit /= 2;
		} else {
			nclients_fit -= 1;
		}
	}
	if (err) {
		return err;
	}
	status->pid = getpid();
	status->started_s = srv->started_s;
	if (nmaps_fit < nmaps) {
		status->flags |= UPCIE_IPC_STATUS_FLAG_MAPS_CUT;
	}
	if (nclients_fit < nclients) {
		status->flags |= UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT;
	}

	for (uint32_t d = 0; d < srv->ndevs; ++d) {
		struct upcie_ipc_status_dev *dev =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_DEV, d);

		*dev = srv->devs[d].status;
		upcie_ipc_str_pad(dev->bdf, sizeof(dev->bdf));
	}

	for (uint32_t a = 0; a < srv->naspaces; ++a) {
		struct upcie_ipc_status_aspace *aspace =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_ASPACE, a);

		*aspace = srv->aspaces[a];
		aspace->ndevs = 0;
		for (uint32_t d = 0; d < srv->ndevs; ++d) {
			aspace->ndevs += (upcie_server_dev_present(srv, d) &&
					  (srv->devs[d].status.aspace == a))
						 ? 1
						 : 0;
		}
		if ((srv->aspace_flags[a] & UPCIE_SERVER_ASPACE_HEAP) && srv->heap) {
			aspace->heap_nbytes = srv->heap->dmem->size;
			aspace->heap_used = srv->domain.heap_used
						    ? srv->domain.heap_used(srv->domain.arg)
						    : dmamem_heap_used(srv->heap);
		}
	}

	n = 0;
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		const struct upcie_server_map *maps = srv->conns[c].maps;

		for (uint32_t i = 0; maps && (i < srv->conns[c].nmaps) && (n < nmaps_fit); ++i) {
			struct upcie_ipc_status_map *entry;

			if (!maps[i].used) {
				continue;
			}
			entry = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, n++);
			*entry = maps[i].status;
			if (upcie_server_status_hides(asker, &srv->conns[c])) {
				entry->iova = 0;
				entry->st_dev = 0;
				entry->st_ino = 0;
			}
		}
	}

	n = 0;
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		const struct upcie_server_conn *conn = &srv->conns[i];
		struct upcie_ipc_status_client *client;

		if ((conn->sock < 0) || (n >= nclients_fit)) {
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
		if (upcie_server_status_hides(asker, conn)) {
			client->pid = 0;
			client->uid = UPCIE_IPC_STATUS_UID_REDACTED;
			client->flags |= UPCIE_IPC_CLIENT_FLAG_REDACTED;
			memset(client->comm, 0, sizeof(client->comm));
		}
		for (uint32_t m = 0; conn->maps && (m < conn->nmaps); ++m) {
			const struct upcie_server_map *map = &conn->maps[m];

			if (map->used && (map->status.kind < UPCIE_IPC_MAP_KIND_COUNT)) {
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
 * Whether the process has room for a channel's descriptors and still for
 * UPCIE_SERVER_FDS_RESERVE, the descriptors the base may yet park and those
 * fd_close may yet hold, below RLIMIT_NOFILE, so that one user's channels
 * cannot keep the server from accepting and receiving for every other user.
 * The base parks only with fd_close_full, so a server with it raises
 * RLIMIT_NOFILE above the default soft limit of 1024 to give channels.
 */
static inline int
upcie_server_fds_room(const struct upcie_server *srv)
{
	const uint64_t parkable = srv->fd_close_full ? UPCIE_SERVER_PARKED_MAX - srv->nparked : 0;
	const uint64_t need = UPCIE_SERVER_FDS_RESERVE + parkable + (uint64_t)srv->fd_close_max;
	struct rlimit rl;
	uint64_t nopen = 0;
	DIR *dir;

	if (getrlimit(RLIMIT_NOFILE, &rl) || (rl.rlim_cur == RLIM_INFINITY)) {
		return 1;
	}
	dir = opendir("/proc/self/fd");
	if (!dir) {
		return errno != EMFILE;
	}
	while (readdir(dir)) {
		nopen += 1;
	}
	closedir(dir);
	// The listing has "." and "..", and the directory's own descriptor; a
	// channel opens three while it is created
	return nopen + need <= rl.rlim_cur;
}

static inline int
upcie_server_ring_nslots(uint32_t proposed, uint32_t max, uint32_t *nslots)
{
	if (!proposed) {
		*nslots = (UPCIE_SERVER_RING_NSLOTS < max) ? UPCIE_SERVER_RING_NSLOTS : max;
		return 0;
	}
	if (proposed & (proposed - 1)) {
		return -EINVAL;
	}
	*nslots = (proposed < max) ? proposed : max;

	return 0;
}

/**
 * Answer UPCIE_IPC_OP_CHANNEL_CREATE; return the reply's nbytes or a negative
 * errno, and pass the channel's memfd in reply_fds
 */
static inline int
upcie_server_channel_create(struct upcie_server *srv, struct upcie_server_conn *conn,
			    struct upcie_ipc_channel_info *cmd, size_t buf_nbytes, int *reply_fds,
			    uint32_t *reply_nfds)
{
	const size_t nbytes_max =
		(conn->msg_nbytes_max < buf_nbytes) ? conn->msg_nbytes_max : buf_nbytes;
	const struct upcie_server_domain *dom = &srv->domain;
	uint32_t esz[2] = {dom->sq_slot_nbytes, dom->cq_slot_nbytes};
	uint32_t nslots_max = dom->ring_nslots_max ? dom->ring_nslots_max : UPCIE_SERVER_RING_NSLOTS_MAX;
	struct upcie_server_channel *ch;
	uint64_t page;
	int slot = -1, err;

	// A client's channels outlive it until the domain's release
	if (!dom->sq_slot_nbytes || !dom->channel_open || !dom->channel_close || !dom->release) {
		return -ENOSYS;
	}
	// The reply carries the memory and the wake socket
	if (conn->fds_max < 2) {
		return -EMSGSIZE;
	}
	for (int i = 0; i < 2; ++i) {
		if ((esz[i] < UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN) || (esz[i] & (esz[i] - 1))) {
			return -EINVAL;
		}
	}
	if (nslots_max & (nslots_max - 1)) {
		return -EINVAL;
	}
	for (int i = 0; i < UPCIE_SERVER_CHANNELS_MAX; ++i) {
		if (!conn->channels[i]) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		return -ENOSPC;
	}
	if (!upcie_server_fds_room(srv)) {
		return -EMFILE;
	}

	ch = calloc(1, sizeof(*ch));
	if (!ch) {
		return -ENOMEM;
	}
	ch->memfd = -1;
	ch->wake_fd = -1;
	ch->wake_peer = -1;
	ch->srv = srv;
	ch->conn = conn;
	ch->dev_index = cmd->hdr.dev_index;
	ch->sq_slot_nbytes = dom->sq_slot_nbytes;
	ch->cq_slot_nbytes = dom->cq_slot_nbytes;
	err = upcie_server_ring_nslots(cmd->sq_nslots, nslots_max, &ch->sq_nslots);
	if (!err) {
		err = upcie_server_ring_nslots(cmd->cq_nslots, nslots_max, &ch->cq_nslots);
	}
	if (err) {
		free(ch);
		return err;
	}
	memset((uint8_t *)cmd + sizeof(cmd->hdr), 0, sizeof(*cmd) - sizeof(cmd->hdr));
	cmd->sq_nslots = ch->sq_nslots;
	cmd->cq_nslots = ch->cq_nslots;
	cmd->sq_slot_nbytes = ch->sq_slot_nbytes;
	cmd->cq_slot_nbytes = ch->cq_slot_nbytes;
	ch->sq_entry_slots_max = dom->sq_entry_slots_max ? dom->sq_entry_slots_max : 1;
	if (ch->sq_entry_slots_max > ch->sq_nslots) {
		ch->sq_entry_slots_max = ch->sq_nslots;
	}
	cmd->sq_entry_slots_max = ch->sq_entry_slots_max;
	cmd->channel_id = (uint32_t)slot + 1;

	page = (uint64_t)sysconf(_SC_PAGESIZE);
	ch->mem_nbytes = (upcie_ipc_channel_nbytes(cmd) + page - 1) & ~(page - 1);

	// The server maps the memory too, so a client must not be able to shrink it
	ch->memfd = memfd_create("upcie-channel", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if ((ch->memfd < 0) || ftruncate(ch->memfd, (off_t)ch->mem_nbytes) ||
	    fcntl(ch->memfd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
		err = -errno;
		upcie_server_channel_free(ch);
		return err;
	}
	ch->mem = mmap(NULL, ch->mem_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, ch->memfd, 0);
	if (ch->mem == MAP_FAILED) {
		err = -errno;
		ch->mem = NULL;
		upcie_server_channel_free(ch);
		return err;
	}
	{
		int sv[2];

		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
			err = -errno;
			upcie_server_channel_free(ch);
			return err;
		}
		ch->wake_fd = sv[0];
		ch->wake_peer = sv[1];
	}
	ch->sq = ch->mem;
	ch->sq_slots = (uint8_t *)ch->mem + sizeof(struct upcie_ring);
	ch->cq = (void *)((uint8_t *)ch->mem + upcie_ipc_channel_cq_offset(cmd));
	ch->cq_slots = (uint8_t *)ch->cq + sizeof(struct upcie_ring);
	ch->id = cmd->channel_id;
	conn->channels[slot] = ch;

	err = dom->channel_open(dom->arg, ch, cmd, nbytes_max - sizeof(*cmd));
	if ((err > 0) && ((size_t)err > nbytes_max - sizeof(*cmd))) {
		err = -EMSGSIZE;
	}
	if (err < 0) {
		upcie_server_channel_free(ch);
		return err;
	}
	reply_fds[(*reply_nfds)++] = ch->memfd;
	reply_fds[(*reply_nfds)++] = ch->wake_peer;

	return (int)sizeof(*cmd) + err;
}

/**
 * Check that a client may use the device a domain command names, as the base
 * checks for its own operations
 *
 * @param srv The server
 * @param conn The client
 * @param dev_index The command's dev_index
 *
 * @return 0, or -ENODEV for a device the server does not have, -EPERM for one
 *         the client has not attached, -EIO for one that failed
 */
static inline int
upcie_server_dev_check(const struct upcie_server *srv, const struct upcie_server_conn *conn,
		       uint32_t dev_index)
{
	if (!upcie_server_dev_present(srv, dev_index)) {
		return -ENODEV;
	}
	if (!(conn->devs & (1ULL << dev_index))) {
		return -EPERM;
	}
	if (srv->devs[dev_index].status.flags & UPCIE_IPC_DEV_FLAG_FAILED) {
		return -EIO;
	}

	return 0;
}

/**
 * Clear UPCIE_IPC_DEV_FLAG_FAILED of a device the domain set up again itself,
 * as after a reset of its own; from a callback, or from any other thread
 *
 * @return 0, -ENODEV for a device the server does not have, or a negative
 *         errno when taking the base's lock failed
 */
static inline int
upcie_server_dev_recovered(struct upcie_server *srv, uint32_t dev_index)
{
	int locked = pthread_mutex_lock(&srv->lock), err;

	if (locked && (locked != EDEADLK)) {
		return -locked;
	}
	err = upcie_server_dev_present(srv, dev_index) ? 0 : -ENODEV;
	if (!err) {
		srv->devs[dev_index].status.flags &= ~UPCIE_IPC_DEV_FLAG_FAILED;
	}
	if (!locked) {
		pthread_mutex_unlock(&srv->lock);
	}

	return err;
}

static inline struct upcie_server_channel *
upcie_server_channel_find(struct upcie_server_conn *conn, uint32_t id)
{
	return (id && (id <= UPCIE_SERVER_CHANNELS_MAX)) ? conn->channels[id - 1] : NULL;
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
	    (cmd.op == UPCIE_IPC_OP_DEVICE_GET_REGION_INFO) || (cmd.op == UPCIE_IPC_OP_ATTACH) ||
	    (cmd.op == UPCIE_IPC_OP_CHANNEL_CREATE) || (cmd.op == UPCIE_IPC_OP_DMA_MAP) ||
	    (cmd.op == UPCIE_IPC_OP_MAP_REPORT) || (cmd.op == UPCIE_IPC_OP_DEVICE_REGION_EXPORT) ||
	    (cmd.op == UPCIE_IPC_OP_DETACH)) {
		if ((cmd.dev_index >= srv->ndevs) ||
		    (!upcie_server_dev_present(srv, cmd.dev_index) &&
		     (cmd.op != UPCIE_IPC_OP_DETACH))) {
			return -ENODEV;
		}
		// ATTACH of a failed device fails, so its reset needs no attachment
		if ((cmd.op != UPCIE_IPC_OP_DEVICE_GET_INFO) && (cmd.op != UPCIE_IPC_OP_ATTACH) &&
		    !(conn->devs & (1ULL << cmd.dev_index)) &&
		    !((cmd.op == UPCIE_IPC_OP_DEVICE_RESET) &&
		      (srv->devs[cmd.dev_index].status.flags & UPCIE_IPC_DEV_FLAG_FAILED))) {
			return -EPERM;
		}
		// A client reports its own mappings and detaches whatever became of
		// the device
		if ((srv->devs[cmd.dev_index].status.flags & UPCIE_IPC_DEV_FLAG_FAILED) &&
		    (cmd.op != UPCIE_IPC_OP_DEVICE_GET_INFO) &&
		    (cmd.op != UPCIE_IPC_OP_DEVICE_RESET) && (cmd.op != UPCIE_IPC_OP_MAP_REPORT) &&
		    (cmd.op != UPCIE_IPC_OP_DETACH)) {
			return -EIO;
		}
		// A mediated client reaches the device only through the server
		if (conn->mediated && ((cmd.op == UPCIE_IPC_OP_DEVICE_RESET) ||
				       (cmd.op == UPCIE_IPC_OP_DEVICE_GET_REGION_INFO) ||
				       (cmd.op == UPCIE_IPC_OP_DEVICE_REGION_EXPORT))) {
			return -EPERM;
		}
	}
	// The arrangement, and with it what the client may do, comes with ATTACH
	if (!conn->arranged &&
	    ((cmd.op == UPCIE_IPC_OP_DMA_MAP) || (cmd.op == UPCIE_IPC_OP_HEAP_ALLOC) ||
	     (cmd.op == UPCIE_IPC_OP_MAP_REPORT))) {
		return -EPERM;
	}

	switch (cmd.op) {
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
		return upcie_server_device_info(srv, conn, cmd.dev_index, (void *)msg, buf_nbytes);

	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO: {
		struct upcie_ipc_region_info *ri = (void *)msg;
		size_t room;
		int fd = -1, n;

		if (!srv->domain.region_info && !srv->devs[cmd.dev_index].device) {
			return -ENOSYS;
		}
		if (ri->info.argsz < sizeof(ri->info)) {
			return -EINVAL;
		}
		room = buf_nbytes - sizeof(*msg);
		if (ri->info.argsz < room) {
			room = ri->info.argsz;
		}
		if (srv->domain.region_info) {
			n = srv->domain.region_info(srv->domain.arg, cmd.dev_index,
						    (struct vfio_region_info *)&ri->info, room,
						    &fd);
		} else {
			n = upcie_device_region_info(srv->devs[cmd.dev_index].device,
						     (struct vfio_region_info *)&ri->info, room,
						     &fd);
		}
		if (n < 0) {
			return n;
		}
		if (fd >= 0) {
			reply_fds[(*reply_nfds)++] = fd;
		}
		return (int)sizeof(*msg) + n;
	}

	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT: {
		struct upcie_ipc_region_export *ex = (void *)msg;
		int fd = -1, err;

		if (!srv->domain.region_export) {
			return -EOPNOTSUPP;
		}
		if (ex->flags || !ex->nbytes || (ex->offset + ex->nbytes < ex->offset)) {
			return -EINVAL;
		}
		if (conn->fds_max < 1) {
			return -EMSGSIZE;
		}
		err = srv->domain.region_export(srv->domain.arg, conn, cmd.dev_index, ex->index,
						ex->offset, ex->nbytes, &fd);
		if (err) {
			return (err < 0) ? err : -EIO;
		}
		if (fd < 0) {
			return -EIO;
		}
		reply_fds[(*reply_nfds)++] = fd;
		return sizeof(*ex);
	}

	case UPCIE_IPC_OP_DEVICE_RESET:
		// A failed device serves no client, so its reset waits for none
		for (int i = 0; !(srv->devs[cmd.dev_index].status.flags & UPCIE_IPC_DEV_FLAG_FAILED) &&
				(i < UPCIE_SERVER_CONNS_MAX);
		     ++i) {
			const struct upcie_server_conn *other = &srv->conns[i];

			if ((other != conn) && (other->sock >= 0) &&
			    (other->devs & (1ULL << cmd.dev_index))) {
				return -EBUSY;
			}
		}
		if (!srv->domain.reset && !srv->devs[cmd.dev_index].device) {
			return -ENOSYS;
		}
		{
			int err = srv->domain.reset
					  ? srv->domain.reset(srv->domain.arg, cmd.dev_index)
					  : upcie_device_reset(srv->devs[cmd.dev_index].device);

			if (err) {
				return err;
			}
			srv->devs[cmd.dev_index].status.flags &= ~UPCIE_IPC_DEV_FLAG_FAILED;
			return (int)sizeof(*msg);
		}

	case UPCIE_IPC_OP_ATTACH: {
		struct upcie_ipc_attach *attach = (void *)msg;
		const int first = !(conn->devs & (1ULL << cmd.dev_index));
		uint8_t want = attach->arrangement, aspace;
		int mediated;

		if (want > UPCIE_IPC_ARRANGEMENT_MEDIATED) {
			return -EINVAL;
		}
		if (conn->arranged && want &&
		    (want != (conn->mediated ? UPCIE_IPC_ARRANGEMENT_MEDIATED
					     : UPCIE_IPC_ARRANGEMENT_DELEGATED))) {
			return -EINVAL;
		}
		if (conn->mediated && (want == UPCIE_IPC_ARRANGEMENT_DELEGATED)) {
			return -EPERM;
		}
		// As upcie_server_adopt() refuses to admit one
		if (!conn->mediated && (want == UPCIE_IPC_ARRANGEMENT_MEDIATED) &&
		    !srv->pin_max_nbytes) {
			return -EOPNOTSUPP;
		}
		mediated = conn->mediated || (want == UPCIE_IPC_ARRANGEMENT_MEDIATED);
		// The most the reply can pass, before the domain chooses the address space
		if (!mediated &&
		    ((uint32_t)((srv->heap != NULL) + (srv->aspace_fd >= 0)) > conn->fds_max)) {
			return -EMSGSIZE;
		}
		if (!mediated && srv->heap && upcie_server_heap_seal(srv)) {
			return -EPERM;
		}
		if (first) {
			conn->aspaces[cmd.dev_index] = srv->devs[cmd.dev_index].status.aspace;
		}
		// The domain counts each device a client attaches to once
		if (srv->domain.attach && first) {
			int err = srv->domain.attach(srv->domain.arg, conn, cmd.dev_index,
						     mediated ? UPCIE_IPC_ARRANGEMENT_MEDIATED
							      : UPCIE_IPC_ARRANGEMENT_DELEGATED);

			if (err) {
				conn->aspaces[cmd.dev_index] = 0;
				return err;
			}
		}
		aspace = conn->aspaces[cmd.dev_index];
		conn->mediated = mediated;
		conn->arranged = 1;

		memset((uint8_t *)attach + sizeof(*msg), 0, sizeof(*attach) - sizeof(*msg));
		conn->devs |= 1ULL << cmd.dev_index;
		attach->ioas_id = srv->aspaces[aspace].ioas_id;
		attach->aspace_kind = srv->aspaces[aspace].kind;
		attach->iova_policy = srv->aspaces[aspace].iova_policy;
		attach->aspace = aspace;
		attach->arrangement = UPCIE_IPC_ARRANGEMENT_DELEGATED;
		snprintf(attach->bdf, sizeof(attach->bdf), "%s",
			 srv->devs[cmd.dev_index].status.bdf);
		// Every client shares the heap, and the address space reaches it all
		if (conn->mediated) {
			attach->iova_policy = UPCIE_IPC_IOVA_POLICY_ALLOC;
			attach->arrangement = UPCIE_IPC_ARRANGEMENT_MEDIATED;
			return sizeof(*attach);
		}
		if (srv->heap && (srv->aspace_flags[aspace] & UPCIE_SERVER_ASPACE_HEAP)) {
			attach->heap_nbytes = srv->heap->dmem->size;
			attach->heap_desc_offset = srv->heap_desc_offset;
			reply_fds[(*reply_nfds)++] = srv->heap->dmem->fd;
		}
		if (!aspace && (srv->aspace_fd >= 0)) {
			attach->aspace_fd = 1;
			reply_fds[(*reply_nfds)++] = srv->aspace_fd;
		}
		return sizeof(*attach);
	}

	case UPCIE_IPC_OP_DETACH:
		for (int i = 0; i < UPCIE_SERVER_CHANNELS_MAX; ++i) {
			if (conn->channels[i] && (conn->channels[i]->dev_index == cmd.dev_index)) {
				return -EBUSY;
			}
		}
		if (srv->domain.detach) {
			int err = srv->domain.detach(srv->domain.arg, conn, cmd.dev_index);

			if (err) {
				return err;
			}
		}
		conn->devs &= ~(1ULL << cmd.dev_index);
		conn->aspaces[cmd.dev_index] = 0;
		return sizeof(*msg);

	case UPCIE_IPC_OP_HEAP_ALLOC:
	case UPCIE_IPC_OP_HEAP_FREE: {
		struct upcie_ipc_heap_alloc *alloc = (void *)msg;
		struct upcie_server_map *map;

		if (!srv->heap || conn->mediated) {
			return -EOPNOTSUPP;
		}
		if (cmd.op == UPCIE_IPC_OP_HEAP_FREE) {
			for (uint32_t i = 0; i < conn->nmaps; ++i) {
				map = &conn->maps[i];
				if (map->used && (map->status.kind == UPCIE_IPC_MAP_KIND_HEAP) &&
				    (map->heap_offset == alloc->offset)) {
					if (upcie_server_region_retire(map)) {
						return -EBUSY;
					}
					upcie_server_heap_free(srv, conn, map->heap_offset);
					map->used = 0;
					return sizeof(*msg);
				}
			}
			return -ENOENT;
		}
		{
			uint64_t offset = 0, nbytes = 0;
			int err, heaped = 0;

			// Only a client the heap was passed to can use it
			for (uint32_t d = 0; d < srv->ndevs; ++d) {
				heaped |= (conn->devs & (1ULL << d)) &&
					  (srv->aspace_flags[conn->aspaces[d]] &
					   UPCIE_SERVER_ASPACE_HEAP);
			}
			if (!heaped) {
				return -EOPNOTSUPP;
			}
			if (!alloc->nbytes || (alloc->align & (alloc->align - 1))) {
				return -EINVAL;
			}
			if (alloc->nbytes > srv->heap->dmem->size) {
				return -ENOMEM;
			}
			err = upcie_server_heap_alloc(srv, conn, alloc->nbytes, alloc->align,
						      &offset, &nbytes);
			if (err) {
				return err;
			}
			map = upcie_server_map_add(conn, UPCIE_IPC_MAP_KIND_HEAP,
						   dmamem_heap_at_iova(srv->heap, offset), nbytes);
			if (!map) {
				upcie_server_heap_free(srv, conn, offset);
				return -ENOSPC;
			}
			map->heap_offset = offset;
			if (srv->heap->dmem->translator == DMAMEM_XLATE_LUT) {
				map->lut = srv->heap->dmem;
			}
			alloc->offset = offset;
			alloc->region = upcie_server_region_set(
				conn, map, UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE);
			return sizeof(*alloc);
		}
	}

	case UPCIE_IPC_OP_DMA_MAP: {
		struct upcie_ipc_dma_map *dma = (void *)msg;
		const uint8_t aspace = conn->aspaces[cmd.dev_index];
		const struct upcie_ipc_status_aspace *as = &srv->aspaces[aspace];
		enum upcie_ipc_iova_policy policy =
			(conn->mediated || ((as->iova_policy == UPCIE_IPC_IOVA_POLICY_VA) &&
					    (dma->flags & UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA)))
				? UPCIE_IPC_IOVA_POLICY_ALLOC
				: as->iova_policy;
		struct upcie_server_map *map;
		uint64_t iova, desc_offset = 0, pinned = 0;
		struct stat st = {0};
		int err;

		if (!srv->ops.dma_map) {
			return -EOPNOTSUPP;
		}
		if ((dma->argsz < sizeof(*dma) - sizeof(dma->hdr)) ||
		    (dma->argsz > cmd.nbytes - sizeof(dma->hdr)) || (nfds != 1) || !dma->size ||
		    (dma->flags &
		     ~(UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE |
		       UPCIE_IPC_DMA_MAP_FLAG_DMABUF | UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA)) ||
		    !(dma->flags & (UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE)) ||
		    (dma->page_size & (dma->page_size - 1)) ||
		    ((policy == UPCIE_IPC_IOVA_POLICY_VA) &&
		     (dma->address + dma->size < dma->address))) {
			return -EINVAL;
		}
		// The device must not reach memory in a way the client cannot.
		// F_GET_SEALS succeeds on shmem and hugetlbfs memory only, and like
		// F_GETFL makes no call into a file system, which for a client's
		// FUSE file could stall the server; anything else may only be a
		// dma-buf, whose exporter decides, and which the mapper verifies
		{
			int fl = fcntl(fds[0], F_GETFL), seals = fcntl(fds[0], F_GET_SEALS);
			int write_seals = F_SEAL_WRITE | F_SEAL_FUTURE_WRITE;

			if ((seals < 0) ? !(dma->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF)
					: ((fl < 0) ||
					   ((dma->flags & UPCIE_IPC_DMA_MAP_FLAG_READ) &&
					    ((fl & O_ACCMODE) == O_WRONLY)) ||
					   ((dma->flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) &&
					    (((fl & O_ACCMODE) != O_RDWR) || (seals & write_seals))))) {
				return -EACCES;
			}
			// Where no IOMMU translates, a mediated client's memory needs a pin,
			// told by F_GET_SEALS and not by the client's flag
			if (conn->mediated && (seals >= 0) && !srv->ops.holds_pages &&
			    ((as->kind == UPCIE_IPC_ASPACE_KIND_NONE) ||
			     (srv->aspace_flags[aspace] & UPCIE_SERVER_ASPACE_UNTRANSLATED))) {
				return -EOPNOTSUPP;
			}
		}
		iova = dma->address;
		if ((policy == UPCIE_IPC_IOVA_POLICY_VA) &&
		    upcie_server_map_overlaps(srv, aspace, iova, dma->size)) {
			return -EEXIST;
		}
		if (srv->pin_max_nbytes) {
			for (uint32_t i = 0; i < conn->nmaps; ++i) {
				const struct upcie_server_map *m = &conn->maps[i];

				if (m->used && !m->reported &&
				    ((m->status.kind == UPCIE_IPC_MAP_KIND_HOST_FD) ||
				     (m->status.kind == UPCIE_IPC_MAP_KIND_DMABUF))) {
					pinned += m->status.nbytes;
				}
			}
			if ((dma->size > srv->pin_max_nbytes) ||
			    (pinned > srv->pin_max_nbytes - dma->size)) {
				return -EDQUOT;
			}
		}
		map = upcie_server_map_add(conn,
					   (dma->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF)
						   ? UPCIE_IPC_MAP_KIND_DMABUF
						   : UPCIE_IPC_MAP_KIND_HOST_FD,
					   iova, dma->size);
		if (!map) {
			return -ENOSPC;
		}
		map->dev_index = dma->hdr.dev_index;
		map->status.aspace = aspace;
		err = srv->ops.dma_map(srv->ops.arg, fds[0], dma, aspace, policy, &iova,
				       &desc_offset, &map->cookie);
		if (err) {
			map->used = 0;
			return err;
		}
		map->status.iova = iova;
		// The mapper took the descriptor as memory or a dma-buf, so fstat()
		// reaches no file system of the client's
		if ((dma->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) && fstat(fds[0], &st)) {
			err = -errno;
			// As in the release, a mapping the unmap fails to remove is left
			// to the address space
			if (srv->ops.dma_unmap) {
				srv->ops.dma_unmap(srv->ops.arg, map);
			}
			map->used = 0;
			return err;
		}
		map->status.st_dev = (uint64_t)st.st_dev;
		map->status.st_ino = (uint64_t)st.st_ino;
		map->desc_offset = desc_offset;
		dma->region = upcie_server_region_set(conn, map, dma->flags);
		// A mediated client names memory by region; without an IOMMU the
		// address and the description are physical addresses. In a device's
		// own addresses, its translation confines the client
		dma->address =
			(conn->mediated && (as->kind != UPCIE_IPC_ASPACE_KIND_DEVICE)) ? 0 : iova;
		dma->desc_offset = conn->mediated ? UPCIE_IPC_DMA_MAP_NO_DESC : desc_offset;
		dma->_rsvd = 0;
		return sizeof(*dma);
	}

	case UPCIE_IPC_OP_DMA_UNMAP: {
		struct upcie_ipc_dma_unmap *unmap = (void *)msg;
		struct upcie_server_map *map;
		int err;

		if (unmap->argsz < sizeof(*unmap) - sizeof(unmap->hdr)) {
			return -EINVAL;
		}
		map = upcie_server_region_find(conn, unmap->region);
		if (!map || map->reported ||
		    ((map->status.kind != UPCIE_IPC_MAP_KIND_HOST_FD) &&
		     (map->status.kind != UPCIE_IPC_MAP_KIND_DMABUF))) {
			return -ENOENT;
		}
		if (upcie_server_region_retire(map)) {
			return -EBUSY;
		}
		err = srv->ops.dma_unmap ? srv->ops.dma_unmap(srv->ops.arg, map) : 0;
		if (err) {
			__atomic_fetch_or(&map->region_state, UPCIE_SERVER_REGION_VALID,
					  __ATOMIC_RELEASE);
			return err;
		}
		map->used = 0;
		return sizeof(*msg);
	}

	case UPCIE_IPC_OP_MAP_REPORT: {
		struct upcie_ipc_map_report *rep = (void *)msg;
		const uint32_t access = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE;
		const uint8_t aspace = conn->aspaces[rep->hdr.dev_index];
		const uint64_t *pages = (const uint64_t *)(rep + 1);
		struct upcie_server_map *map;
		int page_shift = 0, unsupported;

		// Without an IOMMU the client reports physical addresses; with one it
		// maps through the descriptor of aspaces[0], which only clients of its
		// devices get
		if (srv->aspaces[aspace].kind == UPCIE_IPC_ASPACE_KIND_NONE) {
			unsupported = !rep->npages && !rep->removed;
		} else {
			unsupported = rep->npages || (srv->aspace_fd < 0) || aspace;
		}
		if (conn->mediated || unsupported) {
			return -EOPNOTSUPP;
		}
		// A report by physical addresses is listed at its first address, and
		// its iova is not read
		if (!rep->nbytes ||
		    ((!rep->npages || rep->removed) && (rep->nbytes > UINT64_MAX - rep->iova)) ||
		    (rep->flags & ~access) ||
		    ((rep->kind != UPCIE_IPC_MAP_KIND_HOST) &&
		     (rep->kind != UPCIE_IPC_MAP_KIND_DMABUF))) {
			return -EINVAL;
		}
		if (rep->removed) {
			for (uint32_t i = 0; i < conn->nmaps; ++i) {
				int overlaps = 0, err;

				map = &conn->maps[i];
				if (!map->used || (map->status.aspace != aspace) ||
				    (map->status.kind != rep->kind) ||
				    (map->status.iova != rep->iova) ||
				    (map->status.nbytes != rep->nbytes) || !map->reported) {
					continue;
				}
				if (upcie_server_region_retire(map)) {
					return -EBUSY;
				}
				if (!map->pages) {
					// The client unmapped it itself, against the rules,
					// and the range went to another mapping
					map->used = 0;
					overlaps = upcie_server_map_overlaps(
						srv, aspace, rep->iova, rep->nbytes);
					map->used = 1;
				}
				err = overlaps ? -EBUSY : 0;
				if (!err && !map->pages && srv->ops.dma_unmap) {
					err = srv->ops.dma_unmap(srv->ops.arg, map);
				}
				if (err) {
					__atomic_fetch_or(&map->region_state,
							  UPCIE_SERVER_REGION_VALID,
							  __ATOMIC_RELEASE);
					return err;
				}
				upcie_server_map_clear(map);
				rep->region = 0;
				return sizeof(*rep);
			}
			return -ENOENT;
		}
		if (rep->npages) {
			const uint64_t page_nbytes = rep->page_nbytes;

			if ((rep->kind != UPCIE_IPC_MAP_KIND_HOST) || (page_nbytes < 4096) ||
			    (page_nbytes & (page_nbytes - 1)) ||
			    (rep->npages != (rep->nbytes + page_nbytes - 1) / page_nbytes) ||
			    (rep->hdr.nbytes <
			     sizeof(*rep) + (uint64_t)rep->npages * sizeof(*pages))) {
				return -EINVAL;
			}
			for (uint32_t i = 0; i < rep->npages; ++i) {
				if (!pages[i] || (pages[i] & (page_nbytes - 1))) {
					return -EINVAL;
				}
			}
			if (rep->nbytes > UINT64_MAX - pages[0]) {
				return -EINVAL;
			}
			while ((1ULL << page_shift) < page_nbytes) {
				page_shift += 1;
			}
		} else if (upcie_server_map_overlaps(srv, 0, rep->iova, rep->nbytes)) {
			// The release unmaps it, which must not reach another mapping
			return -EEXIST;
		}
		map = upcie_server_map_add(conn, (uint8_t)rep->kind,
					   rep->npages ? pages[0] : rep->iova, rep->nbytes);
		if (!map) {
			return -ENOSPC;
		}
		if (rep->npages) {
			map->pages = malloc(rep->npages * sizeof(*pages));
			if (!map->pages) {
				map->used = 0;
				return -ENOMEM;
			}
			memcpy(map->pages, pages, rep->npages * sizeof(*pages));
			map->page_shift = (uint32_t)page_shift;
		}
		map->dev_index = rep->hdr.dev_index;
		map->status.aspace = aspace;
		map->status.st_dev = rep->st_dev;
		map->status.st_ino = rep->st_ino;
		map->reported = 1;
		rep->region = upcie_server_region_set(conn, map, rep->flags ? rep->flags : access);
		return sizeof(*rep);
	}

	case UPCIE_IPC_OP_STATUS:
		if (conn->mediated) {
			return -EPERM;
		}
		return upcie_server_status_fill(srv, conn, msg, buf_nbytes);

	case UPCIE_IPC_OP_DOMAIN:
		if (!srv->domain.handle) {
			return -ENOSYS;
		}
		return srv->domain.handle(srv->domain.arg, conn, msg, buf_nbytes, fds, nfds,
					  reply_fds, reply_nfds);

	case UPCIE_IPC_OP_CHANNEL_CREATE:
		return upcie_server_channel_create(srv, conn, (void *)msg, buf_nbytes, reply_fds,
						   reply_nfds);

	case UPCIE_IPC_OP_CHANNEL_DESTROY: {
		struct upcie_ipc_channel_info *chan = (void *)msg;
		struct upcie_server_channel *ch = upcie_server_channel_find(conn, chan->channel_id);
		int err;

		if (!ch) {
			return -ENOENT;
		}
		err = srv->domain.channel_close(srv->domain.arg, ch);
		if (err == -EINPROGRESS) {
			conn->owed_channel = ch;
			return err;
		}
		// A domain that did not close it may still take from it; it is freed
		// at release
		if (err) {
			return err;
		}
		upcie_server_channel_free(ch);
		return (int)sizeof(*msg);
	}

	default:
		return -ENOSYS;
	}
}

/**
 * Handle a device's request or error interrupt, as the domain's dev_request
 * and dev_error say; with the base's lock held
 */
static inline int
upcie_server_dev_irq(struct upcie_server *srv, uint32_t dev_index, int fd)
{
	struct upcie_server_dev *d = &srv->devs[dev_index];
	struct upcie_device *device = d->device;
	uint64_t count;

	if ((read(fd, &count, sizeof(count)) < 0) && (errno != EAGAIN)) {
		return -errno;
	}
	if (fd == d->err_fd) {
		upcie_server_dev_fail(srv, dev_index);
		if (srv->domain.dev_error) {
			srv->domain.dev_error(srv->domain.arg, dev_index);
		}
		return 0;
	}
	if (srv->domain.dev_request) {
		srv->domain.dev_request(srv->domain.arg, dev_index, device);
	}

	return 0;
}

static inline int
upcie_server_step_locked(struct upcie_server *srv, int fd, short revents)
{
	struct upcie_ipc_hdr *msg = (void *)srv->buf;
	struct upcie_server_conn *conn = NULL;
	int fds[UPCIE_IPC_RECV_FDS_MAX], reply_fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0, reply_nfds = 0;
	struct upcie_ipc_hdr cmd;
	int n, err, close_after = 0, exported = -1;

	if (fd == srv->sock) {
		int sock;

		if (!upcie_server_parking_room(srv)) {
			return 0;
		}
		sock = accept4(srv->sock, NULL, NULL, SOCK_CLOEXEC);
		if (sock < 0) {
			return ((errno == EAGAIN) || (errno == EINTR)) ? 0 : -errno;
		}
		err = upcie_server_adopt(srv, sock);
		return (err == -EPERM) ? 0 : err;
	}

	for (uint32_t i = 0; i < srv->ndevs; ++i) {
		if (srv->devs[i].device && (fd >= 0) &&
		    ((fd == srv->devs[i].req_fd) || (fd == srv->devs[i].err_fd))) {
			return upcie_server_dev_irq(srv, i, fd);
		}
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
		} else if (!conn->out_head) {
			if (queued && srv->domain.drained) {
				srv->domain.drained(srv->domain.arg, conn);
			}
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
	if (!(revents & POLLIN) || upcie_server_closes_full(srv, conn) ||
	    !upcie_server_parking_room(srv)) {
		return 0;
	}

	err = upcie_ipc_recv_all(conn->sock, msg, conn->msg_nbytes_max, fds, &nfds, MSG_DONTWAIT);
	if (!err && (nfds > conn->fds_max)) {
		err = -EPROTO;
	}
	if (err) {
		upcie_server_fds_close(srv, conn->cred.uid, fds, &nfds);
	}
	if (err == -EAGAIN) {
		return 0;
	}
	if (err) {
		upcie_server_release(srv, conn);
		return 0;
	}
	cmd = *msg;
	conn->error_text[0] = '\0';

	if (((cmd.flags & UPCIE_IPC_HDR_TYPE_MASK) != UPCIE_IPC_HDR_TYPE_COMMAND) ||
	    (cmd.flags & UPCIE_IPC_HDR_FLAG_ERROR)) {
		n = -EPROTO;
		close_after = 1;
	} else if ((cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) &&
		   ((cmd.op != UPCIE_IPC_OP_DOMAIN) || !conn->version_done || conn->observer)) {
		upcie_server_fds_close(srv, conn->cred.uid, fds, &nfds);
		upcie_server_release(srv, conn);
		return 0;
	} else if (cmd.op == UPCIE_IPC_OP_VERSION) {
		struct upcie_ipc_version *version = (void *)msg;
		uint32_t nbytes_max = (srv->msg_nbytes_max < sizeof(srv->buf))
					      ? srv->msg_nbytes_max
					      : (uint32_t)sizeof(srv->buf);
		uint32_t fds_max =
			(srv->fds_max < UPCIE_IPC_FDS_MAX) ? srv->fds_max : UPCIE_IPC_FDS_MAX;

		// A failed VERSION carries the server's version and limits; the buffer
		// past a short command holds an earlier message
		if (cmd.nbytes < sizeof(*version)) {
			memset((uint8_t *)msg + cmd.nbytes, 0, sizeof(*version) - cmd.nbytes);
		}
		if (conn->version_done || (cmd.nbytes < sizeof(*version))) {
			n = (int)upcie_server_version_refuse(
				version, nbytes_max, fds_max,
				conn->version_done ? -EPROTO : -EINVAL, NULL, version);
			close_after = 1;
			upcie_server_fds_close(srv, conn->cred.uid, fds, &nfds);
			goto send;
		} else {
			if (version->flags & UPCIE_IPC_VERSION_FLAG_OBSERVER) {
				conn->observer = 1;
			}
			err = upcie_server_version_reply(
				version, nbytes_max, fds_max, srv->pgsizes,
				srv->domain.name ? srv->domain.name : "",
				conn->observer ? UPCIE_IPC_VERSION_FLAG_OBSERVER : 0, version,
				&conn->msg_nbytes_max, &conn->fds_max);
			conn->version_done = !err;
			close_after = (err != 0);
			n = (int)version->hdr.nbytes;
			upcie_server_fds_close(srv, conn->cred.uid, fds, &nfds);
			goto send;
		}
	} else if (!conn->version_done) {
		n = -EPROTO;
		close_after = 1;
	} else if (conn->observer && !upcie_ipc_op_observable(cmd.op) &&
		   !((cmd.op == UPCIE_IPC_OP_DOMAIN) && srv->domain.observable)) {
		n = -EPERM;
	} else if (cmd.nbytes < upcie_ipc_op_cmd_nbytes(cmd.op)) {
		n = -EINVAL;
	} else {
		n = upcie_server_dispatch(srv, conn, msg, fds, nfds, reply_fds, &reply_nfds);
		if ((cmd.op == UPCIE_IPC_OP_DEVICE_REGION_EXPORT) && reply_nfds) {
			exported = reply_fds[0];
		}
		if ((n >= 0) && (reply_nfds > conn->fds_max)) {
			n = -EMSGSIZE;
		}
	}

	upcie_server_fds_close(srv, conn->cred.uid, fds, &nfds);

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
		upcie_server_error_text_put(conn, msg, sizeof(srv->buf));
		reply_nfds = 0;
	} else {
		upcie_server_reply_init(msg, &cmd, (uint32_t)n);
	}

send:
	msg->nfds = reply_nfds;
	err = upcie_server_out_send(srv, conn, msg, reply_fds, 0);
	// The reply passed the channel's memory, or a duplicate waits in the outbox
	if ((cmd.op == UPCIE_IPC_OP_CHANNEL_CREATE) && reply_nfds) {
		struct upcie_server_channel *ch = upcie_server_channel_find(
			conn, ((struct upcie_ipc_channel_info *)msg)->channel_id);

		if (ch && (ch->memfd >= 0)) {
			close(ch->memfd);
			ch->memfd = -1;
		}
		if (ch && (ch->wake_peer >= 0)) {
			close(ch->wake_peer);
			ch->wake_peer = -1;
		}
	}
	if (exported >= 0) {
		close(exported);
	}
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
		if (srv->nparked) {
			pthread_mutex_lock(&srv->lock);
			upcie_server_parked_close(srv, 0);
			pthread_mutex_unlock(&srv->lock);
		}
		return 0;
	}

	pthread_mutex_lock(&srv->lock);
	err = upcie_server_step_locked(srv, fd, revents);
	pthread_mutex_unlock(&srv->lock);

	return err;
}

/**
 * Do what the owed command does once answered with err: a reset that
 * succeeded clears the device's failure, and a destroy frees its channel only
 * when it succeeded, as when answered at once
 */
static inline void
upcie_server_owed_answered(struct upcie_server *srv, struct upcie_server_conn *conn, int err)
{
	if (conn->owed_channel) {
		if (!err) {
			upcie_server_channel_free(conn->owed_channel);
		}
		conn->owed_channel = NULL;
	}
	if (!err && !conn->closing && (conn->owed_cmd.op == UPCIE_IPC_OP_DEVICE_RESET) &&
	    (conn->owed_cmd.dev_index < srv->ndevs)) {
		srv->devs[conn->owed_cmd.dev_index].status.flags &= ~UPCIE_IPC_DEV_FLAG_FAILED;
	}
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
		upcie_server_owed_answered(srv, conn, 0);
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
	// The client is answered with the error, so the command did not succeed
	upcie_server_owed_answered(srv, conn, refused);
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
 * client's mappings, frees its heap memory and ends the connection, and a
 * negative err has it stop the client's devices first, as release's own
 * failure does; after a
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
	union {
		struct upcie_ipc_hdr hdr;
		uint8_t buf[sizeof(struct upcie_ipc_hdr) + UPCIE_IPC_ERROR_TEXT_NBYTES];
	} reply;
	int rc;

	rc = pthread_mutex_lock(&srv->lock);
	if (rc) {
		return -rc;
	}
	if (!conn->owed) {
		pthread_mutex_unlock(&srv->lock);
		return -EINVAL;
	}
	upcie_server_owed_answered(srv, conn, err);
	if (conn->closing) {
		upcie_server_release_finish(srv, conn, err < 0);
	} else if (conn->owed_cmd.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) {
		if (err) {
			shutdown(conn->sock, SHUT_RDWR);
		}
		conn->owed = 0;
	} else {
		if (err) {
			upcie_server_reply_error(&reply.hdr, &conn->owed_cmd, err);
			upcie_server_error_text_put(conn, &reply.hdr, sizeof(reply));
		} else {
			upcie_server_reply_init(&reply.hdr, &conn->owed_cmd, sizeof(reply.hdr));
		}
		rc = upcie_server_out_send(srv, conn, &reply.hdr, NULL, 0);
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
 * The room upcie_server_channel_take() gives each request: the slots of the
 * longest request the channel takes
 */
static inline size_t
upcie_server_channel_entry_nbytes(const struct upcie_server_channel *ch)
{
	return (size_t)ch->sq_entry_slots_max * ch->sq_slot_nbytes;
}

/**
 * Take requests from a channel's submission ring
 *
 * Copies up to max requests into entries, one per
 * upcie_server_channel_entry_nbytes(), each its nslots slots long, as many as
 * the ring holds and the channel's free credits allow, and gives their slots
 * back to the client. A channel has a credit per slot of its completion ring,
 * and a request takes one whatever its slots; a domain that lets the device
 * hold fewer requests of a channel passes a smaller max. Called by the
 * domain's taker; the domain checks each copy, and completes every request it
 * took exactly once.
 *
 * @return The requests taken, or -EPROTO when the client broke the rules of
 *         its rings, after which the domain stops taking from the channel and
 *         ends the connection with upcie_server_channel_broken()
 */
static inline int
upcie_server_channel_take(struct upcie_server_channel *ch, void *entries, uint32_t max)
{
	const size_t stride = upcie_server_channel_entry_nbytes(ch), ssz = ch->sq_slot_nbytes;
	uint64_t tail = __atomic_load_n(&ch->sq->prod.tail, __ATOMIC_ACQUIRE);
	uint64_t cq_head = __atomic_load_n(&ch->cq->cons.head, __ATOMIC_ACQUIRE);
	uint64_t avail64 = tail - ch->sq_head, unconsumed64 = ch->cq_tail - cq_head;
	uint32_t avail, held, credits, n = 0, used = 0;

	if ((avail64 > ch->sq_nslots) || (unconsumed64 > ch->cq_nslots)) {
		return -EPROTO;
	}
	avail = (uint32_t)avail64;
	held = ch->inflight + (uint32_t)unconsumed64;
	credits = (held < ch->cq_nslots) ? ch->cq_nslots - held : 0;

	while ((n < max) && (n < credits) && (used < avail)) {
		uint8_t *out = (uint8_t *)entries + (size_t)n * stride;
		uint16_t nslots;

		// The length is read from the copy, which the client cannot change
		memcpy(out, upcie_ring_slot(ch->sq_slots, ch->sq_nslots, ssz, ch->sq_head + used),
		       ssz);
		memcpy(&nslots, out + offsetof(struct upcie_ring_req, nslots), sizeof(nslots));
		if (!nslots || (nslots > ch->sq_entry_slots_max) || (nslots > avail - used)) {
			return -EPROTO;
		}
		for (uint32_t j = 1; j < nslots; ++j) {
			memcpy(out + j * ssz,
			       upcie_ring_slot(ch->sq_slots, ch->sq_nslots, ssz,
					       ch->sq_head + used + j),
			       ssz);
		}
		used += nslots;
		n += 1;
	}
	ch->sq_head += used;
	ch->inflight += n;
	if (n) {
		__atomic_store_n(&ch->sq->cons.head, ch->sq_head, __ATOMIC_RELEASE);
	}

	return (int)n;
}

/**
 * Place the completion of a request taken from a channel
 *
 * The completion, cq_slot_nbytes long and starting with struct
 * upcie_ring_cpl, reaches the client with upcie_server_channel_publish().
 * The credits leave room for it, so this never waits for the client.
 */
static inline void
upcie_server_channel_complete(struct upcie_server_channel *ch, const void *cpl)
{
	memcpy(upcie_ring_slot(ch->cq_slots, ch->cq_nslots, ch->cq_slot_nbytes, ch->cq_tail), cpl,
	       ch->cq_slot_nbytes);
	ch->cq_tail += 1;
	ch->inflight -= 1;
}

/**
 * Make the completions placed since the last call visible to the client, and
 * wake it when it asked to be woken and tail reached the count it waits for
 *
 * The wake-up is a message on the channel's wake socket, sent without
 * waiting; when the client's end holds as many as it takes, a wake-up waits
 * there already. Takes no lock.
 */
static inline void
upcie_server_channel_publish(struct upcie_server_channel *ch)
{
	uint32_t flags;

	if (ch->cq_published == ch->cq_tail) {
		return;
	}
	ch->cq_published = ch->cq_tail;
	__atomic_store_n(&ch->cq->prod.tail, ch->cq_tail, __ATOMIC_SEQ_CST);
	flags = __atomic_load_n(&ch->cq->cons.flags, __ATOMIC_SEQ_CST);
	if (!(flags & UPCIE_RING_FLAG_NEED_WAKEUP)) {
		return;
	}
	if ((flags & UPCIE_RING_FLAG_WAKE_AT) &&
	    (ch->cq_tail < __atomic_load_n(&ch->cq->cons.wake_at, __ATOMIC_ACQUIRE))) {
		return;
	}
	{
		ssize_t UPCIE_UNUSED(rc) = send(ch->wake_fd, "", 1, MSG_DONTWAIT | MSG_NOSIGNAL);
	}
}

/**
 * The descriptor the taker polls for POLLIN while it waits for the client
 */
static inline int
upcie_server_channel_wake_fd(const struct upcie_server_channel *ch)
{
	return ch->wake_fd;
}

/**
 * Take the wake-ups the client sent on the channel's wake socket
 *
 * Reads at most UPCIE_SERVER_WAKES_MAX of them, without waiting, so a client
 * that keeps sending does not occupy the taker.
 *
 * @return The wake-ups taken, or -EPROTO when the client closed or shut its
 *         end, or sent an empty message, which reads alike; the domain then
 *         ends the connection with upcie_server_channel_broken()
 */
static inline int
upcie_server_channel_drain(struct upcie_server_channel *ch)
{
	int n = 0;

	while (n < UPCIE_SERVER_WAKES_MAX) {
		char byte;
		ssize_t rc = recv(ch->wake_fd, &byte, 1, MSG_DONTWAIT);

		if (rc > 0) {
			n += 1;
			continue;
		}
		if (!rc) {
			return -EPROTO;
		}
		if (errno == EINTR) {
			continue;
		}
		break;
	}

	return n;
}

#define UPCIE_SERVER_CHANNEL_WAITS_SQ 0x1     ///< For a request in the submission ring
#define UPCIE_SERVER_CHANNEL_WAITS_CREDIT 0x2 ///< For the client to take completions

static inline uint32_t
upcie_server_channel_waits_for(const struct upcie_server_channel *ch)
{
	uint64_t tail = __atomic_load_n(&ch->sq->prod.tail, __ATOMIC_SEQ_CST);
	uint64_t cq_head = __atomic_load_n(&ch->cq->cons.head, __ATOMIC_SEQ_CST);
	uint32_t want = 0;

	if (tail == ch->sq_head) {
		want |= UPCIE_SERVER_CHANNEL_WAITS_SQ;
	}
	if (ch->inflight + (ch->cq_tail - cq_head) >= ch->cq_nslots) {
		want |= UPCIE_SERVER_CHANNEL_WAITS_CREDIT;
	}

	return want;
}

static inline void
upcie_server_channel_flags_set(struct upcie_server_channel *ch, uint32_t want, int memorder)
{
	__atomic_store_n(&ch->sq->cons.flags,
			 (want & UPCIE_SERVER_CHANNEL_WAITS_SQ) ? UPCIE_RING_FLAG_NEED_WAKEUP : 0,
			 memorder);
	__atomic_store_n(&ch->cq->prod.flags,
			 (want & UPCIE_SERVER_CHANNEL_WAITS_CREDIT) ? UPCIE_RING_FLAG_NEED_WAKEUP
								    : 0,
			 memorder);
}

/**
 * Ask the client to wake the taker, before the taker waits
 *
 * Sets UPCIE_RING_FLAG_NEED_WAKEUP in the submission ring's consumer line
 * when the ring is empty, and in the completion ring's producer line when
 * every credit is held, and looks again at what the taker depends on.
 *
 * A wake-up the client sends after this call waits on the channel's wake
 * socket, so the taker loses none by polling upcie_server_channel_wake_fd()
 * after it.
 *
 * @return 1 when the taker can take nothing and may wait for a wake-up, 0
 *         when it might take a request, and the flags are cleared again
 */
static inline int
upcie_server_channel_idle(struct upcie_server_channel *ch)
{
	uint32_t want = upcie_server_channel_waits_for(ch);

	if (!want) {
		return 0;
	}
	upcie_server_channel_flags_set(ch, want, __ATOMIC_SEQ_CST);
	if (upcie_server_channel_waits_for(ch) == want) {
		return 1;
	}
	upcie_server_channel_flags_set(ch, 0, __ATOMIC_RELAXED);

	return 0;
}

/**
 * Clear the flags of upcie_server_channel_idle(), once the taker resumes
 */
static inline void
upcie_server_channel_resume(struct upcie_server_channel *ch)
{
	upcie_server_channel_flags_set(ch, 0, __ATOMIC_RELAXED);
}

/**
 * End the connection of a client that broke the rules of its rings
 *
 * May be called from the taker. The base sees the connection end at its next
 * poll and releases the client, the domain's release first.
 */
static inline void
upcie_server_channel_broken(struct upcie_server_channel *ch)
{
	shutdown(ch->conn->sock, SHUT_RDWR);
}

/**
 * Map memory passed in UPCIE_IPC_OP_DMA_MAP into the IOAS of srv->iommufd
 *
 * The dma_map of struct upcie_server_aspace_ops that upcie_server_use_iommufd()
 * sets, with the server as arg. The IOAS holds the memory by the file, so the
 * descriptor may be closed after. The kernel takes a memfd, or a dma-buf that
 * vfio-pci exported, and answers anything else without calling into a file
 * system.
 */
static inline int
upcie_server_iommufd_dma_map(void *arg, int fd, const struct upcie_ipc_dma_map *cmd,
			     uint8_t UPCIE_UNUSED(aspace), enum upcie_ipc_iova_policy policy,
			     uint64_t *iova, uint64_t *desc_offset, uint64_t *UPCIE_UNUSED(cookie))
{
#ifdef UPCIE_HAVE_IOMMUFD
	struct upcie_server *srv = arg;
	uint32_t flags = 0;

	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_READ) {
		flags |= IOMMU_IOAS_MAP_READABLE;
	}
	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) {
		flags |= IOMMU_IOAS_MAP_WRITEABLE;
	}
	if (!flags) {
		return -EINVAL;
	}
	if (policy == UPCIE_IPC_IOVA_POLICY_VA) {
		flags |= IOMMU_IOAS_MAP_FIXED_IOVA;
		*iova = cmd->address;
	}
	*desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;

	return iommufd_ioas_map_file(srv->iommufd, fd, cmd->offset, cmd->size, flags, iova);
#else
	(void)arg;
	(void)fd;
	(void)cmd;
	(void)policy;
	(void)iova;
	(void)desc_offset;

	return -ENOTSUP;
#endif
}

/**
 * Remove a mapping made by upcie_server_iommufd_dma_map(), or one a client made
 * in the IOAS itself and reported
 */
static inline int
upcie_server_iommufd_dma_unmap(void *arg, const struct upcie_server_map *map)
{
	struct upcie_server *srv = arg;

	return iommufd_ioas_unmap(srv->iommufd, map->status.iova, map->status.nbytes);
}

/**
 * A client's memory mapped into a type1 container, through the server's own
 * mapping of it
 */
struct upcie_server_type1_map {
	void *va;
	uint64_t nbytes;
};

/**
 * Map a memfd passed in UPCIE_IPC_OP_DMA_MAP into the type1 container of
 * srv->container
 *
 * The dma_map that upcie_server_use_aspace() sets for type1, with the server
 * as arg. type1 maps by address, so the server maps the memfd and keeps that
 * mapping until dma_unmap; the kernel pins its pages. The IOVA the server
 * chooses is the address of that mapping. A dma-buf is answered with
 * -EOPNOTSUPP: type1 maps one only through a CPU mapping of device memory,
 * and the server cannot map a descriptor it has not seen to be a dma-buf
 * without calling into the file system it may be on.
 */
static inline int
upcie_server_type1_dma_map(void *arg, int fd, const struct upcie_ipc_dma_map *cmd,
			   uint8_t UPCIE_UNUSED(aspace), enum upcie_ipc_iova_policy policy,
			   uint64_t *iova, uint64_t *desc_offset, uint64_t *cookie)
{
	struct upcie_server *srv = arg;
	struct vfio_iommu_type1_dma_map map = {.argsz = sizeof(map)};
	struct upcie_server_type1_map *m;
	int prot = 0, err;

	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_DMABUF) {
		return -EOPNOTSUPP;
	}
	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_READ) {
		prot |= PROT_READ;
		map.flags |= VFIO_DMA_MAP_FLAG_READ;
	}
	if (cmd->flags & UPCIE_IPC_DMA_MAP_FLAG_WRITE) {
		prot |= PROT_READ | PROT_WRITE;
		map.flags |= VFIO_DMA_MAP_FLAG_WRITE;
	}
	if (!map.flags || (cmd->offset & ((uint64_t)getpagesize() - 1))) {
		return -EINVAL;
	}

	m = calloc(1, sizeof(*m));
	if (!m) {
		return -ENOMEM;
	}
	m->nbytes = cmd->size;
	m->va = mmap(NULL, cmd->size, prot, MAP_SHARED, fd, (off_t)cmd->offset);
	if (m->va == MAP_FAILED) {
		err = -errno;
		free(m);
		return err;
	}
	map.vaddr = (uint64_t)(uintptr_t)m->va;
	map.iova = (policy == UPCIE_IPC_IOVA_POLICY_VA) ? cmd->address : map.vaddr;
	map.size = cmd->size;
	if (vfio_iommu_map_dma(srv->container, &map) < 0) {
		err = -errno;
		munmap(m->va, m->nbytes);
		free(m);
		return err;
	}
	*iova = map.iova;
	*desc_offset = UPCIE_IPC_DMA_MAP_NO_DESC;
	*cookie = (uint64_t)(uintptr_t)m;

	return 0;
}

/**
 * Remove a mapping made by upcie_server_type1_dma_map(), or one a client made
 * through the passed container and reported
 *
 * @return 0 on success, negative errno as vfio_iommu_unmap_dma(); on error the
 *         mapping stays as it was, its cookie with it
 */
static inline int
upcie_server_type1_dma_unmap(void *arg, const struct upcie_server_map *map)
{
	struct upcie_server *srv = arg;
	struct upcie_server_type1_map *m = (void *)(uintptr_t)map->cookie;
	struct vfio_iommu_type1_dma_unmap unmap = {.argsz = sizeof(unmap)};

	if (!m && !map->reported) {
		return -EINVAL;
	}
	unmap.iova = map->status.iova;
	unmap.size = map->status.nbytes;
	if (vfio_iommu_unmap_dma(srv->container, &unmap) < 0) {
		return -errno;
	}
	if (m) {
		munmap(m->va, m->nbytes);
		free(m);
	}

	return 0;
}

/**
 * Keep the IOVAs that the kernel chooses within [start, start + nbytes)
 *
 * The kernel chooses the IOVA of every mapping of a mediated client, and with
 * UPCIE_IPC_IOVA_POLICY_ALLOC of every client. With UPCIE_IPC_IOVA_POLICY_VA,
 * a window that no process address reaches keeps those mappings from taking
 * an address that a delegated client maps at later.
 *
 * @return 0 on success, negative errno on error, as iommufd_ioas_allow_iovas()
 */
static inline int
upcie_server_iommufd_window(struct upcie_server *srv, uint64_t start, uint64_t nbytes)
{
#ifdef UPCIE_HAVE_IOMMUFD
	struct iommu_iova_range range = {.start = start, .last = start + nbytes - 1};

	if (!nbytes || (start + nbytes - 1 < start)) {
		return -EINVAL;
	}

	return iommufd_ioas_allow_iovas(srv->iommufd, &range, 1);
#else
	(void)srv;
	(void)start;
	(void)nbytes;

	return -ENOTSUP;
#endif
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
	srv->aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	srv->aspaces[0].iova_policy = iova_policy;
	srv->aspaces[0].ioas_id = iommufd->ioas_id;
	srv->aspace_fd = pass_fd ? iommufd->fd : -1;
	srv->ops = (struct upcie_server_aspace_ops){.dma_map = upcie_server_iommufd_dma_map,
						    .dma_unmap = upcie_server_iommufd_dma_unmap,
						    .arg = srv};
}

/**
 * Serve an address space as aspaces[0], the one its devices are in
 *
 * The IOAS of an iommufd is served as upcie_server_use_iommufd() does. A type1
 * container maps clients' memfds with upcie_server_type1_dma_map(). Without an
 * IOMMU, clients use the server's heap, and UPCIE_IPC_OP_DMA_MAP is refused, as
 * no mapper of their memory is set.
 *
 * Under UPCIE_IPC_IOVA_POLICY_VA the heap's IOVA is its address, so an
 * IOMMU address space whose memory upcie_aspace_open() placed at another
 * IOVA is served under UPCIE_IPC_IOVA_POLICY_ALLOC. Call this after the
 * devices are open, by when a type1 container has mapped the memory.
 *
 * @param iova_policy UPCIE_IPC_IOVA_POLICY_VA or UPCIE_IPC_IOVA_POLICY_ALLOC
 *                    for an iommufd; the others take theirs from the kind
 * @param pass_fd     For an iommufd or a type1 container, whether
 *                    UPCIE_IPC_OP_ATTACH passes its descriptor, as
 *                    upcie_server_use_iommufd() takes it
 */
static inline void
upcie_server_use_aspace(struct upcie_server *srv, struct upcie_aspace *aspace,
			enum upcie_ipc_iova_policy iova_policy, int pass_fd)
{
	if (aspace->kind == UPCIE_IPC_ASPACE_KIND_TYPE1) {
		iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	}
	if (!upcie_aspace_mem_at_va(aspace)) {
		iova_policy = UPCIE_IPC_IOVA_POLICY_ALLOC;
	}
	if (aspace->kind == UPCIE_IPC_ASPACE_KIND_IOMMUFD) {
		upcie_server_use_iommufd(srv, &aspace->iommufd, iova_policy, pass_fd);
		return;
	}
	srv->aspaces[0].kind = aspace->kind;
	srv->aspaces[0].iova_policy = (aspace->kind == UPCIE_IPC_ASPACE_KIND_TYPE1)
					      ? iova_policy
					      : UPCIE_IPC_IOVA_POLICY_PHYS;
	srv->aspace_fd = -1;
	memset(&srv->ops, 0, sizeof(srv->ops));
	if (aspace->kind == UPCIE_IPC_ASPACE_KIND_TYPE1) {
		srv->aspace_fd = pass_fd ? aspace->container.fd : -1;
		srv->container = &aspace->container;
		srv->ops = (struct upcie_server_aspace_ops){
			.dma_map = upcie_server_type1_dma_map,
			.dma_unmap = upcie_server_type1_dma_unmap,
			.arg = srv,
			.holds_pages = 1,
		};
	}
}

/**
 * Step the server until a client's socket has something to read
 *
 * The pump of a client in the server's own process, which upcie_server_connect_local()
 * sets: while the client waits for a reply, it steps the server, so that one
 * thread serves its own commands through the protocol. The client's socket is
 * polled with the server's, so an answer another thread sends wakes it.
 *
 * @param arg The server
 * @param sock The client's socket
 *
 * @return 0, or a negative errno of poll()
 */
static inline int
upcie_server_pump(void *arg, int sock)
{
	struct upcie_server *srv = arg;
	struct pollfd fds[UPCIE_SERVER_POLLFDS_MAX + 1];
	int n, ready;

	n = upcie_server_pollfds(srv, fds, UPCIE_SERVER_POLLFDS_MAX);
	fds[n++] = (struct pollfd){.fd = sock, .events = POLLIN};
	ready = poll(fds, (nfds_t)n, -1);
	if (ready < 0) {
		return (errno == EINTR) ? 0 : -errno;
	}
	for (int i = 0; i < n - 1; ++i) {
		if (fds[i].revents) {
			upcie_server_step(srv, fds[i].fd, fds[i].revents);
		}
	}

	return 0;
}

/**
 * Connect a client in the server's own process, over a socket pair
 *
 * The client speaks the protocol as any other: the server admits it by its
 * credentials, which are the process's own, and releases what it holds when
 * it closes. Its requests step the server while they wait; the process steps
 * the server itself too when other clients connect to it. The pump polls only
 * the server's descriptors and the client's socket, so a domain that answers
 * a command later, with upcie_server_done(), needs another thread to do so.
 *
 * @param srv The server
 * @param conn The connection to set up
 * @param flags UPCIE_IPC_VERSION_FLAG_OBSERVER to be an observer only, or 0
 *
 * @return 0 on success, negative errno as upcie_server_adopt() or
 *         upcie_ipc_conn_open_pumped(); on error conn->sock is -1
 */
static inline int
upcie_server_connect_local(struct upcie_server *srv, struct upcie_ipc_conn *conn, uint32_t flags)
{
	int sv[2], err;

	conn->sock = -1;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
		return -errno;
	}
	pthread_mutex_lock(&srv->lock);
	err = upcie_server_adopt(srv, sv[0]);
	pthread_mutex_unlock(&srv->lock);
	if (err) {
		close(sv[1]);
		return err;
	}
	err = upcie_ipc_conn_open_pumped(conn, sv[1], flags, upcie_server_pump, srv);
	if (err) {
		close(sv[1]);
		conn->sock = -1;
	}

	return err;
}

/**
 * Close a client of upcie_server_connect_local(), and step the server for it
 *
 * The client's socket is closed and the server stepped with what is ready
 * then, the client's end included, so the server starts its release without
 * waiting for the process to step it. The rest is as for any client: when the
 * domain's release answers later, the release finishes once it does.
 *
 * @param srv The server
 * @param conn The connection that upcie_server_connect_local() set up
 *
 * @return 0, or a negative errno of poll()
 */
static inline int
upcie_server_disconnect_local(struct upcie_server *srv, struct upcie_ipc_conn *conn)
{
	struct pollfd fds[UPCIE_SERVER_POLLFDS_MAX];
	int n, ready;

	upcie_ipc_conn_close(conn);

	n = upcie_server_pollfds(srv, fds, UPCIE_SERVER_POLLFDS_MAX);
	ready = poll(fds, (nfds_t)n, 0);
	if (ready < 0) {
		return (errno == EINTR) ? 0 : -errno;
	}
	for (int i = 0; i < n; ++i) {
		if (fds[i].revents) {
			upcie_server_step(srv, fds[i].fd, fds[i].revents);
		}
	}

	return 0;
}

#endif /* __UPCIE_SERVER_H */
