// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * List the clients in a status of the smallest message
 * ====================================================
 *
 * A server that agrees on messages of UPCIE_IPC_MSG_NBYTES_BASE holds more
 * clients than one status of that size has room for. The status then lists
 * part of them and says so. The server runs in the test's own process, its
 * clients connected by upcie_server_connect_local(), with no device.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>

#define NCLIENTS 40

static struct upcie_server g_srv;
static struct upcie_ipc_conn g_conns[NCLIENTS];

/**
 * Of more clients than fit, the status lists as many as fit, with
 * UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT; of as many as fit, all, without it
 */
static int
test_clients_that_do_not_fit_are_cut(void)
{
	static uint8_t buf[UPCIE_IPC_MSG_NBYTES_BASE];
	const size_t room = UPCIE_IPC_MSG_NBYTES_BASE - sizeof(struct upcie_ipc_hdr) -
			    sizeof(struct upcie_ipc_status);
	const int nfit = (int)(room / sizeof(struct upcie_ipc_status_client));
	struct upcie_ipc_status *status;
	size_t status_nbytes;
	int nopen = 0, ret = -1, err;

	if (upcie_server_init(&g_srv)) {
		return -1;
	}
	g_srv.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE;
	g_srv.domain = (struct upcie_server_domain){.name = "status 1"};

	for (; nopen < NCLIENTS; ++nopen) {
		if (upcie_server_connect_local(&g_srv, &g_conns[nopen], 0)) {
			printf("# FAILED: client %d\n", nopen);
			goto out;
		}
	}
	if ((g_conns[0].msg_nbytes_max != UPCIE_IPC_MSG_NBYTES_BASE) || (nfit >= NCLIENTS)) {
		printf("# FAILED: messages of %u bytes hold %d clients\n",
		       g_conns[0].msg_nbytes_max, nfit);
		goto out;
	}

	err = upcie_ipc_conn_status(&g_conns[0], buf, sizeof(buf), &status, &status_nbytes);
	if (err || !(status->flags & UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT) ||
	    (status->nclients != nfit)) {
		printf("# FAILED: a status of %d clients; err(%d) flags(0x%x) nclients(%u)\n",
		       NCLIENTS, err, err ? 0 : status->flags, err ? 0 : status->nclients);
		goto out;
	}

	while (nopen > nfit) {
		upcie_server_disconnect_local(&g_srv, &g_conns[--nopen]);
	}
	err = upcie_ipc_conn_status(&g_conns[0], buf, sizeof(buf), &status, &status_nbytes);
	if (err || (status->flags & UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT) ||
	    (status->nclients != nfit)) {
		printf("# FAILED: a status of %d clients; err(%d) flags(0x%x) nclients(%u)\n",
		       nfit, err, err ? 0 : status->flags, err ? 0 : status->nclients);
		goto out;
	}
	ret = 0;
out:
	while (nopen > 0) {
		upcie_server_disconnect_local(&g_srv, &g_conns[--nopen]);
	}
	upcie_server_term(&g_srv);
	return ret;
}

int
main(void)
{
	int err = test_clients_that_do_not_fit_are_cut();

	printf("1..1\n%s 1 - clients_that_do_not_fit_are_cut\n", err ? "not ok" : "ok");

	return err ? 1 : 0;
}
