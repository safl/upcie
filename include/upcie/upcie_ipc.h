// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The client of the uPCIe device server protocol
 *
 * Messages travel on a SOCK_SEQPACKET unix socket, one message per packet, so
 * a message and the descriptors it carries arrive together or not at all.
 * Every message starts with struct upcie_ipc_hdr, whose nbytes gives the
 * length of the whole message.
 *
 * The specification is docs/src/upcie_ipc.md. The messages are in
 * upcie_ipc_msg.h; this file holds the transport, the client's calls and the
 * helpers of the status.
 *
 * The shape follows vfio-user, the protocol by which QEMU talks to a device
 * emulated in another process: the header's message id, type and error flag,
 * the version negotiation, the device and region messages with the layout of
 * the structures of <linux/vfio.h> as their payloads, and DMA_MAP and
 * DMA_UNMAP.
 * It is not vfio-user. In vfio-user the server emulates a device for one
 * client, which owns the memory and the IOMMU. Here the server holds physical
 * devices and the IOMMU's address space, and serves several clients, so the
 * protocol adds a device index to the header, the heap, the reports of
 * mappings a client made itself, the status, and the domain's messages.
 *
 * A client sends UPCIE_IPC_OP_VERSION first. It settles the version, the
 * longest message and the most descriptors either end may send, and names the
 * server's domain. Until then a message is at most UPCIE_IPC_MSG_NBYTES_BASE
 * long, since a receiver sizes its buffer before recvmsg() and a longer
 * message arrives cut short.
 *
 * Fields are in the host's byte order, since both ends run on one host. An
 * operation number, once released, is never given to another operation.
 *
 * A reply has UPCIE_IPC_HDR_TYPE_REPLY and the msg_id of its command, and a
 * server answers a connection's commands in the order they came. A failed
 * command is answered with UPCIE_IPC_HDR_FLAG_ERROR and a positive errno in
 * error, and carries a payload only where its operation says so, followed by
 * an optional reason text for a person to read.
 *
 * A server sends a client a command of its own, a notice, only with
 * UPCIE_IPC_HDR_FLAG_NO_REPLY, so a client waiting for a reply can handle it
 * and wait on. A server never waits for a client's answer on the connection,
 * since both ends would then wait for each other. A client's commands want a
 * reply, except a UPCIE_IPC_OP_DOMAIN command it posts with
 * UPCIE_IPC_HDR_FLAG_NO_REPLY; the domain reports a posted command's failure
 * in a notice, or the server ends the connection.
 *
 * A payload whose size can grow, such as region information with its
 * capabilities, starts with argsz. A requester sets argsz to the room it has;
 * when the payload does not fit, the reply carries the argsz it needs and no
 * capabilities, and the requester asks again, which only a command that
 * changes nothing may need. Both ends size such a payload by argsz, not by
 * sizeof, and take one longer than they know. The flags fields of the
 * structures of <linux/vfio.h> hold the kernel's bits only.
 *
 * The protocol defines no device domain. A server serves one domain, names it
 * in its reply to UPCIE_IPC_OP_VERSION, and receives the domain's messages in
 * UPCIE_IPC_OP_DOMAIN, whose payload only the domain reads.
 *
 * @file upcie_ipc.h
 * @version 0.13.1
 */

#ifndef __UPCIE_IPC_H
#define __UPCIE_IPC_H

/*
 * The messages, in upcie_ipc_msg.h, mirror two structures of <linux/vfio.h>, so
 * a client needs no Linux header; the layouts must stay the same
 */
UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_vfio_device_info) == sizeof(struct vfio_device_info),
		    "vfio_device_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, cap_offset) ==
			    offsetof(struct vfio_device_info, cap_offset),
		    "vfio_device_info.cap_offset")
UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_vfio_region_info) == sizeof(struct vfio_region_info),
		    "vfio_region_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, size) ==
			    offsetof(struct vfio_region_info, size),
		    "vfio_region_info.size")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, offset) ==
			    offsetof(struct vfio_region_info, offset),
		    "vfio_region_info.offset")
UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_info_cap_hdr) == sizeof(struct vfio_info_cap_header),
		    "vfio_info_cap_header")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_info_cap_hdr, next) ==
			    offsetof(struct vfio_info_cap_header, next),
		    "vfio_info_cap_header.next")

/**
 * Find a capability in a device's or a region's information
 *
 * The chain is checked as it is walked: each capability must start 8-byte
 * aligned, after the one before it, and lie within info_nbytes.
 *
 * @param info The information, as received
 * @param info_nbytes Its length
 * @param cap_offset Its cap_offset
 * @param id The capability wanted
 * @param cap_nbytes Set to the capability's length, up to the next one or the end
 *
 * @return The capability, or NULL with errno set to ENOENT when the chain does
 *         not have it, or to EPROTO when the chain is malformed
 */
static inline const struct upcie_ipc_info_cap_hdr *
upcie_ipc_info_cap(const void *info, size_t info_nbytes, uint32_t cap_offset, uint16_t id,
		   size_t *cap_nbytes)
{
	uint32_t at = cap_offset, prev = 0;

	while (at) {
		const struct upcie_ipc_info_cap_hdr *cap;

		if ((at <= prev) || (at & 7) || (at > info_nbytes) ||
		    ((info_nbytes - at) < sizeof(*cap))) {
			errno = EPROTO;
			return NULL;
		}
		cap = (const void *)((const uint8_t *)info + at);
		if (cap->id == id) {
			if (cap->next && ((cap->next <= at) || (cap->next > info_nbytes) ||
					  ((cap->next - at) < sizeof(*cap)))) {
				errno = EPROTO;
				return NULL;
			}
			*cap_nbytes = (cap->next ? cap->next : info_nbytes) - at;
			return cap;
		}
		prev = at;
		at = cap->next;
	}

	errno = ENOENT;
	return NULL;
}

/**
 * Whether a string field of a received message ends within its array
 *
 * @return 0 when it holds a NUL, -EPROTO otherwise
 */
static inline int
upcie_ipc_str_check(const char *str, size_t nbytes)
{
	return memchr(str, '\0', nbytes) ? 0 : -EPROTO;
}

/**
 * Make a string field fit for sending: cut it to nbytes - 1 bytes and fill
 * the rest of the array with NUL
 */
static inline void
upcie_ipc_str_pad(char *str, size_t nbytes)
{
	size_t len = strnlen(str, nbytes - 1);

	memset(str + len, 0, nbytes - len);
}

/**
 * Lay out a status of the given counts, with zeroed entries
 *
 * @param status Where the status goes, after the reply's header
 * @param nbytes Bytes available at status, for the entries and the domain's blob
 * @param ndevs Device entries
 * @param naspaces Address-space entries
 * @param nmaps Mapping entries
 * @param nclients Client entries
 *
 * @return 0 on success, -EMSGSIZE when the entries do not fit
 */
static inline int
upcie_ipc_status_init(struct upcie_ipc_status *status, size_t nbytes, uint16_t ndevs,
		      uint16_t naspaces, uint16_t nmaps, uint16_t nclients)
{
	size_t need = sizeof(*status) + ndevs * sizeof(struct upcie_ipc_status_dev) +
		      naspaces * sizeof(struct upcie_ipc_status_aspace) +
		      nmaps * sizeof(struct upcie_ipc_status_map) +
		      nclients * sizeof(struct upcie_ipc_status_client);

	if (need > nbytes) {
		return -EMSGSIZE;
	}

	memset(status, 0, need);
	status->nbytes = need;
	status->hdr_nbytes = sizeof(*status);
	status->dev_nbytes = sizeof(struct upcie_ipc_status_dev);
	status->aspace_nbytes = sizeof(struct upcie_ipc_status_aspace);
	status->map_nbytes = sizeof(struct upcie_ipc_status_map);
	status->client_nbytes = sizeof(struct upcie_ipc_status_client);
	status->ndevs = ndevs;
	status->naspaces = naspaces;
	status->nmaps = nmaps;
	status->nclients = nclients;

	return 0;
}

/**
 * Check that a received status is complete and readable by this side
 *
 * A length below its UPCIE_IPC_STATUS_*_NBYTES_MIN is refused. An entry
 * shorter than this side's structure comes from a server of a lower minor
 * version; upcie_ipc_status_entry_copy() reads it with the fields it lacks as
 * zero.
 *
 * @param status The status, after the reply's header
 * @param nbytes Bytes received after the header
 *
 * @return 0 on success, -EPROTO when the status is not complete or not readable
 */
static inline int
upcie_ipc_status_check(const struct upcie_ipc_status *status, size_t nbytes)
{
	size_t need;

	if ((nbytes < UPCIE_IPC_STATUS_HDR_NBYTES_MIN) ||
	    (status->hdr_nbytes < UPCIE_IPC_STATUS_HDR_NBYTES_MIN) ||
	    (status->dev_nbytes < UPCIE_IPC_STATUS_DEV_NBYTES_MIN) ||
	    (status->aspace_nbytes < UPCIE_IPC_STATUS_ASPACE_NBYTES_MIN) ||
	    (status->map_nbytes < UPCIE_IPC_STATUS_MAP_NBYTES_MIN) ||
	    (status->client_nbytes < UPCIE_IPC_STATUS_CLIENT_NBYTES_MIN)) {
		return -EPROTO;
	}

	need = (size_t)status->hdr_nbytes + (size_t)status->ndevs * status->dev_nbytes +
	       (size_t)status->naspaces * status->aspace_nbytes +
	       (size_t)status->nmaps * status->map_nbytes +
	       (size_t)status->nclients * status->client_nbytes;
	if ((need > status->nbytes) || ((size_t)status->nbytes + status->domain_nbytes > nbytes)) {
		return -EPROTO;
	}

	return 0;
}

/**
 * The i'th entry of a part of a status
 *
 * The entry is as long as the status gives for its part, which may be less
 * than this side's structure; upcie_ipc_status_entry_copy() reads it as one.
 *
 * @param status A status laid out by upcie_ipc_status_init(), or one that
 *               passed upcie_ipc_status_check()
 * @param part Which part
 * @param i Which entry of it
 *
 * @return The entry, or NULL when the part has no entry i
 */
static inline void *
upcie_ipc_status_entry(const struct upcie_ipc_status *status, enum upcie_ipc_status_part part,
		       uint32_t i)
{
	const uint16_t counts[] = {status->ndevs, status->naspaces, status->nmaps,
				   status->nclients};
	const uint16_t sizes[] = {status->dev_nbytes, status->aspace_nbytes, status->map_nbytes,
				  status->client_nbytes};
	size_t offset = status->hdr_nbytes;

	if (((unsigned)part > UPCIE_IPC_STATUS_PART_CLIENT) || (i >= counts[part])) {
		return NULL;
	}
	for (unsigned p = 0; p < (unsigned)part; ++p) {
		offset += (size_t)counts[p] * sizes[p];
	}

	return (uint8_t *)status + offset + (size_t)i * sizes[part];
}

/**
 * Copy the i'th entry of a part of a status into this side's structure
 *
 * What the entry gives is copied, up to out_nbytes; the fields it does not
 * give, appended by a later minor version, are zero.
 *
 * @param status A status that passed upcie_ipc_status_check()
 * @param part Which part
 * @param i Which entry of it
 * @param out Where the entry goes
 * @param out_nbytes Size of the structure at out
 *
 * @return 0 on success, -ENOENT when the part has no entry i
 */
static inline int
upcie_ipc_status_entry_copy(const struct upcie_ipc_status *status, enum upcie_ipc_status_part part,
			    uint32_t i, void *out, size_t out_nbytes)
{
	const uint16_t sizes[] = {status->dev_nbytes, status->aspace_nbytes, status->map_nbytes,
				  status->client_nbytes};
	const void *entry = upcie_ipc_status_entry(status, part, i);
	size_t given;

	if (!entry) {
		return -ENOENT;
	}
	given = (sizes[part] < out_nbytes) ? sizes[part] : out_nbytes;
	memcpy(out, entry, given);
	memset((uint8_t *)out + given, 0, out_nbytes - given);

	return 0;
}

/**
 * Send one message, optionally with descriptors attached
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The message; its header's nbytes and nfds are what is sent
 * @param fds Descriptors to attach, msg->nfds of them, or NULL when there are none
 * @param flags Passed to sendmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -EAGAIN when MSG_DONTWAIT was given and the peer is
 *         not reading, -EPIPE when the peer is gone, -EMSGSIZE when the socket
 *         cannot take a message this long, negative errno on error
 */
static inline int
upcie_ipc_send(int sock, const struct upcie_ipc_hdr *msg, const int *fds, int flags)
{
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_FDS_MAX)] = {0};
	struct iovec iov = {.iov_base = (void *)msg};
	struct msghdr hdr = {0};
	ssize_t sent;

	if ((sock < 0) || !msg || (msg->nbytes < sizeof(*msg)) ||
	    (msg->nfds > UPCIE_IPC_FDS_MAX) || (msg->nfds && !fds)) {
		return -EINVAL;
	}

	iov.iov_len = msg->nbytes;
	hdr.msg_iov = &iov;
	hdr.msg_iovlen = 1;

	if (msg->nfds) {
		struct cmsghdr *cmsg;
		int *dst;

		hdr.msg_control = control;
		hdr.msg_controllen = CMSG_SPACE(sizeof(int) * msg->nfds);

		cmsg = CMSG_FIRSTHDR(&hdr);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * msg->nfds);
		// A loop, not memcpy(): GCC 14 warns -Wnonnull in clones where fds is NULL
		dst = (int *)CMSG_DATA(cmsg);
		for (uint32_t i = 0; i < msg->nfds; ++i) {
			dst[i] = fds[i];
		}
	}

	do {
		sent = sendmsg(sock, &hdr, MSG_NOSIGNAL | flags);
	} while ((sent < 0) && (errno == EINTR));
	if (sent < 0) {
		return -errno;
	}
	if (sent != (ssize_t)msg->nbytes) {
		return -EPROTO;
	}

	return 0;
}

/**
 * Close descriptors a receive installed, and forget them
 *
 * @param fds Descriptors as filled by a receive, or NULL
 * @param nfds How many; set to zero
 */
static inline void
upcie_ipc_fds_close(int *fds, uint32_t *nfds)
{
	if (!fds || !nfds) {
		return;
	}
	for (uint32_t i = 0; i < *nfds; ++i) {
		close(fds[i]);
	}
	*nfds = 0;
}

/** The most descriptors one message can carry: the kernel's SCM_MAX_FD */
#define UPCIE_IPC_RECV_FDS_MAX 253

/**
 * CMSG_NXTHDR(), with -Wsign-compare off: musl's macro compares a size_t with
 * a pointer difference, which warns wherever this header is included
 */
static inline struct cmsghdr *
upcie_ipc_cmsg_next(struct msghdr *hdr, struct cmsghdr *cmsg)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
	return CMSG_NXTHDR(hdr, cmsg);
#pragma GCC diagnostic pop
}

/**
 * Receive one message and every descriptor that came with it, closing none
 *
 * close() of a peer's descriptor can wait on the peer: for a file of a FUSE
 * file system the peer serves, and for a socket the peer set to linger. A
 * server receives with this and closes what arrived where waiting stops no
 * other client. The control buffer holds as many descriptors as one message
 * can carry, so the kernel discards none on the receiving thread.
 *
 * A message whose length is not the nbytes of its header, one longer than
 * buf_nbytes, descriptors other than the nfds of its header or more than
 * UPCIE_IPC_FDS_MAX, or MSG_CTRUNC, is refused with -EPROTO.
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param buf Pre-allocated buffer for the message
 * @param buf_nbytes Its length; a longer message is refused
 * @param fds Pre-allocated array of UPCIE_IPC_RECV_FDS_MAX
 * @param nfds Set to how many descriptors arrived, also on error
 * @param flags Passed to recvmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return As upcie_ipc_recv()
 */
static inline int
upcie_ipc_recv_all(int sock, struct upcie_ipc_hdr *buf, size_t buf_nbytes, int *fds,
		   uint32_t *nfds, int flags)
{
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_RECV_FDS_MAX)] = {0};
	struct iovec iov = {.iov_base = buf, .iov_len = buf_nbytes};
	struct msghdr hdr = {0};
	struct cmsghdr *cmsg;
	ssize_t nread;

	if ((sock < 0) || !buf || (buf_nbytes < sizeof(*buf)) || !fds || !nfds) {
		return -EINVAL;
	}
	*nfds = 0;

	hdr.msg_iov = &iov;
	hdr.msg_iovlen = 1;
	hdr.msg_control = control;
	hdr.msg_controllen = sizeof(control);

	do {
		nread = recvmsg(sock, &hdr, MSG_CMSG_CLOEXEC | flags);
	} while ((nread < 0) && (errno == EINTR));
	if (nread < 0) {
		return (errno == ECONNRESET) ? -ENOTCONN : -errno;
	}
	if (!nread && !CMSG_FIRSTHDR(&hdr) && !(hdr.msg_flags & MSG_CTRUNC)) {
		return -ENOTCONN;
	}

	for (cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = upcie_ipc_cmsg_next(&hdr, cmsg)) {
		size_t n;

		if ((cmsg->cmsg_level != SOL_SOCKET) || (cmsg->cmsg_type != SCM_RIGHTS)) {
			continue;
		}
		n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; (i < n) && (*nfds < UPCIE_IPC_RECV_FDS_MAX); ++i) {
			memcpy(&fds[*nfds], CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
			*nfds += 1;
		}
	}

	if ((hdr.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) || (nread < (ssize_t)sizeof(*buf)) ||
	    (buf->nbytes != (size_t)nread) || (buf->nfds != *nfds) ||
	    (*nfds > UPCIE_IPC_FDS_MAX)) {
		UPCIE_DEBUG("FAILED: not a message; nread(%zd) flags(0x%x) nfds(%u)", nread,
			    hdr.msg_flags, *nfds);
		return -EPROTO;
	}

	return 0;
}

/**
 * Receive one message and the descriptors that came with it
 *
 * Received descriptors are installed whether or not they were asked for, so
 * with fds or nfds NULL they are closed here rather than leaked, as they are
 * when the message is refused as upcie_ipc_recv_all() refuses it. They are
 * closed on the calling thread; a server uses upcie_ipc_recv_all().
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param buf Pre-allocated buffer for the message
 * @param buf_nbytes Its length; a longer message is refused
 * @param fds Pre-allocated array of UPCIE_IPC_FDS_MAX, or NULL to refuse any
 * @param nfds Set to how many descriptors arrived; NULL refuses any
 * @param flags Passed to recvmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -ENOTCONN when the peer is gone, whether it closed or
 *         went away with a reply unread, -EAGAIN when nothing has arrived and
 *         the socket would block or its receive timeout expired, negative errno
 *         on error; on error nfds is zero
 */
static inline int
upcie_ipc_recv(int sock, struct upcie_ipc_hdr *buf, size_t buf_nbytes, int *fds, uint32_t *nfds,
	       int flags)
{
	int got[UPCIE_IPC_RECV_FDS_MAX];
	uint32_t ngot = 0;
	int err;

	if (nfds) {
		*nfds = 0;
	}
	err = upcie_ipc_recv_all(sock, buf, buf_nbytes, got, &ngot, flags);
	if (err || !fds || !nfds) {
		upcie_ipc_fds_close(got, &ngot);
		return err;
	}
	*nfds = ngot;
	memcpy(fds, got, sizeof(int) * ngot);

	return 0;
}

/**
 * A client's connection to a server
 *
 * It carries one request at a time: a client that sends from several threads
 * takes a lock around each request, and the regions it maps belong to the
 * connection, not to the thread.
 */
struct upcie_ipc_conn {
	int sock;                ///< A connected SOCK_SEQPACKET unix socket
	uint32_t msg_nbytes_max; ///< The longest message either end may send
	uint32_t fds_max;        ///< The most descriptors either end may send
	uint16_t major;          ///< The server's major version, from VERSION
	uint16_t minor;          ///< The minor version both use, from VERSION
	uint32_t flags;          ///< UPCIE_IPC_VERSION_FLAG_*, from VERSION
	uint64_t pgsizes;        ///< The IOMMU page sizes, from VERSION
	uint16_t msg_id_next;    ///< The msg_id of the next command
	char domain_name[UPCIE_IPC_DOMAIN_NAME_NBYTES]; ///< The server's domain, from VERSION
	/** The reason text of the last failed reply, empty when it gave none */
	char error_text[UPCIE_IPC_ERROR_TEXT_NBYTES];

	/**
	 * Called with each notice that arrives while waiting for a reply, or
	 * NULL to drop them; descriptors that came with it are closed after it
	 * returns
	 */
	void (*notice)(void *arg, const struct upcie_ipc_hdr *msg);
	void *notice_arg; ///< Passed to notice

	/**
	 * Called while waiting for a reply, until sock has something to read,
	 * or NULL to block in recv(); for a server in the client's own process,
	 * which nothing else steps meanwhile, as upcie_server_connect_local()
	 * sets it. Returns 0, or a negative errno that ends the wait
	 */
	int (*pump)(void *arg, int sock);
	void *pump_arg; ///< Passed to pump
};

/**
 * Wait until the connection's socket has something to read, stepping a server
 * in this process meanwhile; without a pump, recv() waits
 */
static inline int
upcie_ipc_conn_pump(struct upcie_ipc_conn *conn)
{
	while (conn->pump) {
		struct pollfd pfd = {.fd = conn->sock, .events = POLLIN};
		int ready = poll(&pfd, 1, 0), err;

		if (ready > 0) {
			return 0;
		}
		if ((ready < 0) && (errno != EINTR)) {
			return -errno;
		}
		err = conn->pump(conn->pump_arg, conn->sock);
		if (err) {
			return err;
		}
	}

	return 0;
}

/**
 * Whether a message from the server is a notice: a command with
 * UPCIE_IPC_HDR_FLAG_NO_REPLY and without UPCIE_IPC_HDR_FLAG_ERROR
 */
static inline int
upcie_ipc_hdr_is_notice(const struct upcie_ipc_hdr *msg)
{
	const uint32_t mask =
		UPCIE_IPC_HDR_TYPE_MASK | UPCIE_IPC_HDR_FLAG_NO_REPLY | UPCIE_IPC_HDR_FLAG_ERROR;

	return (msg->flags & mask) == (UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY);
}

/**
 * Receive one notice and give it to conn->notice
 *
 * @return 0 on success, -EPROTO when what arrived is not a notice or carries
 *         more descriptors than agreed, negative errno when the receive failed
 */
static inline int
upcie_ipc_conn_notice_take(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_hdr peek, *msg;
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0;
	size_t nbytes = sizeof(peek);
	ssize_t npeek;
	int err;

	do {
		npeek = recv(conn->sock, &peek, sizeof(peek), MSG_PEEK);
	} while ((npeek < 0) && (errno == EINTR));
	if (npeek < 0) {
		return (errno == ECONNRESET) ? -ENOTCONN : -errno;
	}
	if ((npeek == (ssize_t)sizeof(peek)) && (peek.nbytes > nbytes) &&
	    (peek.nbytes <= conn->msg_nbytes_max)) {
		nbytes = peek.nbytes;
	}
	msg = malloc(nbytes);
	if (!msg) {
		return -ENOMEM;
	}

	err = upcie_ipc_recv(conn->sock, msg, nbytes, fds, &nfds, 0);
	if (!err && (nfds > conn->fds_max)) {
		err = -EPROTO;
	}
	if (!err && !upcie_ipc_hdr_is_notice(msg)) {
		UPCIE_DEBUG("FAILED: op(%u) flags(0x%x) is not a notice", msg->op, msg->flags);
		err = -EPROTO;
	}
	if (!err && conn->notice) {
		conn->notice(conn->notice_arg, msg);
	}
	upcie_ipc_fds_close(fds, &nfds);
	free(msg);

	return err;
}

/**
 * Send a message to the server, giving notices that arrive while the socket
 * is full to conn->notice, so that client and server never wait for each other
 *
 * @return 0 on success, negative errno on error
 */
static inline int
upcie_ipc_conn_send(struct upcie_ipc_conn *conn, const struct upcie_ipc_hdr *msg, const int *fds)
{
	for (;;) {
		struct pollfd pfd = {.fd = conn->sock, .events = POLLIN | POLLOUT};
		int err, rc;

		err = upcie_ipc_send(conn->sock, msg, fds, MSG_DONTWAIT);
		if (err != -EAGAIN) {
			return err;
		}
		do {
			rc = poll(&pfd, 1, -1);
		} while ((rc < 0) && (errno == EINTR));
		if (rc < 0) {
			return -errno;
		}
		if (pfd.revents & POLLIN) {
			err = upcie_ipc_conn_notice_take(conn);
			if (err) {
				return err;
			}
		}
	}
}

/**
 * Send a command of the domain's that wants no reply
 *
 * The server handles it in order with the connection's other commands and
 * sends nothing for it. A failure reaches the client as the domain defines,
 * in a notice, or as the end of the connection. Notices that arrive while the
 * socket is full go to conn->notice.
 *
 * @param conn The connection
 * @param msg The command, of op UPCIE_IPC_OP_DOMAIN;
 *            its msg_id, flags, error and nfds are set here, and nbytes is
 *            taken from it
 * @param send_fds Descriptors to attach to the command, or NULL
 * @param send_nfds How many, at most conn->fds_max
 *
 * @return 0 on success, -EINVAL for another op, -EMSGSIZE when the command is
 *         longer or carries more descriptors than agreed, negative errno on
 *         error
 */
static inline int
upcie_ipc_conn_post(struct upcie_ipc_conn *conn, struct upcie_ipc_hdr *msg, const int *send_fds,
		    uint32_t send_nfds)
{
	if (!conn || !msg || (msg->op != UPCIE_IPC_OP_DOMAIN)) {
		return -EINVAL;
	}
	if ((msg->nbytes < sizeof(*msg)) || (msg->nbytes > conn->msg_nbytes_max) ||
	    (send_nfds > conn->fds_max)) {
		return -EMSGSIZE;
	}

	msg->msg_id = 0;
	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY;
	msg->error = 0;
	msg->nfds = send_nfds;

	return upcie_ipc_conn_send(conn, msg, send_fds);
}

/**
 * Keep the reason text of a failed reply in conn->error_text
 *
 * The text follows the operation's failure payload, which only
 * UPCIE_IPC_OP_VERSION has. A text without its NUL is cut.
 */
static inline void
upcie_ipc_error_text(struct upcie_ipc_conn *conn, const struct upcie_ipc_hdr *reply,
		     size_t buf_nbytes)
{
	size_t at = (reply->op == UPCIE_IPC_OP_VERSION) ? sizeof(struct upcie_ipc_version)
							: sizeof(*reply);
	size_t end = (reply->nbytes < buf_nbytes) ? reply->nbytes : buf_nbytes;
	size_t n;

	conn->error_text[0] = '\0';
	if (end <= at) {
		return;
	}
	n = end - at;
	if (n > sizeof(conn->error_text) - 1) {
		n = sizeof(conn->error_text) - 1;
	}
	memcpy(conn->error_text, (const uint8_t *)reply + at, n);
	conn->error_text[n] = '\0';
}

/**
 * Send a command to the server and wait for its reply
 *
 * The header's msg_id, flags, error and nfds are set here, and nbytes is taken
 * from it. Notices that arrive first go to conn->notice.
 *
 * @param conn The connection
 * @param msg The command; replaced by the reply
 * @param buf_nbytes Length of the buffer at msg; a longer reply is refused
 * @param send_fds Descriptors to attach to the command, or NULL
 * @param send_nfds How many, at most conn->fds_max
 * @param recv_fds Pre-allocated array of UPCIE_IPC_FDS_MAX, or NULL
 * @param recv_nfds Set to how many descriptors arrived with the reply; NULL
 *                  only with recv_fds NULL
 *
 * @return 0 on success, -EINVAL for recv_fds without recv_nfds, the negated
 *         errno of a reply with
 *         UPCIE_IPC_HDR_FLAG_ERROR, whose reason text is then in
 *         conn->error_text, -EMSGSIZE when the command is longer or
 *         carries more descriptors than agreed, -EPROTO when the reply does not
 *         answer the command, negative errno on error; unless it is 0, any
 *         descriptors that arrived are closed. After -EAGAIN from a receive
 *         timeout the reply may still arrive, so drop the connection
 */
static inline int
upcie_ipc_conn_request(struct upcie_ipc_conn *conn, struct upcie_ipc_hdr *msg, size_t buf_nbytes,
		       const int *send_fds, uint32_t send_nfds, int *recv_fds, uint32_t *recv_nfds)
{
	uint16_t op, msg_id;
	int err;

	if (recv_nfds) {
		*recv_nfds = 0;
	}
	if (!conn || !msg || (buf_nbytes < msg->nbytes) || (recv_fds && !recv_nfds)) {
		return -EINVAL;
	}
	if ((msg->nbytes < sizeof(*msg)) || (msg->nbytes > conn->msg_nbytes_max) ||
	    (send_nfds > conn->fds_max)) {
		return -EMSGSIZE;
	}

	op = msg->op;
	msg_id = conn->msg_id_next++;
	conn->error_text[0] = '\0';
	msg->msg_id = msg_id;
	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND;
	msg->error = 0;
	msg->nfds = send_nfds;

	err = upcie_ipc_conn_send(conn, msg, send_fds);
	if (err) {
		return err;
	}

	for (;;) {
		struct upcie_ipc_hdr *into = msg, peek;
		size_t into_nbytes = buf_nbytes;
		uint32_t nfds = 0;
		ssize_t npeek;

		err = upcie_ipc_conn_pump(conn);
		if (err) {
			return err;
		}
		// A notice may be longer than the reply the caller made room for
		do {
			npeek = recv(conn->sock, &peek, sizeof(peek), MSG_PEEK);
		} while ((npeek < 0) && (errno == EINTR));
		if (npeek < 0) {
			return (errno == ECONNRESET) ? -ENOTCONN : -errno;
		}
		// So may a failed reply with its reason text
		if ((npeek == (ssize_t)sizeof(peek)) &&
		    (peek.flags & (UPCIE_IPC_HDR_FLAG_NO_REPLY | UPCIE_IPC_HDR_FLAG_ERROR)) &&
		    (peek.nbytes > buf_nbytes) && (peek.nbytes <= conn->msg_nbytes_max)) {
			into = malloc(peek.nbytes);
			if (!into) {
				return -ENOMEM;
			}
			into_nbytes = peek.nbytes;
		}

		err = upcie_ipc_recv(conn->sock, into, into_nbytes, recv_fds, &nfds, 0);
		if (!err && (nfds > conn->fds_max)) {
			upcie_ipc_fds_close(recv_fds, &nfds);
			err = -EPROTO;
		}
		if (recv_nfds) {
			*recv_nfds = nfds;
		}
		if (!err && ((into->flags & UPCIE_IPC_HDR_TYPE_MASK) == UPCIE_IPC_HDR_TYPE_REPLY)) {
			if (into != msg) {
				if (!(into->flags & UPCIE_IPC_HDR_FLAG_ERROR)) {
					free(into);
					upcie_ipc_fds_close(recv_fds, &nfds);
					return -EPROTO;
				}
				upcie_ipc_error_text(conn, into, into_nbytes);
				memcpy(msg, into, buf_nbytes);
				free(into);
			} else if (msg->flags & UPCIE_IPC_HDR_FLAG_ERROR) {
				upcie_ipc_error_text(conn, msg, buf_nbytes);
			}
			break;
		}
		if (!err && !upcie_ipc_hdr_is_notice(into)) {
			UPCIE_DEBUG("FAILED: op(%u) flags(0x%x) is neither the reply nor a notice",
				    into->op, into->flags);
			upcie_ipc_fds_close(recv_fds, &nfds);
			err = -EPROTO;
		}
		if (!err && conn->notice) {
			conn->notice(conn->notice_arg, into);
		}
		if (into != msg) {
			free(into);
		}
		if (err) {
			return err;
		}
		upcie_ipc_fds_close(recv_fds, &nfds);
		if (recv_nfds) {
			*recv_nfds = 0;
		}
	}

	if ((msg->msg_id != msg_id) || (msg->op != op)) {
		UPCIE_DEBUG("FAILED: not the reply; op(%u) msg_id(%u)", msg->op, msg->msg_id);
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return -EPROTO;
	}
	if ((msg->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) ||
	    (!(msg->flags & UPCIE_IPC_HDR_FLAG_ERROR) && msg->error)) {
		UPCIE_DEBUG("FAILED: reply flags(0x%x) error(%u)", msg->flags, msg->error);
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return -EPROTO;
	}
	if (msg->flags & UPCIE_IPC_HDR_FLAG_ERROR) {
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return (msg->error && (msg->error < 4096)) ? -(int)msg->error : -EPROTO;
	}
	if (msg->nbytes < upcie_ipc_op_reply_nbytes(op)) {
		UPCIE_DEBUG("FAILED: op(%u) reply of nbytes(%u)", op, msg->nbytes);
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return -EPROTO;
	}

	return 0;
}

/**
 * Whether a client trusts a server running as uid: root or its own user
 *
 * The server's socket may sit in a directory anyone can write, and the client
 * maps memory the server passes it.
 */
static inline int
upcie_ipc_server_trusted(uid_t uid)
{
	return !uid || (uid == geteuid());
}

/**
 * Settle the version and the limits on a connected socket, with a pump for a
 * server in this process
 *
 * @param conn The connection to set up; on success it owns sock
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param flags UPCIE_IPC_VERSION_FLAG_OBSERVER to be an observer only, or 0
 * @param pump Set as conn->pump, or NULL
 * @param pump_arg Set as conn->pump_arg
 *
 * @return 0 on success, -EACCES when the server runs as neither root nor this
 *         process's user, -EPROTONOSUPPORT when the server speaks another
 *         version, with conn->major and conn->minor set to it when the reply
 *         is long enough to carry it, and 0 otherwise, -EPROTO when the reply
 *         breaks the rules of UPCIE_IPC_OP_VERSION, negative errno on error
 */
static inline int
upcie_ipc_conn_open_pumped(struct upcie_ipc_conn *conn, int sock, uint32_t flags,
			   int (*pump)(void *arg, int sock), void *pump_arg)
{
	struct upcie_ipc_version version = {
		.hdr = {.op = UPCIE_IPC_OP_VERSION, .nbytes = sizeof(version)},
		.major = UPCIE_IPC_VERSION_MAJOR,
		.minor = UPCIE_IPC_VERSION_MINOR,
		.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX,
		.fds_max = UPCIE_IPC_FDS_MAX,
		.flags = flags & UPCIE_IPC_VERSION_FLAG_OBSERVER,
	};
	struct ucred cred;
	socklen_t len = sizeof(cred);
	int err;

	if (!conn || (sock < 0)) {
		return -EINVAL;
	}
	if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &len)) {
		return -errno;
	}
	if (!upcie_ipc_server_trusted(cred.uid)) {
		UPCIE_DEBUG("FAILED: the server runs as uid(%u)", (unsigned)cred.uid);
		return -EACCES;
	}

	memset(conn, 0, sizeof(*conn));
	conn->sock = sock;
	conn->pump = pump;
	conn->pump_arg = pump_arg;
	conn->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE;
	conn->fds_max = UPCIE_IPC_FDS_BASE;

	err = upcie_ipc_conn_request(conn, &version.hdr, sizeof(version), NULL, 0, NULL, NULL);
	// Without a reply this long, the version in it is the command's own
	if (((version.hdr.flags & UPCIE_IPC_HDR_TYPE_MASK) == UPCIE_IPC_HDR_TYPE_REPLY) &&
	    (version.hdr.nbytes >= sizeof(version))) {
		conn->major = version.major;
		conn->minor = version.minor;
	}
	if (err) {
		return err;
	}
	if ((version.major != UPCIE_IPC_VERSION_MAJOR) ||
	    (version.minor > UPCIE_IPC_VERSION_MINOR) ||
	    (!UPCIE_IPC_VERSION_MAJOR && (version.minor != UPCIE_IPC_VERSION_MINOR)) ||
	    ((flags & UPCIE_IPC_VERSION_FLAG_OBSERVER) &&
	     !(version.flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) ||
	    (version.msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_BASE) ||
	    (version.fds_max < UPCIE_IPC_FDS_BASE) ||
	    upcie_ipc_str_check(version.domain_name, sizeof(version.domain_name))) {
		return -EPROTO;
	}

	conn->minor = version.minor;
	conn->msg_nbytes_max = (version.msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_MAX)
				       ? version.msg_nbytes_max
				       : UPCIE_IPC_MSG_NBYTES_MAX;
	conn->fds_max =
		(version.fds_max < UPCIE_IPC_FDS_MAX) ? version.fds_max : UPCIE_IPC_FDS_MAX;
	conn->flags = version.flags;
	conn->pgsizes = version.pgsizes;
	memcpy(conn->domain_name, version.domain_name, sizeof(conn->domain_name));

	return 0;
}

/**
 * Settle the version and the limits on a connected socket
 *
 * @param conn The connection to set up; on success it owns sock
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param flags UPCIE_IPC_VERSION_FLAG_OBSERVER to be an observer only, or 0
 *
 * @return As upcie_ipc_conn_open_pumped()
 */
static inline int
upcie_ipc_conn_open_sock_as(struct upcie_ipc_conn *conn, int sock, uint32_t flags)
{
	return upcie_ipc_conn_open_pumped(conn, sock, flags, NULL, NULL);
}

/**
 * Set up a connection on a socket that is already connected, as a client
 *
 * @return As upcie_ipc_conn_open_sock_as()
 */
static inline int
upcie_ipc_conn_open_sock(struct upcie_ipc_conn *conn, int sock)
{
	return upcie_ipc_conn_open_sock_as(conn, sock, 0);
}

/**
 * Connect to a server at a path in the filesystem, and settle the version
 *
 * @param conn The connection to set up
 * @param path The server's socket
 * @param flags UPCIE_IPC_VERSION_FLAG_OBSERVER to be an observer only, as for
 *              a status query that must not become a client, or 0
 *
 * @return As upcie_ipc_conn_open_sock_as(); on error nothing is left open
 */
static inline int
upcie_ipc_conn_open_as(struct upcie_ipc_conn *conn, const char *path, uint32_t flags)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock, err;

	if (!conn || !path || (strlen(path) >= sizeof(addr.sun_path))) {
		return -EINVAL;
	}

	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (sock < 0) {
		return -errno;
	}

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		err = -errno;
		close(sock);
		return err;
	}

	err = upcie_ipc_conn_open_sock_as(conn, sock, flags);
	if (err) {
		close(sock);
		conn->sock = -1;
	}

	return err;
}

/**
 * Connect to a server at a path in the filesystem as a client
 *
 * @return As upcie_ipc_conn_open_as()
 */
static inline int
upcie_ipc_conn_open(struct upcie_ipc_conn *conn, const char *path)
{
	return upcie_ipc_conn_open_as(conn, path, 0);
}

/**
 * Tell whether the server is still there, between commands
 *
 * Notices that wait on the socket go to conn->notice first, since the end of
 * the connection arrives after them.
 *
 * @return 0 when the connection is open, -ENOTCONN when the server ended it,
 *         -EPROTO when a message other than a notice waits, negative errno
 *         on error
 */
static inline int
upcie_ipc_conn_alive(struct upcie_ipc_conn *conn)
{
	for (;;) {
		struct upcie_ipc_hdr peek;
		ssize_t npeek;
		int err;

		do {
			npeek = recv(conn->sock, &peek, sizeof(peek), MSG_PEEK | MSG_DONTWAIT);
		} while ((npeek < 0) && (errno == EINTR));
		if ((npeek < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))) {
			return 0;
		}
		if (npeek < 0) {
			return (errno == ECONNRESET) ? -ENOTCONN : -errno;
		}
		if (!npeek) {
			return -ENOTCONN;
		}
		err = upcie_ipc_conn_notice_take(conn);
		if (err) {
			return err;
		}
	}
}

/**
 * Close the connection; the server releases what the client held
 */
static inline void
upcie_ipc_conn_close(struct upcie_ipc_conn *conn)
{
	if (conn && (conn->sock >= 0)) {
		close(conn->sock);
		conn->sock = -1;
	}
}

/**
 * Get a device's information and capabilities, as VFIO_DEVICE_GET_INFO
 *
 * Find the capabilities with upcie_ipc_info_cap(), info->argsz bytes from info.
 *
 * @param conn The connection
 * @param dev_index The device
 * @param info Buffer for struct vfio_device_info and the capabilities after it
 * @param info_nbytes Its length; info->argsz is set from it
 *
 * @return 0 on success, -ENOSPC when the capabilities do not fit, with
 *         info->argsz the length needed, negative errno as
 *         upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_device_info(struct upcie_ipc_conn *conn, uint32_t dev_index,
			   struct vfio_device_info *info, size_t info_nbytes)
{
	size_t nbytes = sizeof(struct upcie_ipc_hdr) + info_nbytes;
	struct upcie_ipc_device_info *msg;
	int err;

	if ((info_nbytes < sizeof(*info)) || (nbytes > conn->msg_nbytes_max)) {
		return -EINVAL;
	}

	msg = calloc(1, nbytes);
	if (!msg) {
		return -ENOMEM;
	}
	msg->hdr.op = UPCIE_IPC_OP_DEVICE_GET_INFO;
	msg->hdr.nbytes = sizeof(*msg);
	msg->hdr.dev_index = dev_index;
	msg->info.argsz = info_nbytes;

	err = upcie_ipc_conn_request(conn, &msg->hdr, nbytes, NULL, 0, NULL, NULL);
	if (!err && (msg->hdr.nbytes < sizeof(*msg))) {
		err = -EPROTO;
	}
	if (!err) {
		size_t got = msg->hdr.nbytes - sizeof(msg->hdr);

		memcpy(info, &msg->info, got);
		if (msg->info.argsz > info_nbytes) {
			err = -ENOSPC;
		} else if (msg->info.argsz > got) {
			err = -EPROTO;
		}
	}
	free(msg);

	return err;
}

/**
 * Export a range of a region of a device as a dma-buf
 *
 * The dma-buf stays the client's after the connection closes. The server's
 * domain decides which ranges it exports.
 *
 * @param conn The connection
 * @param dev_index The device
 * @param index The region, as VFIO_PCI_BAR0_REGION_INDEX
 * @param offset The range's offset in the region
 * @param nbytes The range's length
 * @param fd Set to the dma-buf, which the caller closes, or -1 on error
 *
 * @return 0 on success, -EPROTO for a reply without one descriptor, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_region_export(struct upcie_ipc_conn *conn, uint32_t dev_index, uint32_t index,
			     uint64_t offset, uint64_t nbytes, int *fd)
{
	struct upcie_ipc_region_export msg = {.hdr = {.op = UPCIE_IPC_OP_DEVICE_REGION_EXPORT,
						      .nbytes = sizeof(msg),
						      .dev_index = dev_index},
					      .index = index,
					      .offset = offset,
					      .nbytes = nbytes};
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0;
	int err;

	*fd = -1;
	err = upcie_ipc_conn_request(conn, &msg.hdr, sizeof(msg), NULL, 0, fds, &nfds);
	if (!err && (nfds != 1)) {
		upcie_ipc_fds_close(fds, &nfds);
		err = -EPROTO;
	}
	if (!err) {
		*fd = fds[0];
	}

	return err;
}

/**
 * Get a region's information and capabilities, and its descriptor
 *
 * @param conn The connection
 * @param dev_index The device
 * @param index The region, as VFIO_PCI_BAR0_REGION_INDEX
 * @param info Buffer for struct vfio_region_info and the capabilities after it
 * @param info_nbytes Its length; info->argsz is set from it
 * @param fd Set to the region's descriptor, or -1 when none came
 *
 * @return 0 on success, -ENOSPC when the capabilities do not fit, with
 *         info->argsz the length needed, negative errno as
 *         upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_region_info(struct upcie_ipc_conn *conn, uint32_t dev_index, uint32_t index,
			   struct vfio_region_info *info, size_t info_nbytes, int *fd)
{
	size_t nbytes = sizeof(struct upcie_ipc_hdr) + info_nbytes;
	struct upcie_ipc_region_info *msg;
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0;
	int err;

	*fd = -1;
	if ((info_nbytes < sizeof(*info)) || (nbytes > conn->msg_nbytes_max)) {
		return -EINVAL;
	}

	msg = calloc(1, nbytes);
	if (!msg) {
		return -ENOMEM;
	}
	msg->hdr.op = UPCIE_IPC_OP_DEVICE_GET_REGION_INFO;
	msg->hdr.nbytes = sizeof(msg->hdr) + sizeof(msg->info);
	msg->hdr.dev_index = dev_index;
	msg->info.argsz = info_nbytes;
	msg->info.index = index;

	err = upcie_ipc_conn_request(conn, &msg->hdr, nbytes, NULL, 0, fds, &nfds);
	if (!err && (nfds > 1)) {
		upcie_ipc_fds_close(fds, &nfds);
		err = -EPROTO;
	}
	if (!err && (msg->hdr.nbytes < sizeof(*msg))) {
		upcie_ipc_fds_close(fds, &nfds);
		err = -EPROTO;
	}
	if (!err) {
		size_t got = msg->hdr.nbytes - sizeof(msg->hdr);

		memcpy(info, &msg->info, got);
		if (msg->info.argsz > info_nbytes) {
			upcie_ipc_fds_close(fds, &nfds);
			err = -ENOSPC;
		} else if (msg->info.argsz > got) {
			upcie_ipc_fds_close(fds, &nfds);
			err = -EPROTO;
		} else if (nfds) {
			*fd = fds[0];
		}
	}
	free(msg);

	return err;
}

/**
 * Reset a device, as VFIO_DEVICE_RESET
 *
 * A server resets a device only for a client that is its only user.
 *
 * @return 0 on success, -EBUSY when another client uses the device, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_device_reset(struct upcie_ipc_conn *conn, uint32_t dev_index)
{
	struct upcie_ipc_hdr msg = {
		.op = UPCIE_IPC_OP_DEVICE_RESET, .nbytes = sizeof(msg), .dev_index = dev_index};

	return upcie_ipc_conn_request(conn, &msg, sizeof(msg), NULL, 0, NULL, NULL);
}

/**
 * Make memory passed as a descriptor reachable by the devices
 *
 * @param conn The connection
 * @param map The command; its header and argsz are set here, and address,
 *            desc_offset and region are taken from the reply
 * @param fd The memfd, or with UPCIE_IPC_DMA_MAP_FLAG_DMABUF the dma-buf
 *
 * @return 0 on success, -EEXIST when the range overlaps a mapping, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_dma_map(struct upcie_ipc_conn *conn, struct upcie_ipc_dma_map *map, int fd)
{
	map->hdr.op = UPCIE_IPC_OP_DMA_MAP;
	map->hdr.nbytes = sizeof(*map);
	map->argsz = sizeof(*map) - sizeof(map->hdr);

	return upcie_ipc_conn_request(conn, &map->hdr, sizeof(*map), &fd, 1, NULL, NULL);
}

/**
 * Remove a mapping made by upcie_ipc_conn_dma_map()
 *
 * @param conn The connection
 * @param region The mapping's region handle, from the reply to the map
 *
 * @return 0 on success, -ENOENT when region names no current mapping of the
 *         client's, -EBUSY when a request or the server's domain holds it,
 *         negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_dma_unmap(struct upcie_ipc_conn *conn, uint64_t region)
{
	struct upcie_ipc_dma_unmap unmap = {
		.hdr = {.op = UPCIE_IPC_OP_DMA_UNMAP, .nbytes = sizeof(unmap)},
		.argsz = sizeof(unmap) - sizeof(unmap.hdr),
		.region = region,
	};

	return upcie_ipc_conn_request(conn, &unmap.hdr, sizeof(unmap), NULL, 0, NULL, NULL);
}

/**
 * Attach to a device, and receive the heap and the address space
 *
 * @param conn The connection
 * @param dev_index The device
 * @param arrangement The enum upcie_ipc_arrangement to ask for, or 0 for the
 *                    server's choice; the reply's arrangement is the one given
 * @param attach Filled from the reply
 * @param heap_fd Set to the heap's memfd, or -1 when none came
 * @param aspace_fd Set to the address space's descriptor, or -1 when none came
 *
 * @return 0 on success, -ENODEV for a device the server does not hold,
 *         -EPERM when the server does not give UPCIE_IPC_ARRANGEMENT_DELEGATED,
 *         as asked for, or at all while it has a heap it cannot seal, -EINVAL when it
 *         differs from that of an earlier attach, -EPROTO when the
 *         descriptors do not match the reply, an errno of the server's
 *         domain, as -EBUSY or -EDQUOT, or a negative errno as
 *         upcie_ipc_conn_request(); on error no descriptor is left open
 */
static inline int
upcie_ipc_conn_attach_as(struct upcie_ipc_conn *conn, uint32_t dev_index, uint8_t arrangement,
			 struct upcie_ipc_attach *attach, int *heap_fd, int *aspace_fd)
{
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0, want;
	int err;

	*heap_fd = -1;
	*aspace_fd = -1;
	memset(attach, 0, sizeof(*attach));
	attach->hdr.op = UPCIE_IPC_OP_ATTACH;
	attach->hdr.nbytes = sizeof(*attach);
	attach->hdr.dev_index = dev_index;
	attach->arrangement = arrangement;

	err = upcie_ipc_conn_request(conn, &attach->hdr, sizeof(*attach), NULL, 0, fds, &nfds);
	if (err) {
		return err;
	}
	want = (attach->heap_nbytes ? 1 : 0) + (attach->aspace_fd ? 1 : 0);
	if ((attach->hdr.nbytes < sizeof(*attach)) || (nfds != want) ||
	    (attach->aspace_kind < UPCIE_IPC_ASPACE_KIND_NONE) ||
	    (attach->aspace_kind > UPCIE_IPC_ASPACE_KIND_DEVICE) ||
	    (attach->iova_policy < UPCIE_IPC_IOVA_POLICY_PHYS) ||
	    (attach->iova_policy > UPCIE_IPC_IOVA_POLICY_ALLOC) ||
	    (attach->arrangement < UPCIE_IPC_ARRANGEMENT_DELEGATED) ||
	    (attach->arrangement > UPCIE_IPC_ARRANGEMENT_MEDIATED) ||
	    upcie_ipc_str_check(attach->bdf, sizeof(attach->bdf))) {
		upcie_ipc_fds_close(fds, &nfds);
		return -EPROTO;
	}
	if (attach->heap_nbytes) {
		*heap_fd = fds[0];
	}
	if (attach->aspace_fd) {
		*aspace_fd = fds[nfds - 1];
	}

	return 0;
}

/**
 * Attach to a device in the arrangement the server chooses; see
 * upcie_ipc_conn_attach_as()
 */
static inline int
upcie_ipc_conn_attach(struct upcie_ipc_conn *conn, uint32_t dev_index,
		      struct upcie_ipc_attach *attach, int *heap_fd, int *aspace_fd)
{
	return upcie_ipc_conn_attach_as(conn, dev_index, 0, attach, heap_fd, aspace_fd);
}

/**
 * End the attachment to a device
 *
 * The client destroys its channels on the device first. Its mappings and heap
 * allocations stay, as they belong to the address space and the connection. A
 * removed device keeps its index for the client until it detaches or closes.
 *
 * @return 0 on success, -EPERM when the client is not attached, -EBUSY while
 *         it has channels on the device or the domain still holds something
 *         of the client's for it, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_detach(struct upcie_ipc_conn *conn, uint32_t dev_index)
{
	struct upcie_ipc_hdr hdr = {
		.op = UPCIE_IPC_OP_DETACH, .nbytes = sizeof(hdr), .dev_index = dev_index};

	return upcie_ipc_conn_request(conn, &hdr, sizeof(hdr), NULL, 0, NULL, NULL);
}

/**
 * Allocate memory from the server's heap
 *
 * @param conn The connection
 * @param nbytes How much
 * @param align Alignment of the start, 0 for the heap's default
 * @param offset Set to the allocation's offset in the heap
 * @param region Set to the allocation's region handle, unless NULL
 *
 * @return 0 on success, -EOPNOTSUPP when the server has no heap, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_heap_alloc(struct upcie_ipc_conn *conn, uint64_t nbytes, uint64_t align,
			  uint64_t *offset, uint64_t *region)
{
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = UPCIE_IPC_OP_HEAP_ALLOC, .nbytes = sizeof(alloc)},
		.nbytes = nbytes,
		.align = align,
	};
	int err;

	err = upcie_ipc_conn_request(conn, &alloc.hdr, sizeof(alloc), NULL, 0, NULL, NULL);
	if (!err) {
		*offset = alloc.offset;
		if (region) {
			*region = alloc.region;
		}
	}

	return err;
}

/**
 * Hand memory from upcie_ipc_conn_heap_alloc() back
 *
 * @return 0 on success, -ENOENT when the client holds no allocation at
 *         offset, -EBUSY when a request or the server's domain holds it,
 *         negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_heap_free(struct upcie_ipc_conn *conn, uint64_t offset)
{
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = UPCIE_IPC_OP_HEAP_FREE, .nbytes = sizeof(alloc)},
		.offset = offset,
	};

	return upcie_ipc_conn_request(conn, &alloc.hdr, sizeof(alloc), NULL, 0, NULL, NULL);
}

/**
 * Read what the server holds
 *
 * @param conn The connection
 * @param buf Buffer for the reply, conn->msg_nbytes_max long to be sure it fits
 * @param buf_nbytes Its length
 * @param status Set to the status inside buf
 * @param status_nbytes Set to the bytes from status to the end of the reply
 *
 * @return 0 on success, -EPROTO when the status is not readable, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_status(struct upcie_ipc_conn *conn, void *buf, size_t buf_nbytes,
		      struct upcie_ipc_status **status, size_t *status_nbytes)
{
	struct upcie_ipc_hdr *msg = buf;
	int err;

	if (!buf || !status || !status_nbytes || (buf_nbytes < sizeof(*msg))) {
		return -EINVAL;
	}

	memset(msg, 0, sizeof(*msg));
	msg->op = UPCIE_IPC_OP_STATUS;
	msg->nbytes = sizeof(*msg);

	err = upcie_ipc_conn_request(conn, msg, buf_nbytes, NULL, 0, NULL, NULL);
	if (err) {
		return err;
	}

	*status = (struct upcie_ipc_status *)((uint8_t *)buf + sizeof(*msg));
	*status_nbytes = msg->nbytes - sizeof(*msg);

	return upcie_ipc_status_check(*status, *status_nbytes);
}

/**
 * Report a mapping the client made itself, or ask the server to remove one
 * it reported
 *
 * @param conn The connection
 * @param report What was mapped, or is to be removed; its header is filled
 *               here. With npages, the physical addresses follow it in the
 *               same buffer. On success, region holds the mapping's handle
 *
 * @return 0 on success, -EEXIST when a mapping overlaps the range, -ENOENT
 *         when a removal names no reported mapping, -EBUSY when a removal
 *         names a mapping whose region is held, -EMSGSIZE when the addresses
 *         do not fit in a message, or another negative errno as
 *         upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_map_report(struct upcie_ipc_conn *conn, struct upcie_ipc_map_report *report)
{
	const uint64_t nbytes = sizeof(*report) + (uint64_t)report->npages * sizeof(uint64_t);

	if (nbytes > conn->msg_nbytes_max) {
		return -EMSGSIZE;
	}
	report->hdr.op = UPCIE_IPC_OP_MAP_REPORT;
	report->hdr.nbytes = (uint32_t)nbytes;

	return upcie_ipc_conn_request(conn, &report->hdr, (size_t)nbytes, NULL, 0, NULL, NULL);
}

/**
 * A client's channel: the reply that created it, its rings mapped, and its
 * wake socket
 *
 * It does not use the connection after its creation, so one thread may use
 * the channel while another sends commands on the connection.
 */
struct upcie_ipc_channel {
	struct upcie_ipc_channel_info info; ///< The reply to UPCIE_IPC_OP_CHANNEL_CREATE
	int fd;                        ///< The channel's memfd, -1 when closed
	int wake_fd;                   ///< The client's end of the wake socket, -1 when closed
	void *mem;                     ///< The channel's memory, mem_nbytes of it mapped
	uint64_t mem_nbytes;           ///< upcie_ipc_channel_nbytes() of info
	struct upcie_ring *sq;         ///< The submission ring, the client its producer
	struct upcie_ring *cq;         ///< The completion ring, the server its producer
	uint8_t *sq_slots;
	uint8_t *cq_slots;
	uint64_t sq_tail; ///< Slots placed
	uint64_t cq_head; ///< Completions taken
};

static inline int
upcie_ipc_channel_geometry_ok(const struct upcie_ipc_channel_info *info, uint64_t fd_nbytes)
{
	uint32_t vals[] = {info->sq_nslots, info->cq_nslots, info->sq_slot_nbytes,
			   info->cq_slot_nbytes};

	if (!info->sq_entry_slots_max || (info->sq_entry_slots_max > info->sq_nslots)) {
		return 0;
	}

	for (size_t i = 0; i < sizeof(vals) / sizeof(*vals); ++i) {
		if (!vals[i] || (vals[i] & (vals[i] - 1))) {
			return 0;
		}
	}

	// Each product is below 2^63, so the sum cannot wrap
	return (info->sq_slot_nbytes >= UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN) &&
	       (info->cq_slot_nbytes >= UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN) &&
	       (upcie_ipc_channel_nbytes(info) <= fd_nbytes);
}

/**
 * Destroy a channel and leave its rings mapped
 *
 * When the server answers, the completion ring holds the completion of every
 * request the server took, with error ECANCELED for a request the server
 * aborted. upcie_ipc_channel_reap() takes them, until upcie_ipc_channel_unmap().
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_channel_destroy_mapped(struct upcie_ipc_conn *conn, struct upcie_ipc_channel *chan)
{
	struct upcie_ipc_channel_info cmd = {
		.hdr = {.op = UPCIE_IPC_OP_CHANNEL_DESTROY,
			.nbytes = sizeof(cmd),
			.dev_index = chan->info.hdr.dev_index},
		.channel_id = chan->info.channel_id,
	};

	return upcie_ipc_conn_request(conn, &cmd.hdr, sizeof(cmd), NULL, 0, NULL, NULL);
}

/**
 * Create a channel for a device the client is attached to, with the domain's
 * payloads, and map its rings
 *
 * @param conn The connection
 * @param dev_index The device
 * @param sq_nslots Slots wanted in the submission ring, a power of two, or
 *                    0 for the server's choice
 * @param cq_nslots Likewise for the completion ring
 * @param payload The domain's payload of the command, or NULL
 * @param payload_nbytes Its length
 * @param reply Set to the domain's payload of the reply, or NULL to drop it
 * @param reply_nbytes The room at reply; set to the payload's length
 * @param chan Filled from the reply
 *
 * @return 0 on success, -EMSGSIZE when the payload exceeds the agreed message
 *         length or the reply's exceeds the room, -EPROTO when the reply
 *         describes rings that do not fit the memory passed, negative errno
 *         as upcie_ipc_conn_request(); on error no channel is left
 */
static inline int
upcie_ipc_conn_channel_create_with(struct upcie_ipc_conn *conn, uint32_t dev_index,
				   uint32_t sq_nslots, uint32_t cq_nslots, const void *payload,
				   uint32_t payload_nbytes, void *reply, uint32_t *reply_nbytes,
				   struct upcie_ipc_channel *chan)
{
	struct upcie_ipc_channel_info *info = &chan->info;
	struct upcie_ipc_channel_info *msg;
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0, got;
	socklen_t type_nbytes = sizeof(int);
	struct stat st;
	int err, type = 0;

	memset(chan, 0, sizeof(*chan));
	chan->fd = -1;
	chan->wake_fd = -1;
	if (payload_nbytes > conn->msg_nbytes_max - sizeof(*msg)) {
		return -EMSGSIZE;
	}
	msg = calloc(1, conn->msg_nbytes_max);
	if (!msg) {
		return -ENOMEM;
	}
	msg->hdr.op = UPCIE_IPC_OP_CHANNEL_CREATE;
	msg->hdr.nbytes = (uint32_t)sizeof(*msg) + payload_nbytes;
	msg->hdr.dev_index = dev_index;
	msg->sq_nslots = sq_nslots;
	msg->cq_nslots = cq_nslots;
	if (payload_nbytes) {
		memcpy(msg + 1, payload, payload_nbytes);
	}

	err = upcie_ipc_conn_request(conn, &msg->hdr, conn->msg_nbytes_max, NULL, 0, fds, &nfds);
	if (err) {
		free(msg);
		return err;
	}
	*info = *msg;
	got = (msg->hdr.nbytes > sizeof(*msg)) ? msg->hdr.nbytes - (uint32_t)sizeof(*msg) : 0;
	if (reply && reply_nbytes) {
		err = (got > *reply_nbytes) ? -EMSGSIZE : 0;
		if (!err) {
			memcpy(reply, msg + 1, got);
			*reply_nbytes = got;
		}
	}
	free(msg);
	if (err || (info->hdr.nbytes < sizeof(*info)) || (nfds != 2) || fstat(fds[0], &st) ||
	    !upcie_ipc_channel_geometry_ok(info, (uint64_t)st.st_size) ||
	    (sq_nslots && (info->sq_nslots > sq_nslots)) ||
	    (cq_nslots && (info->cq_nslots > cq_nslots)) ||
	    getsockopt(fds[1], SOL_SOCKET, SO_TYPE, &type, &type_nbytes) ||
	    (type != SOCK_SEQPACKET)) {
		// Destroyed before the wake socket closes, which would end the connection
		upcie_ipc_conn_channel_destroy_mapped(conn, chan);
		upcie_ipc_fds_close(fds, &nfds);
		return err ? err : -EPROTO;
	}
	chan->mem_nbytes = upcie_ipc_channel_nbytes(info);
	chan->mem = mmap(NULL, chan->mem_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
	if (chan->mem == MAP_FAILED) {
		err = -errno;
		chan->mem = NULL;
		upcie_ipc_conn_channel_destroy_mapped(conn, chan);
		upcie_ipc_fds_close(fds, &nfds);
		return err;
	}
	chan->fd = fds[0];
	chan->wake_fd = fds[1];
	chan->sq = chan->mem;
	chan->cq = (void *)((uint8_t *)chan->mem + upcie_ipc_channel_cq_offset(info));
	chan->sq_slots = (uint8_t *)chan->sq + sizeof(struct upcie_ring);
	chan->cq_slots = (uint8_t *)chan->cq + sizeof(struct upcie_ring);

	return 0;
}

/**
 * Create a channel for a device the client is attached to, and map its rings
 *
 * @return As upcie_ipc_conn_channel_create_with(), without payloads
 */
static inline int
upcie_ipc_conn_channel_create(struct upcie_ipc_conn *conn, uint32_t dev_index, uint32_t sq_nslots,
			      uint32_t cq_nslots, struct upcie_ipc_channel *chan)
{
	return upcie_ipc_conn_channel_create_with(conn, dev_index, sq_nslots, cq_nslots, NULL,
						  0, NULL, NULL, chan);
}

/**
 * Unmap a channel's rings, and close its memfd and its wake socket
 */
static inline void
upcie_ipc_channel_unmap(struct upcie_ipc_channel *chan)
{
	if (chan->mem) {
		munmap(chan->mem, chan->mem_nbytes);
		chan->mem = NULL;
	}
	if (chan->fd >= 0) {
		close(chan->fd);
		chan->fd = -1;
	}
	if (chan->wake_fd >= 0) {
		close(chan->wake_fd);
		chan->wake_fd = -1;
	}
}

/**
 * Destroy a channel, once the device has completed what the server took from
 * it or the server has aborted it, and unmap its rings
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_request(); the rings
 *         are unmapped on success and on -ENOENT, where the server has no
 *         such channel. On another error the channel stays mapped, for
 *         another destroy, or for upcie_ipc_channel_unmap()
 */
static inline int
upcie_ipc_conn_channel_destroy(struct upcie_ipc_conn *conn, struct upcie_ipc_channel *chan)
{
	int err = upcie_ipc_conn_channel_destroy_mapped(conn, chan);

	// A server that failed to destroy the channel may still complete its requests
	if (!err || (err == -ENOENT)) {
		upcie_ipc_channel_unmap(chan);
	}

	return err;
}

/**
 * Wake the server when the server's flags, the submission ring's consumer
 * line or the completion ring's producer line, ask for a wake-up
 *
 * @return 0, also when a wake-up waits on the socket already, or a negative
 *         errno of send()
 */
static inline int
upcie_ipc_channel_wake_server(struct upcie_ipc_channel *chan, uint32_t *flags)
{
	if (!(__atomic_load_n(flags, __ATOMIC_SEQ_CST) & UPCIE_RING_FLAG_NEED_WAKEUP)) {
		return 0;
	}
	if ((send(chan->wake_fd, "", 1, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) && (errno != EAGAIN)) {
		return -errno;
	}

	return 0;
}

/**
 * Place requests in a channel's submission ring
 *
 * @param chan The channel
 * @param reqs Requests back to back, each starting with struct
 *             upcie_ring_req and taking its nslots slots of
 *             info.sq_slot_nbytes
 * @param n How many
 *
 * @return The requests placed, as many whole ones as the ring has room for,
 *         or -EINVAL when the first one's nslots is 0 or above
 *         info.sq_entry_slots_max; placing stops before a later such one. A
 *         failure to wake the server means the server is gone, which the
 *         connection shows
 */
static inline int
upcie_ipc_channel_place(struct upcie_ipc_channel *chan, const void *reqs, uint32_t n)
{
	const uint32_t nslots = chan->info.sq_nslots, ssz = chan->info.sq_slot_nbytes;
	uint64_t head = __atomic_load_n(&chan->sq->cons.head, __ATOMIC_ACQUIRE);
	uint32_t room = upcie_ring_room(chan->sq_tail, head, nslots), used = 0, placed;
	const uint8_t *src = reqs;

	for (placed = 0; placed < n; ++placed) {
		struct upcie_ring_req req;

		memcpy(&req, src, sizeof(req));
		if (!req.nslots || (req.nslots > chan->info.sq_entry_slots_max)) {
			if (!placed) {
				return -EINVAL;
			}
			break;
		}
		if (req.nslots > room - used) {
			break;
		}
		for (uint32_t j = 0; j < req.nslots; ++j) {
			memcpy(upcie_ring_slot(chan->sq_slots, nslots, ssz,
					       chan->sq_tail + used + j),
			       src + (size_t)j * ssz, ssz);
		}
		used += req.nslots;
		src += (size_t)req.nslots * ssz;
	}
	if (!used) {
		return 0;
	}
	chan->sq_tail += used;
	__atomic_store_n(&chan->sq->prod.tail, chan->sq_tail, __ATOMIC_SEQ_CST);
	upcie_ipc_channel_wake_server(chan, &chan->sq->cons.flags);

	return (int)placed;
}

/**
 * Take completions from a channel's completion ring
 *
 * Taking completions frees credits, so the server is woken when it waits for
 * them.
 *
 * @param chan The channel
 * @param cpls Room for max completions, each info.cq_slot_nbytes long
 * @param max How many
 *
 * @return The completions taken, or -EPROTO when the server's tail lies behind
 *         the completions taken or more than the ring's slots ahead of them
 */
static inline int
upcie_ipc_channel_reap(struct upcie_ipc_channel *chan, void *cpls, uint32_t max)
{
	const uint32_t nslots = chan->info.cq_nslots, esz = chan->info.cq_slot_nbytes;
	uint64_t tail = __atomic_load_n(&chan->cq->prod.tail, __ATOMIC_ACQUIRE);
	uint64_t avail = tail - chan->cq_head;
	uint32_t n = (avail < max) ? (uint32_t)avail : max;

	// The server writes the tail, in memory it shares with the client
	if (avail > nslots) {
		return -EPROTO;
	}
	if (!n) {
		return 0;
	}
	for (uint32_t i = 0; i < n; ++i) {
		memcpy((uint8_t *)cpls + (size_t)i * esz,
		       upcie_ring_slot(chan->cq_slots, nslots, esz, chan->cq_head + i), esz);
	}
	chan->cq_head += n;
	__atomic_store_n(&chan->cq->cons.head, chan->cq_head, __ATOMIC_SEQ_CST);
	upcie_ipc_channel_wake_server(chan, &chan->cq->prod.flags);

	return (int)n;
}

/**
 * Wait until the server has placed count completions in a channel, counted
 * as the completion ring's tail, from 0
 *
 * Asks the server to wake the client once the tail reaches count, and waits
 * on the channel's wake socket. A client with requests in flight waits so for
 * the last one it needs and is woken once, not at every completion.
 *
 * @return 0 when the tail reached count, as for a count at or behind the
 *         completions taken, -EINVAL when count lies more than the ring's
 *         slots past the completions taken, -ETIMEDOUT after
 *         timeout_ms in all, -ENOTCONN when the server closed its end,
 *         negative errno of poll()
 */
static inline int
upcie_ipc_channel_wait_for(struct upcie_ipc_channel *chan, uint64_t count, int timeout_ms)
{
	const uint32_t want = UPCIE_RING_FLAG_NEED_WAKEUP | UPCIE_RING_FLAG_WAKE_AT;
	int64_t deadline_ms = 0;
	struct timespec now;
	int err = 0;

	if (count <= chan->cq_head) {
		return 0;
	}
	if ((count - chan->cq_head) > chan->info.cq_nslots) {
		return -EINVAL;
	}
	if (timeout_ms >= 0) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		deadline_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000 + timeout_ms;
	}
	__atomic_store_n(&chan->cq->cons.wake_at, count, __ATOMIC_RELEASE);
	__atomic_fetch_or(&chan->cq->cons.flags, want, __ATOMIC_SEQ_CST);
	for (;;) {
		struct pollfd pfd = {.fd = chan->wake_fd, .events = POLLIN};
		int left = timeout_ms;
		char drain[64];
		ssize_t got;
		int rc;

		if (__atomic_load_n(&chan->cq->prod.tail, __ATOMIC_SEQ_CST) >= count) {
			break;
		}
		if (timeout_ms >= 0) {
			int64_t now_ms;

			clock_gettime(CLOCK_MONOTONIC, &now);
			now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
			left = (now_ms >= deadline_ms) ? 0 : (int)(deadline_ms - now_ms);
		}
		rc = poll(&pfd, 1, left);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			err = -errno;
			break;
		}
		if (!rc) {
			err = -ETIMEDOUT;
			break;
		}
		if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
			err = -ENOTCONN;
		} else {
			// Every wake-up is one byte, so an empty receive is the server's close
			do {
				got = recv(chan->wake_fd, drain, sizeof(drain), MSG_DONTWAIT);
			} while (got > 0);
			err = got ? 0 : -ENOTCONN;
		}
		// A server may publish, wake the client and close before the client looks
		if (err) {
			if (__atomic_load_n(&chan->cq->prod.tail, __ATOMIC_SEQ_CST) >= count) {
				err = 0;
			}
			break;
		}
	}
	__atomic_fetch_and(&chan->cq->cons.flags, ~want, __ATOMIC_RELAXED);

	return err;
}

/**
 * Wait until a channel's completion ring holds a completion
 *
 * @return As upcie_ipc_channel_wait_for()
 */
static inline int
upcie_ipc_channel_wait(struct upcie_ipc_channel *chan, int timeout_ms)
{
	return upcie_ipc_channel_wait_for(chan, chan->cq_head + 1, timeout_ms);
}

#endif /* __UPCIE_IPC_H */
