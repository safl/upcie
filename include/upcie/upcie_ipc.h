// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The protocol between a client and a device server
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
 * error, and carries a payload only where its operation says so.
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
 * This protocol is separate from that of nvme_cplane.h, on a socket of its
 * own, so a server can serve both while clients move to this one.
 *
 * @file upcie_ipc.h
 * @version 0.13.0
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

		hdr.msg_control = control;
		hdr.msg_controllen = CMSG_SPACE(sizeof(int) * msg->nfds);

		cmsg = CMSG_FIRSTHDR(&hdr);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * msg->nfds);
		memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * msg->nfds);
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

/**
 * Receive one message and the descriptors that came with it
 *
 * Received descriptors are installed whether or not they were asked for, so
 * with fds or nfds NULL they are closed here rather than leaked. A message
 * whose length is not the nbytes of its header, one longer than buf_nbytes,
 * descriptors other than the nfds of its header, or MSG_CTRUNC, which leaves a
 * short list that looks complete, is refused with -EPROTO after closing
 * everything that arrived.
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
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_FDS_MAX)] = {0};
	struct iovec iov = {.iov_base = buf, .iov_len = buf_nbytes};
	struct msghdr hdr = {0};
	struct cmsghdr *cmsg;
	int got[UPCIE_IPC_FDS_MAX];
	uint32_t ngot = 0;
	int bad, excess = 0;
	ssize_t nread;

	if ((sock < 0) || !buf || (buf_nbytes < sizeof(*buf))) {
		return -EINVAL;
	}
	if (nfds) {
		*nfds = 0;
	}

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

	for (cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
		size_t n;

		if ((cmsg->cmsg_level != SOL_SOCKET) || (cmsg->cmsg_type != SCM_RIGHTS)) {
			continue;
		}
		n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < n; ++i) {
			int fd;

			memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
			if (ngot < UPCIE_IPC_FDS_MAX) {
				got[ngot++] = fd;
			} else {
				close(fd);
				excess = 1;
			}
		}
	}

	bad = excess || (hdr.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ||
	      (nread < (ssize_t)sizeof(*buf)) || (buf->nbytes != (size_t)nread) ||
	      (buf->nfds != ngot);
	if (bad || !fds || !nfds) {
		for (uint32_t i = 0; i < ngot; ++i) {
			close(got[i]);
		}
		if (bad) {
			UPCIE_DEBUG("FAILED: not a message; nread(%zd) flags(0x%x) ngot(%u)",
				    nread, hdr.msg_flags, ngot);
			return -EPROTO;
		}
		return 0;
	}

	*nfds = ngot;
	memcpy(fds, got, sizeof(int) * ngot);

	return 0;
}

/**
 * A client's connection to a server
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

	/**
	 * Called with each notice that arrives while waiting for a reply, or
	 * NULL to drop them; descriptors that came with it are closed after it
	 * returns
	 */
	void (*notice)(void *arg, const struct upcie_ipc_hdr *msg);
	void *notice_arg; ///< Passed to notice
};

/**
 * Receive one notice and give it to conn->notice
 *
 * @return 0 on success, -EPROTO when what arrived is not a notice, negative
 *         errno when the receive failed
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
	if (!err && !(msg->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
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
 * @param msg The command, of op UPCIE_IPC_OP_DOMAIN; its msg_id, flags, error
 *            and nfds are set here, and nbytes is taken from it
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
 * @param recv_nfds Set to how many descriptors arrived with the reply, or NULL
 *
 * @return 0 on success, the negated errno of a reply with
 *         UPCIE_IPC_HDR_FLAG_ERROR, -EMSGSIZE when the command is longer or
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
	if (!conn || !msg || (buf_nbytes < msg->nbytes)) {
		return -EINVAL;
	}
	if ((msg->nbytes < sizeof(*msg)) || (msg->nbytes > conn->msg_nbytes_max) ||
	    (send_nfds > conn->fds_max)) {
		return -EMSGSIZE;
	}

	op = msg->op;
	msg_id = conn->msg_id_next++;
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

		// A notice may be longer than the reply the caller made room for
		do {
			npeek = recv(conn->sock, &peek, sizeof(peek), MSG_PEEK);
		} while ((npeek < 0) && (errno == EINTR));
		if (npeek < 0) {
			return (errno == ECONNRESET) ? -ENOTCONN : -errno;
		}
		if ((npeek == (ssize_t)sizeof(peek)) &&
		    (peek.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) && (peek.nbytes > buf_nbytes) &&
		    (peek.nbytes <= conn->msg_nbytes_max)) {
			into = malloc(peek.nbytes);
			if (!into) {
				return -ENOMEM;
			}
			into_nbytes = peek.nbytes;
		}

		err = upcie_ipc_recv(conn->sock, into, into_nbytes, recv_fds, &nfds, 0);
		if (recv_nfds) {
			*recv_nfds = nfds;
		}
		if (!err && (into == msg) &&
		    ((msg->flags & UPCIE_IPC_HDR_TYPE_MASK) == UPCIE_IPC_HDR_TYPE_REPLY)) {
			break;
		}
		if (!err && !(into->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
			UPCIE_DEBUG("FAILED: the server sent op(%u) wanting a reply", into->op);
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
	if (msg->flags & UPCIE_IPC_HDR_FLAG_ERROR) {
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return (msg->error && (msg->error < 4096)) ? -(int)msg->error : -EPROTO;
	}

	return 0;
}

/**
 * Settle the version and the limits on a connected socket
 *
 * @param conn The connection to set up; on success it owns sock
 * @param sock A connected SOCK_SEQPACKET unix socket
 *
 * @return 0 on success, -EPROTONOSUPPORT when the server speaks another major
 *         version, with conn->major set to it, -EPROTO when the reply breaks
 *         the rules of UPCIE_IPC_OP_VERSION, negative errno on error
 */
static inline int
upcie_ipc_conn_open_sock(struct upcie_ipc_conn *conn, int sock)
{
	struct upcie_ipc_version version = {
		.hdr = {.op = UPCIE_IPC_OP_VERSION, .nbytes = sizeof(version)},
		.major = UPCIE_IPC_VERSION_MAJOR,
		.minor = UPCIE_IPC_VERSION_MINOR,
		.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX,
		.fds_max = UPCIE_IPC_FDS_MAX,
	};
	int err;

	if (!conn || (sock < 0)) {
		return -EINVAL;
	}

	memset(conn, 0, sizeof(*conn));
	conn->sock = sock;
	conn->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE;
	conn->fds_max = UPCIE_IPC_FDS_BASE;

	err = upcie_ipc_conn_request(conn, &version.hdr, sizeof(version), NULL, 0, NULL, NULL);
	conn->major = version.major;
	if (err) {
		return err;
	}
	if ((version.major != UPCIE_IPC_VERSION_MAJOR) ||
	    (version.minor > UPCIE_IPC_VERSION_MINOR) ||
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
 * Connect to a server at a path in the filesystem, and settle the version
 *
 * @param conn The connection to set up
 * @param path The server's socket
 *
 * @return As upcie_ipc_conn_open_sock(); on error nothing is left open
 */
static inline int
upcie_ipc_conn_open(struct upcie_ipc_conn *conn, const char *path)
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

	err = upcie_ipc_conn_open_sock(conn, sock);
	if (err) {
		close(sock);
		conn->sock = -1;
	}

	return err;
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
 * @param map The command; its header and argsz are set here, and address and
 *            desc_offset are taken from the reply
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
 * @return 0 on success, -ENOENT when address and size are not those of one
 *         mapping, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_dma_unmap(struct upcie_ipc_conn *conn, uint64_t address, uint64_t size)
{
	struct upcie_ipc_dma_unmap unmap = {
		.hdr = {.op = UPCIE_IPC_OP_DMA_UNMAP, .nbytes = sizeof(unmap)},
		.argsz = sizeof(unmap) - sizeof(unmap.hdr),
		.address = address,
		.size = size,
	};

	return upcie_ipc_conn_request(conn, &unmap.hdr, sizeof(unmap), NULL, 0, NULL, NULL);
}

/**
 * Attach to a device, and receive the heap and the address space
 *
 * @param conn The connection
 * @param dev_index The device
 * @param attach Filled from the reply
 * @param heap_fd Set to the heap's memfd, or -1 when none came
 * @param aspace_fd Set to the address space's descriptor, or -1 when none came
 *
 * @return 0 on success, -ENODEV for a device the server does not hold,
 *         -EPROTO when the descriptors do not match the reply, negative errno
 *         as upcie_ipc_conn_request(); on error no descriptor is left open
 */
static inline int
upcie_ipc_conn_attach(struct upcie_ipc_conn *conn, uint32_t dev_index,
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

	err = upcie_ipc_conn_request(conn, &attach->hdr, sizeof(*attach), NULL, 0, fds, &nfds);
	if (err) {
		return err;
	}
	want = (attach->heap_nbytes ? 1 : 0) + (attach->aspace_fd ? 1 : 0);
	if ((attach->hdr.nbytes < sizeof(*attach)) || (nfds != want) ||
	    (attach->aspace_kind < UPCIE_IPC_ASPACE_KIND_NONE) ||
	    (attach->aspace_kind > UPCIE_IPC_ASPACE_KIND_TYPE1) ||
	    (attach->iova_policy < UPCIE_IPC_IOVA_POLICY_PHYS) ||
	    (attach->iova_policy > UPCIE_IPC_IOVA_POLICY_ALLOC) ||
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
 * Allocate memory from the server's heap
 *
 * @param conn The connection
 * @param nbytes How much
 * @param align Alignment of the start, 0 for the heap's default
 * @param offset Set to the allocation's offset in the heap
 *
 * @return 0 on success, -EOPNOTSUPP when the server has no heap, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_heap_alloc(struct upcie_ipc_conn *conn, uint64_t nbytes, uint64_t align,
			  uint64_t *offset)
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
	}

	return err;
}

/**
 * Hand memory from upcie_ipc_conn_heap_alloc() back
 *
 * @return 0 on success, -ENOENT when the client holds no allocation at
 *         offset, negative errno as upcie_ipc_conn_request()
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
 * Report a mapping the client made, or removed, itself
 *
 * @param conn The connection
 * @param report What was mapped or removed; its header is filled here
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_map_report(struct upcie_ipc_conn *conn, struct upcie_ipc_map_report *report)
{
	report->hdr.op = UPCIE_IPC_OP_MAP_REPORT;
	report->hdr.nbytes = sizeof(*report);

	return upcie_ipc_conn_request(conn, &report->hdr, sizeof(*report), NULL, 0, NULL, NULL);
}

#endif /* __UPCIE_IPC_H */
