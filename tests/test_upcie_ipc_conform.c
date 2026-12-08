// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Run the checks of upcie_ipc_conform.h against two servers
 * =========================================================
 *
 * The server base of upcie_server.h, forked with no device and no domain, passes every check. A
 * server that answers VERSION as the base does, and every other command with EOPNOTSUPP while
 * keeping the connection, fails every check but "version".
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <signal.h>
#include <sys/wait.h>

#define TIMEOUT_MS 500

static char g_path[108];
static volatile sig_atomic_t g_quit;
static int g_observers;
static int g_mediated;
static int g_device; ///< 0: no device; 1: device 0, healthy; 2: device 0, failed
static int g_heap;   ///< 0: no heap; 1: a heap; 2: a heap shorter than the server says
static int g_wrong_errno = EOPNOTSUPP;
static uint16_t g_wrong_op;
/**
 * serve_wrong() answers ATTACH with a heap: 1 a memfd without seals; 2 a reply of a header alone;
 * 3 a memfd with F_SEAL_SHRINK and F_SEAL_GROW alone; 4 a file that is no memfd; 5 no descriptor
 */
static int g_wrong_heap;
static int g_wrong_notice; ///< serve_wrong() sends a notice with a memfd before each reply
static int g_noisy;

/**
 * Send a UPCIE_IPC_OP_DEVICE_EVENT notice on the connection of sock, when it has settled the
 * version
 */
static void
notify(struct upcie_server *srv, int sock)
{
	for (int c = 0; c < UPCIE_SERVER_CONNS_MAX; ++c) {
		struct upcie_server_conn *conn = &srv->conns[c];
		struct upcie_ipc_device_event msg = {
			.hdr = {.op = UPCIE_IPC_OP_DEVICE_EVENT, .nbytes = sizeof(msg)},
			.event = UPCIE_IPC_DEVICE_EVENT_ADDED,
		};

		if ((conn->sock == sock) && conn->version_done && !conn->closing) {
			upcie_server_notice(srv, conn, &msg.hdr, 0);
		}
	}
}

static enum upcie_server_admit
admit_observer(void *arg, const struct ucred *cred)
{
	(void)arg;
	(void)cred;

	return UPCIE_SERVER_ADMIT_OBSERVER;
}

static enum upcie_server_admit
admit_mediated(void *arg, const struct ucred *cred)
{
	(void)arg;
	(void)cred;

	return UPCIE_SERVER_ADMIT_MEDIATED;
}

static int
reset_exits(void *arg, uint32_t dev_index)
{
	(void)arg;
	(void)dev_index;

	_exit(5);
}

static void
on_term(int sig)
{
	(void)sig;
	g_quit = 1;
}

static void
serve_base(void)
{
	static struct upcie_server srv;
	static struct upcie_device dev;
	struct sigaction sa = {.sa_handler = on_term};

	sigaction(SIGTERM, &sa, NULL);
	if (upcie_server_init(&srv)) {
		_exit(2);
	}
	if (g_observers) {
		srv.admit = admit_observer;
	}
	if (g_mediated) {
		srv.admit = admit_mediated;
		srv.pin_max_nbytes = 1 << 20;
	}
	if (g_device) {
		dev.backend = UPCIE_IPC_BACKEND_UIO;
		snprintf(dev.func.bdf, sizeof(dev.func.bdf), "0000:00:00.0");
		srv.domain.reset = reset_exits;
		if (upcie_server_dev_add(&srv, &dev)) {
			_exit(2);
		}
		if ((g_device == 2) && upcie_server_dev_fail(&srv, 0)) {
			_exit(2);
		}
	}
	if (g_heap) {
		static struct dmamem_heap heap;
		static struct dmamem dmem;
		int fd = memfd_create("upcie-test-heap", MFD_CLOEXEC | MFD_ALLOW_SEALING);

		if ((fd < 0) || ftruncate(fd, 4096) || dmamem_from_memfd_fd(&dmem, fd, 4096)) {
			_exit(2);
		}
		dmem.size = (g_heap == 2) ? 8192 : 4096;
		heap.dmem = &dmem;
		srv.heap = &heap;
		srv.aspace_flags[0] = UPCIE_SERVER_ASPACE_HEAP;
	}
	if (upcie_server_listen(&srv, g_path)) {
		_exit(2);
	}
	while (!g_quit) {
		struct pollfd pfds[UPCIE_SERVER_POLLFDS_MAX];
		int n = upcie_server_pollfds(&srv, pfds, UPCIE_SERVER_POLLFDS_MAX);

		if (poll(pfds, n, -1) < 0) {
			_exit(errno == EINTR ? 0 : 3);
		}
		for (int i = 0; i < n; ++i) {
			if (g_noisy && (pfds[i].revents & POLLIN)) {
				notify(&srv, pfds[i].fd);
			}
			if (pfds[i].revents &&
			    upcie_server_step(&srv, pfds[i].fd, pfds[i].revents)) {
				_exit(4);
			}
		}
	}
	upcie_server_term(&srv);
	_exit(0);
}

/**
 * One connection at a time: VERSION as the base answers it, then g_wrong_errno for every packet,
 * and EOPNOTSUPP for g_wrong_op
 */
/**
 * The heap descriptor of g_wrong_heap, of 4096 bytes
 */
static int
wrong_heap_fd(void)
{
	const char *const dirs[] = {".", "/var/tmp"};
	int fd = -1;

	if (g_wrong_heap == 4) {
		for (size_t i = 0; (i < 2) && (fd < 0); ++i) {
			fd = open(dirs[i], O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
			if ((fd >= 0) && (fcntl(fd, F_GET_SEALS) >= 0)) {
				close(fd);
				fd = -1;
			}
		}
	} else {
		fd = memfd_create("upcie-test-heap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	}
	if ((fd < 0) || ftruncate(fd, 4096) ||
	    ((g_wrong_heap == 3) && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW))) {
		return -1;
	}

	return fd;
}

static void
serve_wrong(void)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int lsock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_path);
	unlink(g_path);
	if ((lsock < 0) || bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) ||
	    listen(lsock, 16)) {
		_exit(2);
	}
	for (;;) {
		int sock = accept4(lsock, NULL, NULL, SOCK_CLOEXEC);
		uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
		struct upcie_ipc_hdr *cmd = (void *)buf;
		ssize_t n;

		if (sock < 0) {
			_exit(3);
		}
		while ((n = recv(sock, buf, sizeof(buf), 0)) > 0) {
			struct upcie_ipc_version reply;
			uint32_t agreed_nbytes, agreed_fds;

			if ((size_t)n < sizeof(*cmd)) {
				memset(buf, 0, sizeof(*cmd));
			}
			if ((cmd->op == UPCIE_IPC_OP_VERSION) &&
			    !upcie_server_version_reply((void *)cmd, UPCIE_IPC_MSG_NBYTES_MAX,
							UPCIE_IPC_FDS_MAX, 0, "wrong 1", 0, &reply,
							&agreed_nbytes, &agreed_fds)) {
				send(sock, &reply, sizeof(reply), MSG_NOSIGNAL);
				continue;
			}
			if (g_wrong_notice && (cmd->op != UPCIE_IPC_OP_VERSION)) {
				struct upcie_ipc_device_event msg = {
					.hdr = {.op = UPCIE_IPC_OP_DEVICE_EVENT,
						.nbytes = sizeof(msg),
						.flags = UPCIE_IPC_HDR_FLAG_NO_REPLY,
						.nfds = 1},
					.event = UPCIE_IPC_DEVICE_EVENT_ADDED,
				};
				int fd = memfd_create("upcie-test-notice", MFD_CLOEXEC);

				if ((fd < 0) || upcie_ipc_send(sock, &msg.hdr, &fd, 0)) {
					_exit(5);
				}
				close(fd);
			}
			if (g_wrong_heap && (cmd->op == UPCIE_IPC_OP_ATTACH)) {
				struct upcie_ipc_attach attach = {.hdr = *cmd};
				int fd = wrong_heap_fd();

				attach.hdr.flags = UPCIE_IPC_HDR_TYPE_REPLY;
				attach.hdr.nbytes =
					(g_wrong_heap == 2) ? sizeof(attach.hdr) : sizeof(attach);
				attach.hdr.nfds =
					(g_wrong_heap == 2) || (g_wrong_heap == 5) ? 0 : 1;
				attach.heap_nbytes = 4096;
				if ((fd < 0) || upcie_ipc_send(sock, &attach.hdr, &fd, 0)) {
					_exit(5);
				}
				close(fd);
				continue;
			}
			upcie_server_reply_error(&reply.hdr, cmd,
						 (cmd->op == g_wrong_op) ? EOPNOTSUPP
									 : g_wrong_errno);
			send(sock, &reply.hdr, sizeof(reply.hdr), MSG_NOSIGNAL);
		}
		close(sock);
	}
}

static pid_t
start(void (*serve)(void))
{
	pid_t pid = fork();

	if (pid == 0) {
		serve();
	}
	for (int i = 0; (pid > 0) && (i < 200); ++i) {
		struct upcie_ipc_conform cf = {.path = g_path};
		int sock = upcie_ipc_conform_connect(&cf);

		if (sock >= 0) {
			close(sock);
			return pid;
		}
		usleep(10000);
	}

	return -1;
}

static void
stop(pid_t pid)
{
	int status;

	kill(pid, SIGTERM);
	waitpid(pid, &status, 0);
}

struct tally {
	int passed[32];
	const char *names[32];
	char whys[32][128];
	int n;
};

static void
record(void *arg, const char *name, int failed, const char *why)
{
	struct tally *t = arg;

	printf("#   %s %s%s%s\n", failed ? "FAIL" : "ok  ", name, failed ? ": " : "",
	       failed ? why : "");
	t->names[t->n] = name;
	t->passed[t->n] = !failed;
	snprintf(t->whys[t->n], sizeof(t->whys[t->n]), "%s", failed ? why : "");
	t->n += 1;
}

/**
 * Check that every check ran, and that the named checks failed and the others passed
 */
static int
outcomes(const struct tally *t, const char *const *failing, size_t nfailing)
{
	size_t nchecks;

	upcie_ipc_conform_checks(&nchecks);
	if ((size_t)t->n != nchecks) {
		printf("# FAILED: %d of %zu checks ran\n", t->n, nchecks);
		return -1;
	}
	for (int i = 0; i < t->n; ++i) {
		int want = 1;

		for (size_t j = 0; j < nfailing; ++j) {
			if (!strcmp(t->names[i], failing[j])) {
				want = 0;
			}
		}
		if (t->passed[i] != want) {
			printf("# FAILED: '%s' %s\n", t->names[i], want ? "failed" : "passed");
			return -1;
		}
	}

	return 0;
}

static int
test_the_server_base_conforms(void)
{
	struct tally t = {0};
	pid_t pid = start(serve_base);
	size_t nchecks;
	int failed;

	upcie_ipc_conform_checks(&nchecks);
	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	failed = upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);
	if (failed || ((size_t)t.n != nchecks)) {
		printf("# FAILED: %d of %d checks failed\n", failed, t.n);
		return -1;
	}

	return 0;
}

/**
 * Every check passes the server base when it mediates each peer and so answers STATUS with EPERM,
 * when it has a device, and when that device failed, which an unattached client may reset; the
 * checks reset no device, as reset_exits() would end the server
 */
static int
test_each_configuration_conforms(void)
{
	static const struct {
		int mediated, device;
	} cases[] = {{1, 0}, {0, 1}, {1, 1}, {0, 2}, {1, 2}};

	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		struct tally t = {0};
		pid_t pid;
		int failed;

		g_mediated = cases[i].mediated;
		g_device = cases[i].device;
		pid = start(serve_base);
		g_mediated = 0;
		g_device = 0;
		if (pid < 0) {
			printf("# FAILED: the server did not start\n");
			return -1;
		}
		upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
		stop(pid);
		failed = outcomes(&t, NULL, 0);
		if (failed) {
			printf("# FAILED: mediated(%d) device(%d)\n", cases[i].mediated,
			       cases[i].device);
			return -1;
		}
	}

	return 0;
}

/**
 * A heap passed at ATTACH passes heap_sealed, and one shorter than heap_nbytes fails it alone
 */
static int
test_the_heap_is_checked(void)
{
	static const char *const failing[] = {"heap_sealed"};

	for (int heap = 1; heap <= 2; ++heap) {
		struct tally t = {0};
		pid_t pid;

		g_device = 1;
		g_heap = heap;
		pid = start(serve_base);
		g_device = 0;
		g_heap = 0;
		if (pid < 0) {
			printf("# FAILED: the server did not start\n");
			return -1;
		}
		upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
		stop(pid);
		if (outcomes(&t, failing, (heap == 2) ? 1 : 0)) {
			printf("# FAILED: heap(%d)\n", heap);
			return -1;
		}
	}

	return 0;
}

static int
open_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	int n = 0;

	assert(dir);
	while (readdir(dir)) {
		++n;
	}
	closedir(dir);

	return n;
}

/**
 * The checks close every descriptor that came: a heap's, and those that came with notices
 */
static int
test_no_descriptor_is_left_open(void)
{
	for (int i = 0; i < 2; ++i) {
		struct tally t = {0};
		int before = open_fds(), after;
		pid_t pid;

		g_device = g_heap = (i == 0);
		g_wrong_notice = g_wrong_heap = (i == 1);
		pid = start(i ? serve_wrong : serve_base);
		g_device = g_heap = g_wrong_notice = g_wrong_heap = 0;
		if (pid < 0) {
			printf("# FAILED: the server did not start\n");
			return -1;
		}
		upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
		stop(pid);
		after = open_fds();
		if (after != before) {
			printf("# FAILED: %d descriptors open after %d checks, %d before\n", after,
			       t.n, before);
			return -1;
		}
	}

	return 0;
}

/**
 * A server MAY send a notice at any time: one before each command is read leaves every check
 * passing
 */
static int
test_notices_during_the_checks(void)
{
	struct tally t = {0};
	size_t nchecks;
	int failed;
	pid_t pid;

	upcie_ipc_conform_checks(&nchecks);
	g_noisy = 1;
	pid = start(serve_base);
	g_noisy = 0;
	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	failed = upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);
	if (failed || ((size_t)t.n != nchecks)) {
		printf("# FAILED: %d of %d checks failed\n", failed, t.n);
		return -1;
	}

	return 0;
}

/**
 * A server MAY admit a peer that did not ask as an observer: "version" passes, and the checks that
 * need a client fail
 */
static int
test_a_server_that_admits_observers(void)
{
	static const char *const need_client[] = {
		"unknown_operation", "short_command", "no_such_device",
		"unattached",        "heap_sealed",
	};
	struct tally t = {0};
	pid_t pid;

	g_observers = 1;
	pid = start(serve_base);
	g_observers = 0;
	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);

	return outcomes(&t, need_client, sizeof(need_client) / sizeof(*need_client));
}

static int
test_a_wrong_server_fails(void)
{
	const char *failing[32];
	struct tally t = {0};
	pid_t pid = start(serve_wrong);
	size_t nchecks, nfailing = 0;
	const struct upcie_ipc_conform_check *checks = upcie_ipc_conform_checks(&nchecks);

	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);
	for (size_t i = 0; (i < nchecks) && (nfailing < 32); ++i) {
		// A server may refuse an attachment, and then passes no heap to check
		if (strcmp(checks[i].name, "version") && strcmp(checks[i].name, "heap_sealed")) {
			failing[nfailing++] = checks[i].name;
		}
	}

	if (outcomes(&t, failing, nfailing)) {
		return -1;
	}

	// Each wrong heap fails "heap_sealed"
	for (g_wrong_heap = 1; g_wrong_heap <= 5; ++g_wrong_heap) {
		static const char *const name[] = {"heap_sealed"};
		static const char *const why[] = {"",      "seals", "of 32 bytes",
						  "seals", "seals", "0 descriptors"};
		int heap = g_wrong_heap, fd = wrong_heap_fd();

		if (fd < 0) {
			printf("# SKIP: no file system without seals for a file that is no "
			       "memfd\n");
			continue;
		}
		close(fd);
		pid = start(serve_wrong);
		if (pid < 0) {
			printf("# FAILED: the server did not start\n");
			g_wrong_heap = 0;
			return -1;
		}
		t = (struct tally){0};
		upcie_ipc_conform_run_only(g_path, TIMEOUT_MS, name, 1, record, &t);
		stop(pid);
		if ((t.n != 1) || t.passed[0] || !strstr(t.whys[0], why[heap])) {
			printf("# FAILED: 'heap_sealed' of wrong heap %d; ran(%d)\n", heap, t.n);
			g_wrong_heap = 0;
			return -1;
		}
	}
	g_wrong_heap = 0;

	return 0;
}

/**
 * "unattached" sees each operation of section 5 that needs the client attached: it passes a server
 * that answers EPERM to every command, and fails one that answers any of them otherwise
 */
static int
test_unattached_sees_each_operation(void)
{
	static const uint16_t ops[] = {
		0,
		UPCIE_IPC_OP_DMA_MAP,
		UPCIE_IPC_OP_MAP_REPORT,
		UPCIE_IPC_OP_CHANNEL_CREATE,
	};
	static const char *const names[] = {"unattached"};
	int ret = 0;

	for (size_t i = 0; !ret && (i < sizeof(ops) / sizeof(*ops)); ++i) {
		struct tally t = {0};
		pid_t pid;
		int failed;

		g_wrong_errno = EPERM;
		g_wrong_op = ops[i];
		pid = start(serve_wrong);
		g_wrong_errno = EOPNOTSUPP;
		g_wrong_op = 0;
		if (pid < 0) {
			printf("# FAILED: the server did not start\n");
			return -1;
		}
		failed = upcie_ipc_conform_run_only(g_path, TIMEOUT_MS, names, 1, record, &t);
		stop(pid);
		if ((t.n != 1) || (failed != (ops[i] ? 1 : 0))) {
			printf("# FAILED: op(%u) gave failed(%d) n(%d)\n", ops[i], failed, t.n);
			ret = -1;
		}
	}

	return ret;
}

static int
test_no_server(void)
{
	struct tally t = {0};
	int err = upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);

	if ((err != -ENOENT) || t.n) {
		printf("# FAILED: err(%d) n(%d)\n", err, t.n);
		return -1;
	}

	return 0;
}

static int
test_only_the_named_checks_run(void)
{
	static const char *const names[] = {"observer", "version", "observer"};
	static const char *const unknown[] = {"version", "no_such_check"};
	struct tally t = {0};
	pid_t pid = start(serve_base);
	int failed, err;

	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	failed = upcie_ipc_conform_run_only(g_path, TIMEOUT_MS, names, 3, record, &t);
	err = upcie_ipc_conform_run_only(g_path, TIMEOUT_MS, unknown, 2, record, &t);
	stop(pid);
	if (failed || (t.n != 2) || strcmp(t.names[0], "version") ||
	    strcmp(t.names[1], "observer")) {
		printf("# FAILED: failed(%d) n(%d)\n", failed, t.n);
		return -1;
	}
	if (err != -EINVAL) {
		printf("# FAILED: an unknown name gave err(%d)\n", err);
		return -1;
	}

	return 0;
}

/**
 * A server that closes the connection before it reads a command has left it unanswered, though
 * send() fails; a server that answered before it closed has not
 */
static int
test_a_close_before_the_command_is_seen(void)
{
	struct upcie_ipc_conform cf = {.path = g_path, .timeout_ms = TIMEOUT_MS};
	struct upcie_ipc_hdr cmd, reply;
	int sv[2], err;

	upcie_ipc_conform_cmd(&cmd, UPCIE_IPC_OP_DOMAIN, 1, sizeof(cmd));
	cmd.flags |= UPCIE_IPC_HDR_FLAG_NO_REPLY;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) {
		return -1;
	}
	close(sv[1]);
	err = upcie_ipc_conform_ends_on(&cf, sv[0], &cmd, sizeof(cmd), -1);
	close(sv[0]);
	if (err) {
		printf("# FAILED: closed unanswered: %s\n", cf.why);
		return -1;
	}

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) {
		return -1;
	}
	reply = cmd;
	reply.flags = UPCIE_IPC_HDR_TYPE_REPLY;
	if (send(sv[1], &reply, sizeof(reply), MSG_NOSIGNAL) != (ssize_t)sizeof(reply)) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	close(sv[1]);
	err = upcie_ipc_conform_ends_on(&cf, sv[0], &cmd, sizeof(cmd), -1);
	close(sv[0]);
	if (!err) {
		printf("# FAILED: a reply before the close was not seen\n");
		return -1;
	}

	return 0;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"the_server_base_conforms", test_the_server_base_conforms},
		{"a_wrong_server_fails", test_a_wrong_server_fails},
		{"a_server_that_admits_observers", test_a_server_that_admits_observers},
		{"the_heap_is_checked", test_the_heap_is_checked},
		{"no_descriptor_is_left_open", test_no_descriptor_is_left_open},
		{"notices_during_the_checks", test_notices_during_the_checks},
		{"each_configuration_conforms", test_each_configuration_conforms},
		{"unattached_sees_each_operation", test_unattached_sees_each_operation},
		{"no_server", test_no_server},
		{"only_the_named_checks_run", test_only_the_named_checks_run},
		{"a_close_before_the_command_is_seen", test_a_close_before_the_command_is_seen},
	};
	int failed = 0;

	snprintf(g_path, sizeof(g_path), "/tmp/upcie-conform-%d.sock", getpid());

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		unlink(g_path);
		int err = tests[i].fn();

		printf("%s %zu - %s\n", err ? "not ok" : "ok", i + 1, tests[i].name);
		failed += err ? 1 : 0;
	}
	unlink(g_path);
	printf("1..%zu\n", sizeof(tests) / sizeof(*tests));

	return failed ? 1 : 0;
}
