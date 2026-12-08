// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Add and remove a server's devices while it serves a client
 * ===========================================================
 *
 * The server runs in the test's own process, with its client connected by
 * upcie_server_connect_local(), so the client's requests step it. Its devices
 * are uio devices with no hardware behind them, since the base reads nothing
 * of a uio device but what the structure holds.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>

#define HEAP_NBYTES (2 * 1024 * 1024)

struct hotplug {
	struct upcie_server srv;
	struct upcie_device devs[4];
	struct upcie_ipc_device_event events[8];
	uint32_t nevents;
	uint32_t attaches;
	uint32_t detaches;
	uint32_t releases;
	int detach_busy; ///< The domain answers detach with -EBUSY while set
	uint32_t requests;
	uint32_t errors;
	struct upcie_device *requested;
};

static struct hotplug g_hp;

static void
hp_notice(void *arg, const struct upcie_ipc_hdr *msg)
{
	struct hotplug *hp = arg;

	if ((msg->op == UPCIE_IPC_OP_DEVICE_EVENT) && (msg->nbytes >= sizeof(*hp->events)) &&
	    (hp->nevents < sizeof(hp->events) / sizeof(*hp->events))) {
		memcpy(&hp->events[hp->nevents++], msg, sizeof(*hp->events));
	}
}

static int
hp_attach(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn),
	  uint32_t UPCIE_UNUSED(dev_index), uint8_t UPCIE_UNUSED(arrangement))
{
	((struct hotplug *)arg)->attaches += 1;

	return 0;
}

static int
hp_detach(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn),
	  uint32_t UPCIE_UNUSED(dev_index))
{
	struct hotplug *hp = arg;

	if (hp->detach_busy) {
		return -EBUSY;
	}
	hp->detaches += 1;

	return 0;
}

static int
hp_release(void *arg, struct upcie_server_conn *UPCIE_UNUSED(conn))
{
	((struct hotplug *)arg)->releases += 1;

	return 0;
}

static int
hp_channel_open(void *UPCIE_UNUSED(arg), struct upcie_server_channel *UPCIE_UNUSED(ch),
		struct upcie_ipc_channel_info *msg, size_t UPCIE_UNUSED(room))
{
	return (msg->hdr.nbytes > sizeof(*msg)) ? -EINVAL : 0;
}

static int
hp_channel_close(void *UPCIE_UNUSED(arg), struct upcie_server_channel *UPCIE_UNUSED(ch))
{
	return 0;
}

static void
hp_dev_request(void *arg, uint32_t UPCIE_UNUSED(dev_index), struct upcie_device *device)
{
	struct hotplug *hp = arg;

	hp->requests += 1;
	hp->requested = device;
}

static void
hp_dev_error(void *arg, uint32_t UPCIE_UNUSED(dev_index))
{
	((struct hotplug *)arg)->errors += 1;
}

/**
 * Start a server with no devices, and connect a client to it
 */
static int
hp_open(struct hotplug *hp, struct upcie_ipc_conn *conn)
{
	int err;

	memset(hp, 0, sizeof(*hp));
	if (upcie_server_init(&hp->srv)) {
		return -1;
	}
	for (int i = 0; i < 4; ++i) {
		hp->devs[i].backend = UPCIE_IPC_BACKEND_UIO;
		snprintf(hp->devs[i].func.bdf, sizeof(hp->devs[i].func.bdf), "0000:00:0%d.0", i);
	}
	hp->srv.domain = (struct upcie_server_domain){
		.name = "hotplug 1",
		.arg = hp,
		.attach = hp_attach,
		.detach = hp_detach,
		.release = hp_release,
		.sq_slot_nbytes = 64,
		.cq_slot_nbytes = 16,
		.channel_open = hp_channel_open,
		.channel_close = hp_channel_close,
	};

	err = upcie_server_connect_local(&hp->srv, conn, 0);
	if (err) {
		printf("# FAILED: upcie_server_connect_local(); err(%d)\n", err);
		upcie_server_term(&hp->srv);
		return err;
	}
	conn->notice = hp_notice;
	conn->notice_arg = hp;

	return 0;
}

static void
hp_close(struct hotplug *hp, struct upcie_ipc_conn *conn)
{
	upcie_server_disconnect_local(&hp->srv, conn);
	upcie_server_term(&hp->srv);
}

/**
 * Send a command the server answers without the domain, so the notices that
 * wait ahead of its reply arrive
 */
static int
hp_sync(struct upcie_ipc_conn *conn)
{
	uint8_t buf[4096] __attribute__((aligned(8)));
	struct upcie_ipc_status *status;
	size_t nbytes;

	return upcie_ipc_conn_status(conn, buf, sizeof(buf), &status, &nbytes);
}

static int
hp_attach_dev(struct upcie_ipc_conn *conn, uint32_t dev_index)
{
	struct upcie_ipc_attach attach;
	int heap_fd, aspace_fd, err;

	err = upcie_ipc_conn_attach(conn, dev_index, &attach, &heap_fd, &aspace_fd);
	if (!err) {
		close(heap_fd);
		close(aspace_fd);
	}

	return err;
}

static int
hp_event_is(const struct hotplug *hp, uint32_t i, uint32_t event, uint32_t dev_index,
	    const char *bdf)
{
	if ((i >= hp->nevents) || (hp->events[i].event != event) ||
	    (hp->events[i].hdr.dev_index != dev_index) || strcmp(hp->events[i].bdf, bdf)) {
		printf("# FAILED: event %u is not %u for dev(%u) %s; %u events\n", i, event,
		       dev_index, bdf, hp->nevents);
		return 0;
	}

	return 1;
}

/**
 * Stand in for the eventfd vfio-pci signals for one of a device's interrupts,
 * which a uio device has not, and signal it
 */
static int
hp_irq(int *slot)
{
	uint64_t one = 1;
	int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

	if ((efd < 0) || (write(efd, &one, sizeof(one)) != sizeof(one))) {
		printf("# FAILED: eventfd\n");
		return -1;
	}
	*slot = efd;

	return efd;
}

static int
hp_polled(struct upcie_server *srv, int fd)
{
	struct pollfd fds[16];
	int n = upcie_server_pollfds(srv, fds, 16);

	for (int i = 0; i < n; ++i) {
		if ((fds[i].fd == fd) && (fds[i].events & POLLIN)) {
			return 1;
		}
	}
	printf("# FAILED: fd(%d) is not polled\n", fd);

	return 0;
}

/**
 * The kernel's request for a device back, when the domain does not take it,
 * stops the device's DMA, removes the device and closes it
 */
static int
test_a_request_for_the_device_removes_it(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_device *dev = &hp->devs[0];
	uint16_t cmd = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	struct upcie_ipc_conn conn;
	int ret = -1, config = -1, efd;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	dev->config_fd = memfd_create("config", MFD_CLOEXEC);
	if ((dev->config_fd < 0) || ftruncate(dev->config_fd, 256) ||
	    upcie_device_config_write(dev, PCI_COMMAND, &cmd, sizeof(cmd))) {
		printf("# FAILED: the configuration space\n");
		goto out;
	}
	config = dup(dev->config_fd);
	if ((upcie_server_dev_add(&hp->srv, dev) != 0) || hp_attach_dev(&conn, 0)) {
		printf("# FAILED: add and attach\n");
		goto out;
	}
	efd = hp_irq(&hp->srv.devs[0].req_fd);
	if ((efd < 0) || !hp_polled(&hp->srv, efd)) {
		goto out;
	}
	if (upcie_server_step(&hp->srv, efd, POLLIN)) {
		printf("# FAILED: upcie_server_step() of the request\n");
		goto out;
	}
	if (!(hp->srv.devs[0].status.flags & UPCIE_IPC_DEV_FLAG_REMOVED) ||
	    (hp->srv.devs[0].req_fd != -1) || dev->backend) {
		printf("# FAILED: removed and closed; flags(0x%x) req_fd(%d) backend(%u)\n",
		       hp->srv.devs[0].status.flags, hp->srv.devs[0].req_fd, dev->backend);
		goto out;
	}
	if ((pread(config, &cmd, sizeof(cmd), PCI_COMMAND) != sizeof(cmd)) ||
	    (cmd != PCI_COMMAND_MEMORY)) {
		printf("# FAILED: Bus Master Enable left set; cmd(0x%x)\n", cmd);
		goto out;
	}
	if (hp_sync(&conn) ||
	    !hp_event_is(hp, 1, UPCIE_IPC_DEVICE_EVENT_REMOVED, 0, "0000:00:00.0")) {
		goto out;
	}
	ret = 0;
out:
	if (config >= 0) {
		close(config);
	}
	hp_close(hp, &conn);
	return ret;
}

/**
 * A domain with dev_request is given the request, and the device stays until
 * the domain removes it
 */
static int
test_a_request_goes_to_the_domain(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_conn conn;
	int ret = -1, efd;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	hp->srv.domain.dev_request = hp_dev_request;
	if (upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) {
		goto out;
	}
	efd = hp_irq(&hp->srv.devs[0].req_fd);
	if ((efd < 0) || upcie_server_step(&hp->srv, efd, POLLIN)) {
		goto out;
	}
	if ((hp->requests != 1) || (hp->requested != &hp->devs[0]) ||
	    (hp->srv.devs[0].status.flags & UPCIE_IPC_DEV_FLAG_REMOVED) ||
	    (hp->devs[0].backend != UPCIE_IPC_BACKEND_UIO)) {
		printf("# FAILED: requests(%u) flags(0x%x)\n", hp->requests,
		       hp->srv.devs[0].status.flags);
		goto out;
	}
	if (upcie_server_dev_remove(&hp->srv, 0) || (hp->srv.devs[0].req_fd != -1)) {
		printf("# FAILED: the domain's removal kept the request's eventfd\n");
		goto out;
	}
	ret = 0;
out:
	hp_close(hp, &conn);
	return ret;
}

/**
 * An error reported for a device fails it once, and the domain hears of each;
 * a device the domain found broken itself fails the same way
 */
static int
test_an_error_fails_the_device(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_conn conn;
	uint64_t one = 1;
	int ret = -1, efd;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	hp->srv.domain.dev_error = hp_dev_error;
	if ((upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) || hp_attach_dev(&conn, 0)) {
		goto out;
	}
	efd = hp_irq(&hp->srv.devs[0].err_fd);
	if ((efd < 0) || !hp_polled(&hp->srv, efd) || upcie_server_step(&hp->srv, efd, POLLIN) ||
	    (write(efd, &one, sizeof(one)) != sizeof(one)) ||
	    upcie_server_step(&hp->srv, efd, POLLIN)) {
		printf("# FAILED: upcie_server_step() of the errors\n");
		goto out;
	}
	if (!(hp->srv.devs[0].status.flags & UPCIE_IPC_DEV_FLAG_FAILED) || (hp->errors != 2)) {
		printf("# FAILED: flags(0x%x) errors(%u)\n", hp->srv.devs[0].status.flags,
		       hp->errors);
		goto out;
	}
	if (hp_sync(&conn) ||
	    !hp_event_is(hp, 1, UPCIE_IPC_DEVICE_EVENT_FAILED, 0, "0000:00:00.0") ||
	    (hp->nevents != 2)) {
		goto out;
	}
	if (upcie_server_dev_recovered(&hp->srv, 0) || upcie_server_dev_fail(&hp->srv, 0) ||
	    (upcie_server_dev_fail(&hp->srv, 9) != -ENODEV) || hp_sync(&conn) ||
	    !hp_event_is(hp, 2, UPCIE_IPC_DEVICE_EVENT_FAILED, 0, "0000:00:00.0")) {
		printf("# FAILED: upcie_server_dev_fail() after recovery\n");
		goto out;
	}
	ret = 0;
out:
	hp_close(hp, &conn);
	return ret;
}

/**
 * A device the domain filled by hand has no interrupts the base polls, whatever
 * its descriptors hold
 */
static int
test_a_device_filled_by_hand_has_no_interrupts(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_conn conn;
	struct pollfd fds[16];
	int ret = -1, efd, n;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	hp->srv.ndevs = 1;
	efd = hp_irq(&hp->srv.devs[0].req_fd);
	hp->srv.devs[0].err_fd = efd;
	if (efd < 0) {
		goto out;
	}
	n = upcie_server_pollfds(&hp->srv, fds, 16);
	for (int i = 0; i < n; ++i) {
		if (fds[i].fd == efd) {
			printf("# FAILED: a descriptor of a device filled by hand is polled\n");
			goto out;
		}
	}
	if ((upcie_server_step(&hp->srv, efd, POLLIN) != -ENOENT) ||
	    hp->srv.devs[0].status.flags) {
		printf("# FAILED: a step of it; flags(0x%x)\n", hp->srv.devs[0].status.flags);
		goto out;
	}
	ret = 0;
out:
	if (efd >= 0) {
		close(efd);
	}
	hp->srv.devs[0].req_fd = hp->srv.devs[0].err_fd = -1;
	hp->srv.ndevs = 0;
	hp_close(hp, &conn);
	return ret;
}

/**
 * A device added while the server serves a client gets the lowest free index,
 * and the client is told, and can attach to it
 */
static int
test_a_device_added_while_serving(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_conn conn;
	int ret = -1;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	if (hp_sync(&conn)) {
		goto out;
	}
	if ((upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) ||
	    (upcie_server_dev_add(&hp->srv, &hp->devs[1]) != 1)) {
		printf("# FAILED: upcie_server_dev_add() after a step\n");
		goto out;
	}
	if (hp_sync(&conn) ||
	    !hp_event_is(hp, 0, UPCIE_IPC_DEVICE_EVENT_ADDED, 0, "0000:00:00.0") ||
	    !hp_event_is(hp, 1, UPCIE_IPC_DEVICE_EVENT_ADDED, 1, "0000:00:01.0")) {
		goto out;
	}
	if (hp_attach_dev(&conn, 1) || (hp->attaches != 1)) {
		printf("# FAILED: attach to an added device; attaches(%u)\n", hp->attaches);
		goto out;
	}
	ret = 0;
out:
	hp_close(hp, &conn);
	return ret;
}

/**
 * A removed device answers ENODEV, its attached client is told, its BDF finds
 * it no more, and its index names no other device until the client detaches
 */
static int
test_a_removed_device_keeps_its_index_until_detached(void)
{
	struct hotplug *hp = &g_hp;
	struct vfio_device_info info;
	struct upcie_ipc_conn conn;
	int ret = -1, err;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	if ((upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) || hp_attach_dev(&conn, 0)) {
		printf("# FAILED: add and attach\n");
		goto out;
	}
	if ((upcie_server_dev_find(&hp->srv, "0000:00:00.0") != 0) ||
	    (upcie_server_dev_find(&hp->srv, "0000:00:09.0") != -ENODEV)) {
		printf("# FAILED: upcie_server_dev_find() of a served device and of another\n");
		goto out;
	}
	if (upcie_server_dev_remove(&hp->srv, 0) ||
	    (upcie_server_dev_remove(&hp->srv, 0) != -ENODEV) ||
	    (upcie_server_dev_remove(&hp->srv, 9) != -ENODEV)) {
		printf("# FAILED: upcie_server_dev_remove()\n");
		goto out;
	}
	if (hp_sync(&conn) ||
	    !hp_event_is(hp, 1, UPCIE_IPC_DEVICE_EVENT_REMOVED, 0, "0000:00:00.0")) {
		goto out;
	}
	if (!(hp->srv.devs[0].status.flags & UPCIE_IPC_DEV_FLAG_REMOVED)) {
		printf("# FAILED: the status does not mark the device removed\n");
		goto out;
	}
	err = upcie_ipc_conn_device_info(&conn, 0, &info, sizeof(info));
	if (err != -ENODEV) {
		printf("# FAILED: DEVICE_GET_INFO of a removed device; err(%d)\n", err);
		goto out;
	}
	err = hp_attach_dev(&conn, 0);
	if (err != -ENODEV) {
		printf("# FAILED: ATTACH of a removed device; err(%d)\n", err);
		goto out;
	}

	if (upcie_server_dev_find(&hp->srv, "0000:00:00.0") != -ENODEV) {
		printf("# FAILED: upcie_server_dev_find() found a removed device\n");
		goto out;
	}

	// Held by the attachment, so the next device goes elsewhere
	err = upcie_server_dev_add(&hp->srv, &hp->devs[1]);
	if (err != 1) {
		printf("# FAILED: an add while the index is held got index(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_detach(&conn, 0);
	if (err || (hp->detaches != 1)) {
		printf("# FAILED: DETACH of a removed device; err(%d)\n", err);
		goto out;
	}
	err = upcie_server_dev_add(&hp->srv, &hp->devs[2]);
	if (err != 0) {
		printf("# FAILED: an add once the index is free got index(%d)\n", err);
		goto out;
	}
	if (hp_attach_dev(&conn, 0) || (hp->attaches != 2)) {
		printf("# FAILED: attach to the device that took the index\n");
		goto out;
	}
	ret = 0;
out:
	hp_close(hp, &conn);
	return ret;
}

/**
 * DETACH waits for the client's channels on the device and for the domain;
 * refused, it leaves the attachment as it was, and done, the next ATTACH is a
 * first one again
 */
static int
test_detach_waits_for_channels_and_the_domain(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_channel chan;
	struct upcie_ipc_conn conn;
	int ret = -1, err;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	if ((upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) || hp_attach_dev(&conn, 0)) {
		printf("# FAILED: add and attach\n");
		goto out;
	}
	err = upcie_ipc_conn_channel_create(&conn, 0, 8, 8, &chan);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_channel_create(); err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_detach(&conn, 0);
	if (err != -EBUSY) {
		printf("# FAILED: DETACH with a channel on the device; err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_conn_channel_destroy(&conn, &chan);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_channel_destroy(); err(%d)\n", err);
		goto out;
	}

	hp->detach_busy = 1;
	err = upcie_ipc_conn_detach(&conn, 0);
	if (err != -EBUSY) {
		printf("# FAILED: DETACH the domain refuses; err(%d)\n", err);
		goto out;
	}
	// Still attached: a channel needs the attachment
	err = upcie_ipc_conn_channel_create(&conn, 0, 8, 8, &chan);
	if (err || upcie_ipc_conn_channel_destroy(&conn, &chan)) {
		printf("# FAILED: the refused DETACH ended the attachment; err(%d)\n", err);
		goto out;
	}
	hp->detach_busy = 0;

	if (upcie_ipc_conn_detach(&conn, 0) || (hp->detaches != 1)) {
		printf("# FAILED: DETACH\n");
		goto out;
	}
	err = upcie_ipc_conn_detach(&conn, 0);
	if (err != -EPERM) {
		printf("# FAILED: DETACH when not attached; err(%d)\n", err);
		goto out;
	}
	if (hp_attach_dev(&conn, 0) || (hp->attaches != 2)) {
		printf("# FAILED: ATTACH after DETACH; attaches(%u)\n", hp->attaches);
		goto out;
	}
	ret = 0;
out:
	hp_close(hp, &conn);
	return ret;
}

/**
 * upcie_server_disconnect_local() releases the client without the process
 * stepping the server for it
 */
static int
test_disconnect_local_releases_the_client(void)
{
	struct hotplug *hp = &g_hp;
	struct upcie_ipc_conn conn;
	int ret = 0;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	upcie_server_disconnect_local(&hp->srv, &conn);
	for (int i = 0; i < UPCIE_SERVER_CONNS_MAX; ++i) {
		if (hp->srv.conns[i].sock >= 0) {
			printf("# FAILED: a connection is left\n");
			ret = -1;
		}
	}
	if (hp->releases != 1) {
		printf("# FAILED: %u releases\n", hp->releases);
		ret = -1;
	}
	upcie_server_term(&hp->srv);

	return ret;
}

/**
 * Under UPCIE_IPC_IOVA_POLICY_VA a client in the server's own process attaches
 * although the server's mapping of the heap takes the heap's address: the
 * client maps the heap a second time, elsewhere, and translates by the heap's
 * description, so its addresses translate to the server's addresses as IOVAs
 */
static int
test_a_client_in_the_servers_process_maps_the_heap(void)
{
	struct hotplug *hp = &g_hp;
	struct dmamem dmem = {0};
	struct dmamem_heap heap = {0};
	struct upcie_ipc_conn conn;
	struct upcie_ipc_mem mem;
	size_t desc_offset = 0, offset = 0;
	uint8_t *mine, *servers;
	uint64_t iova;
	int ret = -1, err;

	if (hp_open(hp, &conn)) {
		return -1;
	}
	if (dmamem_from_memfd(&dmem, NULL, HEAP_NBYTES, 4096) ||
	    dmamem_heap_init(&heap, &dmem, 4096) ||
	    dmamem_heap_alloc(&heap, hostmem_shared_desc_nbytes(0), &desc_offset) ||
	    hostmem_shared_desc_fill_arithmetic(dmamem_heap_at_va(&heap, desc_offset), HEAP_NBYTES,
						(uint64_t)dmem.base_va) ||
	    dmamem_heap_alloc(&heap, 4096, &offset)) {
		printf("# FAILED: the server's heap\n");
		goto out;
	}
	hp->srv.heap = &heap;
	hp->srv.heap_desc_offset = desc_offset;
	hp->srv.aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	hp->srv.aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	hp->srv.aspace_flags[0] |= UPCIE_SERVER_ASPACE_HEAP;
	if (upcie_server_dev_add(&hp->srv, &hp->devs[0]) != 0) {
		goto out;
	}

	err = upcie_ipc_mem_init(&mem, &conn, 4096, 0);
	if (err) {
		printf("# FAILED: upcie_ipc_mem_init(); err(%d)\n", err);
		goto out;
	}
	err = upcie_ipc_mem_attach(&mem, 0);
	if (err) {
		printf("# FAILED: upcie_ipc_mem_attach(); err(%d)\n", err);
		goto term;
	}
	if ((void *)mem.heap == dmem.base_va) {
		printf("# FAILED: the client's heap is the server's mapping\n");
		goto term;
	}
	mine = (uint8_t *)mem.heap + offset;
	servers = dmamem_heap_at_va(&heap, offset);
	iova = dmamem_va_to_iova(&mem.dmem, mine + 8);
	if (iova != (uint64_t)servers + 8) {
		printf("# FAILED: translated to 0x%" PRIx64 ", the server's address is %p\n", iova,
		       (void *)(servers + 8));
		goto term;
	}
	memcpy(mine, "hotplug", 8);
	if (memcmp(servers, "hotplug", 8)) {
		printf("# FAILED: the two mappings are not the same memory\n");
		goto term;
	}
	ret = 0;
term:
	upcie_ipc_mem_term(&mem);
out:
	hp_close(hp, &conn);
	if (heap.dmem) {
		dmamem_heap_term(&heap);
	}
	dmamem_destroy(&dmem);
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"a_device_added_while_serving", test_a_device_added_while_serving},
		{"a_removed_device_keeps_its_index_until_detached",
		 test_a_removed_device_keeps_its_index_until_detached},
		{"detach_waits_for_channels_and_the_domain",
		 test_detach_waits_for_channels_and_the_domain},
		{"disconnect_local_releases_the_client",
		 test_disconnect_local_releases_the_client},
		{"a_client_in_the_servers_process_maps_the_heap",
		 test_a_client_in_the_servers_process_maps_the_heap},
		{"a_request_for_the_device_removes_it", test_a_request_for_the_device_removes_it},
		{"a_request_goes_to_the_domain", test_a_request_goes_to_the_domain},
		{"an_error_fails_the_device", test_an_error_fails_the_device},
		{"a_device_filled_by_hand_has_no_interrupts",
		 test_a_device_filled_by_hand_has_no_interrupts},
	};
	int nfailed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(*tests));
	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int err = tests[i].fn();

		printf("%s %zu - %s\n", err ? "not ok" : "ok", i + 1, tests[i].name);
		nfailed += err ? 1 : 0;
	}

	return nfailed ? 1 : 0;
}
