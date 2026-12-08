// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A client finds the server's socket only once it listens
 * =======================================================
 *
 * listen() is replaced by one that waits 100 ms first, and a client process
 * connects every millisecond meanwhile. The client must not get ECONNREFUSED,
 * which it gets when the socket's path exists before the socket listens.
 *
 * A second server does not take the path of one that listens there, and a
 * server that ends removes the path only while it names its own socket.
 */
#define _GNU_SOURCE
#include <sys/socket.h>
#include <unistd.h>

static int
slow_listen(int sock, int backlog)
{
	usleep(100 * 1000);

	return listen(sock, backlog);
}

#define listen slow_listen
#include <upcie/upcie.h>
#undef listen

#include <dirent.h>
#include <sys/wait.h>

static int
client(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	for (int i = 0; i < 5000; ++i) {
		int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
		int err = connect(sock, (struct sockaddr *)&addr, sizeof(addr)) ? errno : 0;

		close(sock);
		if (!err) {
			return 0;
		}
		if (err == ECONNREFUSED) {
			printf("# FAILED: the path existed before the socket listened\n");
			return 1;
		}
		usleep(1000);
	}
	printf("# FAILED: the client never connected\n");

	return 2;
}

static int
entries(const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *ent;
	int n = 0;

	while (d && (ent = readdir(d))) {
		n += (ent->d_name[0] != '.');
	}
	if (d) {
		closedir(d);
	}

	return n;
}

int
main(void)
{
	char dir[] = "/tmp/upcie-test-listen-XXXXXX";
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	char longpath[sizeof(path)];
	struct upcie_server srv, other;
	struct stat st;
	int status = 0, nfailed = 0, err;
	pid_t pid;

	if (!mkdtemp(dir)) {
		return 1;
	}
	snprintf(path, sizeof(path), "%s/server.sock", dir);

	pid = fork();
	if (pid < 0) {
		return 1;
	}
	if (!pid) {
		int ret = client(path);

		fflush(stdout);
		_exit(ret);
	}

	err = upcie_server_init(&srv);
	if (!err) {
		err = upcie_server_listen(&srv, path);
	}
	if (err) {
		printf("# FAILED: upcie_server_listen(); err(%d)\n", err);
		kill(pid, SIGTERM);
	}
	waitpid(pid, &status, 0);
	nfailed += !WIFEXITED(status) || WEXITSTATUS(status) || err;
	printf("%s - a_client_finds_the_socket_only_once_it_listens\n", nfailed ? "not ok" : "ok");

	err = (entries(dir) != 1);
	printf("%s - only_the_socket_is_left_in_its_directory\n", err ? "not ok" : "ok");
	nfailed += err;

	err = upcie_server_init(&other);
	if (!err) {
		err = (upcie_server_listen(&other, path) != -EADDRINUSE) || client(path);
	}
	printf("%s - a_second_server_does_not_take_the_path_of_one_that_listens\n",
	       err ? "not ok" : "ok");
	nfailed += err;

	// Once the first server's socket is removed, a second one takes the path,
	// and the first one's end leaves it there
	unlink(path);
	err = upcie_server_listen(&other, path);
	if (!err) {
		upcie_server_term(&srv);
		err = (stat(path, &st) != 0) || client(path);
		upcie_server_term(&other);
		err |= !stat(path, &st);
	} else {
		upcie_server_term(&srv);
		upcie_server_term(&other);
	}
	printf("%s - a_server_removes_only_its_own_socket\n", err ? "not ok" : "ok");
	nfailed += err;

	memset(longpath, 'a', sizeof(longpath) - 1);
	longpath[0] = '/';
	longpath[sizeof(longpath) - 4] = '\0'; // fits sun_path, but not with ".new" appended
	err = upcie_server_init(&srv);
	if (!err) {
		err = (upcie_server_listen(&srv, longpath) != -ENAMETOOLONG);
		upcie_server_term(&srv);
	}
	printf("%s - a_path_without_room_for_the_temporary_name_is_too_long\n",
	       err ? "not ok" : "ok");
	nfailed += err;

	rmdir(dir);

	return nfailed ? 1 : 0;
}
