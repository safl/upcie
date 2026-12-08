// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Check a server against the MUSTs of the device server protocol a client can observe
 * ===================================================================================
 *
 * upcie_ipc_conform_run() connects to a server's socket, once per check, and sends what a
 * conforming client would not: commands before VERSION, a second VERSION, replies, malformed
 * headers and frames, short commands, unknown operations, and posted commands from an observer,
 * before VERSION, or of an operation other than DOMAIN. It compares what comes back with
 * docs/src/upcie_ipc.md, sections 3 to 7. The messages are built here rather than by upcie_ipc.h,
 * whose client sends none of them.
 *
 * The checks need no device and no domain, and a conforming server allocates nothing for them: a
 * check that needs a device accepts ENODEV from a server without one. What a check cannot
 * observe, such as whether the server reads the next command before it answers, is not checked.
 *
 * @file upcie_ipc_conform.h
 * @version 0.13.1
 */

#ifndef __UPCIE_IPC_CONFORM_H
#define __UPCIE_IPC_CONFORM_H

/** An operation number the protocol does not define */
#define UPCIE_IPC_CONFORM_OP_UNKNOWN 0x7FFFU

/** How long a check waits for a reply or for the server to close, by default */
#define UPCIE_IPC_CONFORM_TIMEOUT_MS 2000

/**
 * Called once per check with its name, 0 when the server conformed or -1, and what differed
 */
typedef void (*upcie_ipc_conform_report_fn)(void *arg, const char *name, int failed,
					    const char *why);

struct upcie_ipc_conform {
	const char *path;
	int timeout_ms;
	char why[256];
};

static inline int
upcie_ipc_conform_fail(struct upcie_ipc_conform *cf, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static inline int
upcie_ipc_conform_fail(struct upcie_ipc_conform *cf, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(cf->why, sizeof(cf->why), fmt, ap);
	va_end(ap);

	return -1;
}

/**
 * The name of an errno the protocol uses, or "errno" for another
 */
static inline const char *
upcie_ipc_conform_errname(uint32_t err)
{
	switch (err) {
	case EPROTO:
		return "EPROTO";
	case EPERM:
		return "EPERM";
	case ENOSYS:
		return "ENOSYS";
	case EINVAL:
		return "EINVAL";
	case ENODEV:
		return "ENODEV";
	case EPROTONOSUPPORT:
		return "EPROTONOSUPPORT";
	case EOPNOTSUPP:
		return "EOPNOTSUPP";
	case EACCES:
		return "EACCES";
	case EMSGSIZE:
		return "EMSGSIZE";
	case ENOENT:
		return "ENOENT";
	case EIO:
		return "EIO";
	}
	return "errno";
}

static inline int
upcie_ipc_conform_connect(struct upcie_ipc_conform *cf)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock;

	if (strlen(cf->path) >= sizeof(addr.sun_path)) {
		return -ENAMETOOLONG;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cf->path);
	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (sock < 0) {
		return -errno;
	}
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		int err = -errno;

		close(sock);
		return err;
	}

	return sock;
}

/**
 * Send nbytes of buf as one packet, whatever its header says
 */
static inline int
upcie_ipc_conform_send(int sock, const void *buf, size_t nbytes)
{
	ssize_t sent = send(sock, buf, nbytes, MSG_NOSIGNAL);

	if (sent < 0) {
		return -errno;
	}

	return (sent == (ssize_t)nbytes) ? 0 : -EIO;
}

/**
 * Receive one packet other than a notice, keeping the descriptors that came with it in fds and
 * their number in nfds, or closing them when fds is NULL
 *
 * A server MAY send a notice at any time, as section 7 says, so a notice is not taken as the
 * reply.
 *
 * @return Its length; 0 when the server closed the connection; -ETIMEDOUT when nothing came
 *         within the timeout; negative errno otherwise
 */
static inline int
upcie_ipc_conform_recv_fds(struct upcie_ipc_conform *cf, int sock, void *buf, size_t nbytes,
			   int *fds, int *nfds)
{
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_RECV_FDS_MAX)];
	struct iovec iov = {.iov_base = buf, .iov_len = nbytes};
	struct msghdr hdr = {.msg_iov = &iov, .msg_iovlen = 1};
	struct pollfd pfd = {.fd = sock, .events = POLLIN};
	int got[UPCIE_IPC_RECV_FDS_MAX];
	struct cmsghdr *cmsg;
	ssize_t nread;
	int ready, ngot;

	do {
		do {
			ready = poll(&pfd, 1, cf->timeout_ms);
		} while ((ready < 0) && (errno == EINTR));
		if (ready < 0) {
			return -errno;
		}
		if (!ready) {
			return -ETIMEDOUT;
		}

		hdr.msg_control = control;
		hdr.msg_controllen = sizeof(control);
		nread = recvmsg(sock, &hdr, MSG_CMSG_CLOEXEC);
		if (nread < 0) {
			return ((errno == ECONNRESET) || (errno == EPIPE)) ? 0 : -errno;
		}
		ngot = 0;
		for (cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = upcie_ipc_cmsg_next(&hdr, cmsg)) {
			if ((cmsg->cmsg_level == SOL_SOCKET) && (cmsg->cmsg_type == SCM_RIGHTS)) {
				size_t n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);

				for (size_t i = 0; i < n; ++i) {
					int fd;

					memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int),
					       sizeof(int));
					if (fds && (ngot < UPCIE_IPC_RECV_FDS_MAX)) {
						got[ngot++] = fd;
					} else {
						close(fd);
					}
				}
			}
		}
		if (((size_t)nread >= sizeof(struct upcie_ipc_hdr)) &&
		    upcie_ipc_hdr_is_notice(buf)) {
			for (int i = 0; i < ngot; ++i) {
				close(got[i]);
			}
			continue;
		}
		break;
	} while (1);

	if (fds) {
		memcpy(fds, got, (size_t)ngot * sizeof(*fds));
		*nfds = ngot;
	}

	return (int)nread;
}

/**
 * Receive one packet other than a notice, closing what descriptors came with it
 */
static inline int
upcie_ipc_conform_recv(struct upcie_ipc_conform *cf, int sock, void *buf, size_t nbytes)
{
	return upcie_ipc_conform_recv_fds(cf, sock, buf, nbytes, NULL, NULL);
}

static inline void
upcie_ipc_conform_cmd(struct upcie_ipc_hdr *cmd, uint16_t op, uint16_t msg_id, uint32_t nbytes)
{
	memset(cmd, 0, nbytes);
	cmd->op = op;
	cmd->msg_id = msg_id;
	cmd->nbytes = nbytes;
	cmd->flags = UPCIE_IPC_HDR_TYPE_COMMAND;
}

/**
 * Check that a reply of n bytes answers cmd: a reply of the same msg_id, op and dev_index, whose
 * error agrees with its flags, as section 4 says
 */
static inline int
upcie_ipc_conform_reply_of(struct upcie_ipc_conform *cf, const struct upcie_ipc_hdr *cmd,
			   const struct upcie_ipc_hdr *reply, int n)
{
	if (n == 0) {
		return upcie_ipc_conform_fail(cf, "the server closed the connection unanswered");
	}
	if (n < 0) {
		return upcie_ipc_conform_fail(cf, "no reply; err(%d)", n);
	}
	if ((size_t)n < sizeof(*reply) || (reply->nbytes != (uint32_t)n)) {
		return upcie_ipc_conform_fail(cf, "a reply of %d bytes whose nbytes is %u", n,
					      ((size_t)n < sizeof(*reply)) ? 0 : reply->nbytes);
	}
	if ((reply->flags & UPCIE_IPC_HDR_TYPE_MASK) != UPCIE_IPC_HDR_TYPE_REPLY) {
		return upcie_ipc_conform_fail(cf, "a reply of type %u",
					      reply->flags & UPCIE_IPC_HDR_TYPE_MASK);
	}
	if ((reply->msg_id != cmd->msg_id) || (reply->op != cmd->op) ||
	    (reply->dev_index != cmd->dev_index)) {
		return upcie_ipc_conform_fail(
			cf, "the reply has msg_id(%u) op(%u) dev_index(%u), the command %u %u %u",
			reply->msg_id, reply->op, reply->dev_index, cmd->msg_id, cmd->op,
			cmd->dev_index);
	}
	if (!(reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) != !reply->error) {
		return upcie_ipc_conform_fail(cf, "the reply's flags(0x%x) and error(%u) disagree",
					      reply->flags, reply->error);
	}
	if (reply->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) {
		return upcie_ipc_conform_fail(cf, "a reply with UPCIE_IPC_HDR_FLAG_NO_REPLY");
	}

	return 0;
}

/**
 * Check that the reply fails cmd with one of the errnos in want, nwant of them
 */
static inline int
upcie_ipc_conform_failed_with(struct upcie_ipc_conform *cf, const struct upcie_ipc_hdr *cmd,
			      const struct upcie_ipc_hdr *reply, int n, const uint32_t *want,
			      size_t nwant)
{
	if (upcie_ipc_conform_reply_of(cf, cmd, reply, n)) {
		return -1;
	}
	for (size_t i = 0; i < nwant; ++i) {
		if ((reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) && (reply->error == want[i])) {
			return 0;
		}
	}

	if (!(reply->flags & UPCIE_IPC_HDR_FLAG_ERROR)) {
		return upcie_ipc_conform_fail(cf, "op(%u) succeeded; the specification gives %s",
					      cmd->op, upcie_ipc_conform_errname(want[0]));
	}

	return upcie_ipc_conform_fail(
		cf, "op(%u) failed with %s(%u); the specification gives %s%s", cmd->op,
		upcie_ipc_conform_errname(reply->error), reply->error,
		upcie_ipc_conform_errname(want[0]), (nwant > 1) ? " or another listed" : "");
}

/**
 * Check that the server closes the connection, after at most one reply, which fails with err;
 * with cmd NULL the reply need not come, and need only fail with err when it does
 */
static inline int
upcie_ipc_conform_closes(struct upcie_ipc_conform *cf, int sock, const struct upcie_ipc_hdr *cmd,
			 uint32_t err)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_hdr *reply = (void *)buf;
	int n = upcie_ipc_conform_recv(cf, sock, buf, sizeof(buf));

	if (n > 0) {
		if (cmd && upcie_ipc_conform_failed_with(cf, cmd, reply, n, &err, 1)) {
			return -1;
		}
		if (!cmd &&
		    (((size_t)n < sizeof(*reply)) || !(reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) ||
		     (reply->error != err))) {
			return upcie_ipc_conform_fail(cf, "a reply of %d bytes other than %s", n,
						      upcie_ipc_conform_errname(err));
		}
		n = upcie_ipc_conform_recv(cf, sock, buf, sizeof(buf));
	} else if (cmd && (n == 0)) {
		return upcie_ipc_conform_fail(cf, "the server closed the connection unanswered");
	}
	if (n == -ETIMEDOUT) {
		return upcie_ipc_conform_fail(cf, "the connection stayed open");
	}
	if (n != 0) {
		return upcie_ipc_conform_fail(cf, "a second message, %d, before the close", n);
	}

	return 0;
}

/**
 * Check that the server closes the connection without a reply, as to a posted command it may not
 * take
 */
static inline int
upcie_ipc_conform_closes_unanswered(struct upcie_ipc_conform *cf, int sock)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX + UPCIE_IPC_ERROR_TEXT_NBYTES];
	int n = upcie_ipc_conform_recv(cf, sock, buf, sizeof(buf));

	if (n == -ETIMEDOUT) {
		return upcie_ipc_conform_fail(cf, "the connection stayed open");
	}
	if (n != 0) {
		return upcie_ipc_conform_fail(cf, "a posted command was answered, with %d bytes",
					      n);
	}

	return 0;
}

/**
 * Send cmd and receive its reply into buf
 */
static inline int
upcie_ipc_conform_request(struct upcie_ipc_conform *cf, int sock, const struct upcie_ipc_hdr *cmd,
			  void *buf, size_t nbytes)
{
	int err = upcie_ipc_conform_send(sock, cmd, cmd->nbytes);

	if (err) {
		return err;
	}

	return upcie_ipc_conform_recv(cf, sock, buf, nbytes);
}

static inline void
upcie_ipc_conform_version_cmd(struct upcie_ipc_version *v, uint32_t flags)
{
	upcie_ipc_conform_cmd(&v->hdr, UPCIE_IPC_OP_VERSION, 1, sizeof(*v));
	v->major = UPCIE_IPC_VERSION_MAJOR;
	v->minor = UPCIE_IPC_VERSION_MINOR;
	v->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX;
	v->fds_max = UPCIE_IPC_FDS_MAX;
	v->flags = flags;
}

/**
 * Connect and settle the version, checking the reply as section 6 says
 *
 * @param reply_flags Set to the flags of the reply
 *
 * @return The connected socket, or -1 with cf->why set
 */
static inline int
upcie_ipc_conform_settle(struct upcie_ipc_conform *cf, uint32_t flags, uint32_t *reply_flags)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE];
	struct upcie_ipc_version *reply = (void *)buf;
	struct upcie_ipc_version cmd;
	int sock, n;

	sock = upcie_ipc_conform_connect(cf);
	if (sock < 0) {
		return upcie_ipc_conform_fail(cf, "connect(%s); err(%d)", cf->path, sock);
	}
	upcie_ipc_conform_version_cmd(&cmd, flags);
	n = upcie_ipc_conform_request(cf, sock, &cmd.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_reply_of(cf, &cmd.hdr, &reply->hdr, n)) {
		goto fail;
	}
	if (reply->hdr.flags & UPCIE_IPC_HDR_FLAG_ERROR) {
		upcie_ipc_conform_fail(cf, "VERSION failed; error(%u)", reply->hdr.error);
		goto fail;
	}
	if (reply->hdr.nbytes != sizeof(*reply)) {
		upcie_ipc_conform_fail(cf, "a VERSION reply of %u bytes", reply->hdr.nbytes);
		goto fail;
	}
	if ((reply->major != cmd.major) || (reply->minor > cmd.minor) ||
	    (!cmd.major && (reply->minor != cmd.minor))) {
		upcie_ipc_conform_fail(cf, "VERSION %u.%u answered %u.%u", cmd.major, cmd.minor,
				       reply->major, reply->minor);
		goto fail;
	}
	if ((reply->msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_BASE) ||
	    (reply->fds_max < UPCIE_IPC_FDS_BASE)) {
		upcie_ipc_conform_fail(cf, "VERSION limits %u bytes and %u fds, below the base",
				       reply->msg_nbytes_max, reply->fds_max);
		goto fail;
	}
	if (!memchr(reply->domain_name, 0, sizeof(reply->domain_name))) {
		upcie_ipc_conform_fail(cf, "VERSION domain_name is not terminated");
		goto fail;
	}
	if ((flags & UPCIE_IPC_VERSION_FLAG_OBSERVER) &&
	    !(reply->flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) {
		upcie_ipc_conform_fail(cf, "VERSION asked flags(0x%x), the reply has flags(0x%x)",
				       flags, reply->flags);
		goto fail;
	}
	*reply_flags = reply->flags;

	return sock;

fail:
	close(sock);
	return -1;
}

/**
 * Settle the version as upcie_ipc_conform_settle() does, as an observer when flags asks for one
 * and else as a client
 *
 * A server MAY admit a peer that did not ask as an observer; a check that needs a client then
 * fails with the reason.
 */
static inline int
upcie_ipc_conform_open(struct upcie_ipc_conform *cf, uint32_t flags)
{
	uint32_t reply_flags;
	int sock = upcie_ipc_conform_settle(cf, flags, &reply_flags);

	if ((sock >= 0) && !(flags & UPCIE_IPC_VERSION_FLAG_OBSERVER) &&
	    (reply_flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) {
		close(sock);
		return upcie_ipc_conform_fail(
			cf,
			"the server admitted the peer as an observer; the check needs a client");
	}

	return sock;
}

static inline int
upcie_ipc_conform_version(struct upcie_ipc_conform *cf)
{
	uint32_t reply_flags;
	int sock = upcie_ipc_conform_settle(cf, 0, &reply_flags);

	if (sock < 0) {
		return -1;
	}
	close(sock);

	return 0;
}

static inline int
upcie_ipc_conform_version_as_observer(struct upcie_ipc_conform *cf)
{
	int sock = upcie_ipc_conform_open(cf, UPCIE_IPC_VERSION_FLAG_OBSERVER);

	if (sock < 0) {
		return -1;
	}
	close(sock);

	return 0;
}

/**
 * A VERSION the server cannot settle: EPROTONOSUPPORT for another major version, EINVAL for a
 * short command or limits below the base, each with the server's version and limits in the reply;
 * then the close
 */
static inline int
upcie_ipc_conform_version_refused(struct upcie_ipc_conform *cf, int how)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_version *reply = (void *)buf;
	struct upcie_ipc_version cmd;
	uint32_t want = EINVAL;
	int sock, n, ret = -1;

	sock = upcie_ipc_conform_connect(cf);
	if (sock < 0) {
		return upcie_ipc_conform_fail(cf, "connect(%s); err(%d)", cf->path, sock);
	}
	upcie_ipc_conform_version_cmd(&cmd, 0);
	switch (how) {
	case 0:
		cmd.major = UPCIE_IPC_VERSION_MAJOR + 1;
		want = EPROTONOSUPPORT;
		break;
	case 1:
		cmd.hdr.nbytes = sizeof(cmd.hdr) + 4;
		break;
	default:
		cmd.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE - 1;
		break;
	}
	n = upcie_ipc_conform_request(cf, sock, &cmd.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &cmd.hdr, &reply->hdr, n, &want, 1)) {
		goto out;
	}
	if (((size_t)n < sizeof(*reply)) || (reply->major != UPCIE_IPC_VERSION_MAJOR) ||
	    (reply->msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_BASE) ||
	    (reply->fds_max < UPCIE_IPC_FDS_BASE)) {
		upcie_ipc_conform_fail(cf,
				       "a failed VERSION without the server's version and limits");
		goto out;
	}
	ret = upcie_ipc_conform_closes(cf, sock, NULL, 0);
out:
	close(sock);
	return ret;
}

static inline int
upcie_ipc_conform_version_unsupported_major(struct upcie_ipc_conform *cf)
{
	return upcie_ipc_conform_version_refused(cf, 0);
}

static inline int
upcie_ipc_conform_version_short(struct upcie_ipc_conform *cf)
{
	return upcie_ipc_conform_version_refused(cf, 1);
}

static inline int
upcie_ipc_conform_version_low_limits(struct upcie_ipc_conform *cf)
{
	return upcie_ipc_conform_version_refused(cf, 2);
}

/**
 * Send nbytes of cmd on sock and expect the close as upcie_ipc_conform_ends() describes
 *
 * A server that closes the connection before it reads cmd makes send() fail with EPIPE or
 * ECONNRESET; what the server sent before it closed then decides the check.
 */
static inline int
upcie_ipc_conform_ends_on(struct upcie_ipc_conform *cf, int sock, struct upcie_ipc_hdr *cmd,
			  size_t nbytes, int answered)
{
	int err = upcie_ipc_conform_send(sock, cmd, nbytes);

	if (err && (err != -EPIPE) && (err != -ECONNRESET)) {
		return upcie_ipc_conform_fail(cf, "send(); err(%d)", err);
	}
	if (answered < 0) {
		return upcie_ipc_conform_closes_unanswered(cf, sock);
	}

	return upcie_ipc_conform_closes(cf, sock, answered ? cmd : NULL, EPROTO);
}

/**
 * Send nbytes of cmd on a connection in the given state, -1 for Admitted, else VERSION flags, and
 * expect the close: after an EPROTO reply when answered is 1, after none or an EPROTO reply when
 * it is 0, and after none when it is -1; these hold for a client and an observer alike
 */
static inline int
upcie_ipc_conform_ends(struct upcie_ipc_conform *cf, int version_flags, struct upcie_ipc_hdr *cmd,
		       size_t nbytes, int answered)
{
	uint32_t reply_flags;
	int sock, ret;

	sock = (version_flags < 0)
		       ? upcie_ipc_conform_connect(cf)
		       : upcie_ipc_conform_settle(cf, (uint32_t)version_flags, &reply_flags);
	if (sock < 0) {
		return (version_flags < 0) ? upcie_ipc_conform_fail(cf, "connect(); err(%d)", sock)
					   : -1;
	}
	ret = upcie_ipc_conform_ends_on(cf, sock, cmd, nbytes, answered);
	close(sock);

	return ret;
}

static inline int
upcie_ipc_conform_command_before_version(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(cmd));

	return upcie_ipc_conform_ends(cf, -1, &cmd, sizeof(cmd), 1);
}

static inline int
upcie_ipc_conform_second_version(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_version cmd;

	upcie_ipc_conform_version_cmd(&cmd, 0);
	cmd.hdr.msg_id = 2;

	return upcie_ipc_conform_ends(cf, 0, &cmd.hdr, sizeof(cmd), 1);
}

static inline int
upcie_ipc_conform_reply_from_client(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(cmd));
	cmd.flags = UPCIE_IPC_HDR_TYPE_REPLY;

	return upcie_ipc_conform_ends(cf, 0, &cmd, sizeof(cmd), 1);
}

static inline int
upcie_ipc_conform_undefined_type(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(cmd));
	cmd.flags = UPCIE_IPC_HDR_TYPE_REPLY + 1;

	return upcie_ipc_conform_ends(cf, 0, &cmd, sizeof(cmd), 1);
}

static inline int
upcie_ipc_conform_command_with_error(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(cmd));
	cmd.flags |= UPCIE_IPC_HDR_FLAG_ERROR;
	cmd.error = EIO;

	return upcie_ipc_conform_ends(cf, 0, &cmd, sizeof(cmd), 1);
}

/**
 * A packet whose length is not its nbytes, and one shorter than the header, end the connection;
 * a reply before the close is allowed, as section 4 answers a malformed message with EPROTO
 */
static inline int
upcie_ipc_conform_malformed_frames(struct upcie_ipc_conform *cf)
{
	uint8_t buf[2 * sizeof(struct upcie_ipc_hdr)];
	struct upcie_ipc_hdr *cmd = (void *)buf;

	char why[sizeof(cf->why)];

	upcie_ipc_conform_cmd(cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(buf));
	cmd->nbytes = sizeof(*cmd);
	if (upcie_ipc_conform_ends(cf, 0, cmd, sizeof(buf), 0)) {
		memcpy(why, cf->why, sizeof(why));
		return upcie_ipc_conform_fail(cf, "a packet longer than its nbytes: %s", why);
	}
	upcie_ipc_conform_cmd(cmd, UPCIE_IPC_OP_STATUS, 7, sizeof(*cmd));
	if (upcie_ipc_conform_ends(cf, 0, cmd, 8, 0)) {
		memcpy(why, cf->why, sizeof(why));
		return upcie_ipc_conform_fail(cf, "a packet shorter than the header: %s", why);
	}

	return 0;
}

/**
 * An operation the server does not know fails with ENOSYS, the connection stays, and replies
 * come in the order of the commands
 */
static inline int
upcie_ipc_conform_unknown_operation(struct upcie_ipc_conform *cf)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_hdr cmds[3], *reply = (void *)buf;
	const uint32_t want = ENOSYS;
	int sock, err, ret = -1;

	sock = upcie_ipc_conform_open(cf, 0);
	if (sock < 0) {
		return -1;
	}
	for (int i = 0; i < 3; ++i) {
		upcie_ipc_conform_cmd(&cmds[i], UPCIE_IPC_CONFORM_OP_UNKNOWN, (uint16_t)(100 + i),
				      sizeof(cmds[i]));
		err = upcie_ipc_conform_send(sock, &cmds[i], sizeof(cmds[i]));
		if (err) {
			upcie_ipc_conform_fail(cf, "send(); err(%d)", err);
			goto out;
		}
	}
	for (int i = 0; i < 3; ++i) {
		int n = upcie_ipc_conform_recv(cf, sock, buf, sizeof(buf));

		if (upcie_ipc_conform_failed_with(cf, &cmds[i], reply, n, &want, 1)) {
			goto out;
		}
	}
	ret = 0;
out:
	close(sock);
	return ret;
}

/**
 * Commands about a device with no device at dev_index fail with ENODEV, and the connection stays
 */
static inline int
upcie_ipc_conform_no_such_device(struct upcie_ipc_conform *cf)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_device_info cmd;
	struct upcie_ipc_hdr *reply = (void *)buf;
	const uint32_t want = ENODEV;
	int sock, n, ret = -1;

	sock = upcie_ipc_conform_open(cf, 0);
	if (sock < 0) {
		return -1;
	}
	for (int i = 0; i < 2; ++i) {
		upcie_ipc_conform_cmd(&cmd.hdr, UPCIE_IPC_OP_DEVICE_GET_INFO, (uint16_t)(10 + i),
				      sizeof(cmd));
		cmd.hdr.dev_index = UINT32_MAX - (uint32_t)i;
		cmd.info.argsz = sizeof(cmd.info);
		n = upcie_ipc_conform_request(cf, sock, &cmd.hdr, buf, sizeof(buf));
		if (upcie_ipc_conform_failed_with(cf, &cmd.hdr, reply, n, &want, 1)) {
			goto out;
		}
	}
	ret = 0;
out:
	close(sock);
	return ret;
}

/**
 * Before ATTACH, HEAP_ALLOC fails with EPERM, and every operation section 5 lists for a device the
 * client is not attached to with EPERM, or ENODEV from a server without device 0
 *
 * DEVICE_RESET is not sent: an unattached client may reset a device marked
 * UPCIE_IPC_DEV_FLAG_FAILED, and the checks change no device.
 */
static inline int
upcie_ipc_conform_unattached(struct upcie_ipc_conform *cf)
{
	static const uint16_t ops[] = {
		UPCIE_IPC_OP_DMA_MAP,
		UPCIE_IPC_OP_MAP_REPORT,
		UPCIE_IPC_OP_CHANNEL_CREATE,
	};
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	const uint32_t perm = EPERM, perm_or_nodev[] = {EPERM, ENODEV};
	struct upcie_ipc_hdr *reply = (void *)buf;
	struct upcie_ipc_heap_alloc alloc;
	struct upcie_ipc_region_export ex;
	struct upcie_ipc_region_info ri;
	union {
		uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE];
		struct upcie_ipc_hdr hdr;
		struct upcie_ipc_dma_map map;
		struct upcie_ipc_map_report report;
		struct upcie_ipc_channel_info channel;
	} other;
	struct upcie_ipc_hdr detach;
	int sock, n, ret = -1;

	sock = upcie_ipc_conform_open(cf, 0);
	if (sock < 0) {
		return -1;
	}
	upcie_ipc_conform_cmd(&alloc.hdr, UPCIE_IPC_OP_HEAP_ALLOC, 20, sizeof(alloc));
	alloc.nbytes = 4096;
	n = upcie_ipc_conform_request(cf, sock, &alloc.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &alloc.hdr, reply, n, &perm, 1)) {
		goto out;
	}
	upcie_ipc_conform_cmd(&ri.hdr, UPCIE_IPC_OP_DEVICE_GET_REGION_INFO, 21, sizeof(ri));
	ri.info.argsz = sizeof(ri.info);
	n = upcie_ipc_conform_request(cf, sock, &ri.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &ri.hdr, reply, n, perm_or_nodev, 2)) {
		goto out;
	}
	upcie_ipc_conform_cmd(&ex.hdr, UPCIE_IPC_OP_DEVICE_REGION_EXPORT, 22, sizeof(ex));
	ex.nbytes = 4096;
	n = upcie_ipc_conform_request(cf, sock, &ex.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &ex.hdr, reply, n, perm_or_nodev, 2)) {
		goto out;
	}
	upcie_ipc_conform_cmd(&detach, UPCIE_IPC_OP_DETACH, 23, sizeof(detach));
	n = upcie_ipc_conform_request(cf, sock, &detach, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &detach, reply, n, perm_or_nodev, 2)) {
		goto out;
	}
	for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); ++i) {
		upcie_ipc_conform_cmd(&other.hdr, ops[i], (uint16_t)(24 + i),
				      upcie_ipc_op_cmd_nbytes(ops[i]));
		if (ops[i] == UPCIE_IPC_OP_DMA_MAP) {
			other.map.argsz = sizeof(other.map) - sizeof(other.map.hdr);
			other.map.size = 4096;
		}
		n = upcie_ipc_conform_request(cf, sock, &other.hdr, buf, sizeof(buf));
		if (upcie_ipc_conform_failed_with(cf, &other.hdr, reply, n, perm_or_nodev, 2)) {
			goto out;
		}
	}
	ret = 0;
out:
	close(sock);
	return ret;
}

/**
 * A command shorter than its operation's structure fails with EINVAL, and the connection stays:
 * DEVICE_GET_INFO of no device then fails with ENODEV
 */
static inline int
upcie_ipc_conform_short_command(struct upcie_ipc_conform *cf)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
	struct upcie_ipc_hdr *reply = (void *)buf, unmap;
	struct upcie_ipc_device_info info;
	const uint32_t want = EINVAL, nodev = ENODEV;
	int sock, n, ret = -1;

	sock = upcie_ipc_conform_open(cf, 0);
	if (sock < 0) {
		return -1;
	}
	upcie_ipc_conform_cmd(&unmap, UPCIE_IPC_OP_DMA_UNMAP, 50, sizeof(unmap));
	n = upcie_ipc_conform_request(cf, sock, &unmap, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &unmap, reply, n, &want, 1)) {
		goto out;
	}
	upcie_ipc_conform_cmd(&info.hdr, UPCIE_IPC_OP_DEVICE_GET_INFO, 51, sizeof(info));
	info.hdr.dev_index = UINT32_MAX;
	info.info.argsz = sizeof(info.info);
	n = upcie_ipc_conform_request(cf, sock, &info.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &info.hdr, reply, n, &nodev, 1)) {
		goto out;
	}
	ret = 0;
out:
	close(sock);
	return ret;
}

/**
 * An observer gets STATUS, or EPERM from a server that would mediate it, EPERM for ATTACH with the
 * connection kept, and the end of the connection when it posts
 */
static inline int
upcie_ipc_conform_observer(struct upcie_ipc_conform *cf)
{
	uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX + UPCIE_IPC_ERROR_TEXT_NBYTES];
	const uint32_t perm = EPERM;
	struct upcie_ipc_hdr *reply = (void *)buf, status, posted;
	struct upcie_ipc_attach attach;
	int sock, n, err, ret = -1;

	sock = upcie_ipc_conform_open(cf, UPCIE_IPC_VERSION_FLAG_OBSERVER);
	if (sock < 0) {
		return -1;
	}
	upcie_ipc_conform_cmd(&status, UPCIE_IPC_OP_STATUS, 30, sizeof(status));
	n = upcie_ipc_conform_request(cf, sock, &status, buf, sizeof(buf));
	if (upcie_ipc_conform_reply_of(cf, &status, reply, n)) {
		goto out;
	}
	if ((reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) && (reply->error != EPERM)) {
		upcie_ipc_conform_fail(cf, "STATUS of an observer failed; error(%u)",
				       reply->error);
		goto out;
	}
	if (!(reply->flags & UPCIE_IPC_HDR_FLAG_ERROR) &&
	    upcie_ipc_status_check((const void *)(reply + 1), (size_t)n - sizeof(*reply))) {
		upcie_ipc_conform_fail(cf, "STATUS of %d bytes is not a status", n);
		goto out;
	}
	upcie_ipc_conform_cmd(&attach.hdr, UPCIE_IPC_OP_ATTACH, 31, sizeof(attach));
	n = upcie_ipc_conform_request(cf, sock, &attach.hdr, buf, sizeof(buf));
	if (upcie_ipc_conform_failed_with(cf, &attach.hdr, reply, n, &perm, 1)) {
		goto out;
	}
	upcie_ipc_conform_cmd(&posted, UPCIE_IPC_OP_DOMAIN, 32, sizeof(posted));
	posted.flags |= UPCIE_IPC_HDR_FLAG_NO_REPLY;
	err = upcie_ipc_conform_send(sock, &posted, sizeof(posted));
	if (err) {
		upcie_ipc_conform_fail(cf, "send(); err(%d)", err);
		goto out;
	}
	if (upcie_ipc_conform_closes_unanswered(cf, sock)) {
		goto out;
	}
	ret = 0;
out:
	close(sock);
	return ret;
}

/**
 * A client that posts an operation other than DOMAIN loses its connection, unanswered
 */
static inline int
upcie_ipc_conform_posted_other_operation(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_STATUS, 40, sizeof(cmd));
	cmd.flags |= UPCIE_IPC_HDR_FLAG_NO_REPLY;

	return upcie_ipc_conform_ends(cf, 0, &cmd, sizeof(cmd), -1);
}

/**
 * A client that posts before VERSION loses its connection, unanswered
 */
static inline int
upcie_ipc_conform_posted_before_version(struct upcie_ipc_conform *cf)
{
	struct upcie_ipc_hdr cmd;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_DOMAIN, 41, sizeof(cmd));
	cmd.flags |= UPCIE_IPC_HDR_FLAG_NO_REPLY;

	return upcie_ipc_conform_ends(cf, -1, &cmd, sizeof(cmd), -1);
}

struct upcie_ipc_conform_check {
	const char *name;
	int (*fn)(struct upcie_ipc_conform *cf);
};

/**
 * A delegated ATTACH of device 0 that passes the heap passes a memfd of at least heap_nbytes,
 * sealed with F_SEAL_SHRINK, F_SEAL_GROW and F_SEAL_SEAL, as section 6 says; a server with no
 * device 0, or one that refuses the attachment, passes nothing to check
 */
static inline int
upcie_ipc_conform_heap_sealed(struct upcie_ipc_conform *cf)
{
	const int want = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	union {
		uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE + UPCIE_IPC_ERROR_TEXT_NBYTES];
		struct upcie_ipc_hdr hdr;
		struct upcie_ipc_attach attach;
	} reply;
	int fds[UPCIE_IPC_RECV_FDS_MAX], nfds = 0, sock, n, seals, ret = -1;
	struct upcie_ipc_attach cmd;
	struct stat st;

	sock = upcie_ipc_conform_open(cf, 0);
	if (sock < 0) {
		return -1;
	}
	upcie_ipc_conform_cmd(&cmd.hdr, UPCIE_IPC_OP_ATTACH, 40, sizeof(cmd));
	n = upcie_ipc_conform_send(sock, &cmd, sizeof(cmd));
	if (!n) {
		n = upcie_ipc_conform_recv_fds(cf, sock, &reply, sizeof(reply), fds, &nfds);
	}
	if (upcie_ipc_conform_reply_of(cf, &cmd.hdr, &reply.hdr, n)) {
		goto out;
	}
	if (reply.hdr.flags & UPCIE_IPC_HDR_FLAG_ERROR) {
		ret = 0;
		goto out;
	}
	if ((size_t)n < sizeof(reply.attach)) {
		upcie_ipc_conform_fail(cf, "a reply to UPCIE_IPC_OP_ATTACH of %d bytes", n);
		goto out;
	}
	if (!reply.attach.heap_nbytes) {
		ret = 0;
		goto out;
	}
	if (nfds < 1) {
		upcie_ipc_conform_fail(cf,
				       "a heap of %" PRIu64 " bytes passed with %d descriptors",
				       reply.attach.heap_nbytes, nfds);
		goto out;
	}
	if (fstat(fds[0], &st)) {
		upcie_ipc_conform_fail(cf, "fstat() of the heap memfd; errno(%d)", errno);
		goto out;
	}
	if ((uint64_t)st.st_size < reply.attach.heap_nbytes) {
		upcie_ipc_conform_fail(cf, "a heap memfd of %lld bytes for heap_nbytes %" PRIu64,
				       (long long)st.st_size, reply.attach.heap_nbytes);
		goto out;
	}
	seals = fcntl(fds[0], F_GET_SEALS);
	if ((seals < 0) || ((seals & want) != want)) {
		upcie_ipc_conform_fail(cf, "a heap memfd with seals(0x%x), not 0x%x", seals, want);
		goto out;
	}
	ret = 0;
out:
	for (int i = 0; i < nfds; ++i) {
		close(fds[i]);
	}
	close(sock);
	return ret;
}

/**
 * The checks, in the order upcie_ipc_conform_run() runs them
 *
 * @param n Set to the number of checks
 */
static inline const struct upcie_ipc_conform_check *
upcie_ipc_conform_checks(size_t *n)
{
	static const struct upcie_ipc_conform_check checks[] = {
		{"version", upcie_ipc_conform_version},
		{"version_as_observer", upcie_ipc_conform_version_as_observer},
		{"version_unsupported_major", upcie_ipc_conform_version_unsupported_major},
		{"version_short", upcie_ipc_conform_version_short},
		{"version_low_limits", upcie_ipc_conform_version_low_limits},
		{"command_before_version", upcie_ipc_conform_command_before_version},
		{"second_version", upcie_ipc_conform_second_version},
		{"reply_from_client", upcie_ipc_conform_reply_from_client},
		{"undefined_type", upcie_ipc_conform_undefined_type},
		{"command_with_error", upcie_ipc_conform_command_with_error},
		{"malformed_frames", upcie_ipc_conform_malformed_frames},
		{"unknown_operation", upcie_ipc_conform_unknown_operation},
		{"short_command", upcie_ipc_conform_short_command},
		{"no_such_device", upcie_ipc_conform_no_such_device},
		{"unattached", upcie_ipc_conform_unattached},
		{"observer", upcie_ipc_conform_observer},
		{"heap_sealed", upcie_ipc_conform_heap_sealed},
		{"posted_other_operation", upcie_ipc_conform_posted_other_operation},
		{"posted_before_version", upcie_ipc_conform_posted_before_version},
	};

	*n = sizeof(checks) / sizeof(*checks);

	return checks;
}

/**
 * Run the checks named in names against the server listening at path, in the order
 * upcie_ipc_conform_checks() gives, each once however often it is named
 *
 * @param names The checks to run, or NULL for every check
 * @param nnames The number of names
 *
 * @return The number of checks that failed, -EINVAL when a name is not a check, or a negative
 *         errno when no connection could be made; on an error no check ran
 */
static inline int
upcie_ipc_conform_run_only(const char *path, int timeout_ms, const char *const *names,
			   size_t nnames, upcie_ipc_conform_report_fn report, void *arg)
{
	struct upcie_ipc_conform cf = {
		.path = path,
		.timeout_ms = timeout_ms ? timeout_ms : UPCIE_IPC_CONFORM_TIMEOUT_MS,
	};
	const struct upcie_ipc_conform_check *checks;
	int failed = 0, sock;
	size_t nchecks;

	checks = upcie_ipc_conform_checks(&nchecks);
	for (size_t j = 0; names && (j < nnames); ++j) {
		size_t i = 0;

		while ((i < nchecks) && strcmp(checks[i].name, names[j])) {
			++i;
		}
		if (i == nchecks) {
			return -EINVAL;
		}
	}

	sock = upcie_ipc_conform_connect(&cf);
	if (sock < 0) {
		return sock;
	}
	close(sock);

	for (size_t i = 0; i < nchecks; ++i) {
		size_t j = 0;
		int err;

		while (names && (j < nnames) && strcmp(checks[i].name, names[j])) {
			++j;
		}
		if (names && (j == nnames)) {
			continue;
		}
		cf.why[0] = 0;
		err = checks[i].fn(&cf);
		failed += err ? 1 : 0;
		report(arg, checks[i].name, err ? -1 : 0, cf.why);
	}

	return failed;
}

/**
 * Run every check against the server listening at path
 *
 * @param timeout_ms How long a check waits for a reply or a close; 0 for
 *                   UPCIE_IPC_CONFORM_TIMEOUT_MS
 * @param report Called once per check
 *
 * @return The number of checks that failed, or a negative errno when no connection could be
 *         made, before any check ran
 */
static inline int
upcie_ipc_conform_run(const char *path, int timeout_ms, upcie_ipc_conform_report_fn report,
		      void *arg)
{
	return upcie_ipc_conform_run_only(path, timeout_ms, NULL, 0, report, arg);
}

#endif /* __UPCIE_IPC_CONFORM_H */
