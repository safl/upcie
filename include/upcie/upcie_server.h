// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The server's end of the protocol of upcie_ipc.h
 *
 * Helpers for answering clients: who is connected, the reply to
 * UPCIE_IPC_OP_VERSION, replies and failures, and notices.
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

#endif /* __UPCIE_SERVER_H */
