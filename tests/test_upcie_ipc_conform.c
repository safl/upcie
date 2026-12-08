// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Run the checks of upcie_ipc_conform.h against two servers
 * =========================================================
 *
 * The server base of upcie_server.h, forked with no device and no domain, passes every check. A
 * server that answers VERSION as the base does, and every other command with EOPNOTSUPP while
 * keeping the connection, fails the checks that see it, and passes "version".
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <signal.h>
#include <sys/wait.h>

#define TIMEOUT_MS 500

static char g_path[108];
static volatile sig_atomic_t g_quit;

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
	struct sigaction sa = {.sa_handler = on_term};

	sigaction(SIGTERM, &sa, NULL);
	if (upcie_server_init(&srv) || upcie_server_listen(&srv, g_path)) {
		_exit(2);
	}
	while (!g_quit) {
		struct pollfd pfds[UPCIE_SERVER_CONNS_MAX + 1];
		int n = upcie_server_pollfds(&srv, pfds, UPCIE_SERVER_CONNS_MAX + 1);

		if (poll(pfds, n, -1) < 0) {
			_exit(errno == EINTR ? 0 : 3);
		}
		for (int i = 0; i < n; ++i) {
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
 * One connection at a time: VERSION as the base answers it, then EOPNOTSUPP for every packet
 */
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
			upcie_server_reply_error(&reply.hdr, cmd, EOPNOTSUPP);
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
	t->n += 1;
}

static int
passed(const struct tally *t, const char *name)
{
	for (int i = 0; i < t->n; ++i) {
		if (!strcmp(t->names[i], name)) {
			return t->passed[i];
		}
	}

	return -1;
}

static int
test_the_server_base_conforms(void)
{
	struct tally t = {0};
	pid_t pid = start(serve_base);
	int failed;

	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	failed = upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);
	if (failed || (t.n < 17)) {
		printf("# FAILED: %d of %d checks failed\n", failed, t.n);
		return -1;
	}

	return 0;
}

static int
test_a_wrong_server_fails(void)
{
	static const char *const must_fail[] = {
		"command_before_version",
		"second_version",
		"reply_from_client",
		"undefined_type",
		"command_with_error",
		"unknown_operation",
		"observer",
		"posted_other_operation",
		"posted_before_version",
	};
	struct tally t = {0};
	pid_t pid = start(serve_wrong);
	int failed;

	if (pid < 0) {
		printf("# FAILED: the server did not start\n");
		return -1;
	}
	failed = upcie_ipc_conform_run(g_path, TIMEOUT_MS, record, &t);
	stop(pid);
	if (passed(&t, "version") != 1) {
		printf("# FAILED: 'version' did not pass\n");
		return -1;
	}
	for (size_t i = 0; i < sizeof(must_fail) / sizeof(*must_fail); ++i) {
		if (passed(&t, must_fail[i]) != 0) {
			printf("# FAILED: '%s' did not fail\n", must_fail[i]);
			return -1;
		}
	}
	if (failed < (int)(sizeof(must_fail) / sizeof(*must_fail))) {
		printf("# FAILED: %d checks failed\n", failed);
		return -1;
	}

	return 0;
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
