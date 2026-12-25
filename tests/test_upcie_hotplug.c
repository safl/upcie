// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The PCI hotplug events that upcie_hotplug.h parses from messages in the
 * layout of the kernel's uevents
 *
 * Binding a function to a driver needs a device and root, so this test does not
 * make the kernel send events; the test only opens and reads the netlink
 * socket. test_upcie_hotplug_kernel reads the kernel's events in the cijoe
 * guest.
 */
#include <upcie/upcie.h>

#define DEVPATH "/devices/pci0000:00/0000:00:01.0/0000:01:00.0"

/**
 * Write a uevent to 'buf': the header, then each entry, each followed by a NUL
 */
static size_t
uevent(char *buf, size_t nbytes, const char *header, const char **entries)
{
	size_t at = (size_t)snprintf(buf, nbytes, "%s", header) + 1;

	for (int i = 0; entries[i]; ++i) {
		at += (size_t)snprintf(buf + at, nbytes - at, "%s", entries[i]) + 1;
	}

	return at;
}

static int
test_events_of_pci_functions(void)
{
	static const char *bind_vfio[] = {"ACTION=bind",
					  "DEVPATH=" DEVPATH,
					  "SUBSYSTEM=pci",
					  "DRIVER=vfio-pci",
					  "PCI_SLOT_NAME=0000:01:00.0",
					  "SEQNUM=4711",
					  NULL};
	static const char *bind_uio[] = {"ACTION=bind", "SUBSYSTEM=pci", "DRIVER=uio_pci_generic",
					 "PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *bind_nvme[] = {"ACTION=bind", "SUBSYSTEM=pci", "DRIVER=nvme",
					  "PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *bind_no_driver[] = {"ACTION=bind", "SUBSYSTEM=pci",
					       "PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *unbind[] = {"ACTION=unbind", "SUBSYSTEM=pci",
				       "PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *removed[] = {"ACTION=remove", "SUBSYSTEM=pci",
					"PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *added[] = {"ACTION=add", "SUBSYSTEM=pci", "PCI_SLOT_NAME=0000:01:00.0",
				      NULL};
	static const char *usb[] = {"ACTION=bind", "SUBSYSTEM=usb", "DRIVER=vfio-pci",
				    "PCI_SLOT_NAME=0000:01:00.0", NULL};
	static const char *no_slot[] = {"ACTION=bind", "SUBSYSTEM=pci", "DRIVER=vfio-pci", NULL};
	static const char *long_slot[] = {"ACTION=unbind", "SUBSYSTEM=pci",
					  "PCI_SLOT_NAME=0000:01:00.00", NULL};
	static const char *short_slot[] = {"ACTION=unbind", "SUBSYSTEM=pci",
					   "PCI_SLOT_NAME=0000:01:00", NULL};
	static const char *not_a_bdf[] = {"ACTION=unbind", "SUBSYSTEM=pci",
					  "PCI_SLOT_NAME=not-a-bdf!!!", NULL};
	static const char *upper_bdf[] = {"ACTION=unbind", "SUBSYSTEM=pci",
					  "PCI_SLOT_NAME=0000:0A:00.0", NULL};
	static const char *no_action[] = {"SUBSYSTEM=pci", "PCI_SLOT_NAME=0000:01:00.0", NULL};
	const struct {
		const char *name, *header, **entries;
		int ret;
		uint32_t kind;
		const char *driver;
	} cases[] = {
		{"a bind to vfio-pci", "bind@" DEVPATH, bind_vfio, 1, UPCIE_HOTPLUG_ADDED,
		 "vfio-pci"},
		{"a bind to uio_pci_generic", "bind@" DEVPATH, bind_uio, 1, UPCIE_HOTPLUG_ADDED,
		 "uio_pci_generic"},
		{"a bind to another driver", "bind@" DEVPATH, bind_nvme, 0, 0, ""},
		{"a bind without DRIVER", "bind@" DEVPATH, bind_no_driver, 0, 0, ""},
		{"an unbind", "unbind@" DEVPATH, unbind, 1, UPCIE_HOTPLUG_REMOVED, ""},
		{"a removal", "remove@" DEVPATH, removed, 1, UPCIE_HOTPLUG_REMOVED, ""},
		{"an addition without a driver", "add@" DEVPATH, added, 0, 0, ""},
		{"another subsystem", "bind@" DEVPATH, usb, 0, 0, ""},
		{"a header without '@'", "libudev", bind_vfio, 0, 0, ""},
		{"no PCI_SLOT_NAME", "bind@" DEVPATH, no_slot, -EINVAL, 0, ""},
		{"a PCI_SLOT_NAME longer than a BDF", "unbind@" DEVPATH, long_slot, -EINVAL, 0,
		 ""},
		{"a PCI_SLOT_NAME shorter than a BDF", "unbind@" DEVPATH, short_slot, -EINVAL, 0,
		 ""},
		{"a PCI_SLOT_NAME of a BDF's length that is not a BDF", "unbind@" DEVPATH,
		 not_a_bdf, -EINVAL, 0, ""},
		{"a PCI_SLOT_NAME with upper-case hex digits", "unbind@" DEVPATH, upper_bdf,
		 -EINVAL, 0, ""},
		{"no ACTION", "bind@" DEVPATH, no_action, 0, 0, ""},
	};
	char msg[UPCIE_HOTPLUG_MSG_NBYTES_MAX];

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		size_t nbytes = uevent(msg, sizeof(msg), cases[i].header, cases[i].entries);
		struct upcie_hotplug_event ev;
		int ret = upcie_hotplug_parse(msg, nbytes, &ev);

		if ((ret != cases[i].ret) || (ev.kind != cases[i].kind) ||
		    strcmp(ev.driver, cases[i].driver) ||
		    strcmp(ev.bdf, (ret == 1) ? "0000:01:00.0" : "")) {
			printf("# FAILED: %s; ret(%d) kind(%u) bdf(%s) driver(%s)\n",
			       cases[i].name, ret, ev.kind, ev.bdf, ev.driver);
			return -1;
		}
	}

	return 0;
}

/**
 * upcie_hotplug_parse() does not read an entry whose NUL is beyond 'nbytes'
 */
static int
test_an_entry_without_its_nul_is_not_read(void)
{
	static const char *entries[] = {"ACTION=unbind", "SUBSYSTEM=pci",
					"PCI_SLOT_NAME=0000:01:00.0", NULL};
	char msg[UPCIE_HOTPLUG_MSG_NBYTES_MAX];
	struct upcie_hotplug_event ev;
	size_t nbytes = uevent(msg, sizeof(msg), "unbind@" DEVPATH, entries);
	int ret = upcie_hotplug_parse(msg, nbytes - 1, &ev);

	if (ret != -EINVAL) {
		printf("# FAILED: an entry without its NUL; ret(%d) bdf(%s)\n", ret, ev.bdf);
		return -1;
	}

	return 0;
}

/**
 * upcie_hotplug_read() returns 0 for a message that a process sent: a message
 * from a unix socket, and a message from a NETLINK_USERSOCK socket, which any
 * user can open
 */
static int
test_a_message_the_kernel_did_not_send_is_skipped(void)
{
	static const char *entries[] = {"ACTION=bind", "SUBSYSTEM=pci", "DRIVER=vfio-pci",
					"PCI_SLOT_NAME=0000:01:00.0", NULL};
	struct sockaddr_nl to = {.nl_family = AF_NETLINK};
	char msg[UPCIE_HOTPLUG_MSG_NBYTES_MAX];
	struct upcie_hotplug_event ev;
	size_t nbytes = uevent(msg, sizeof(msg), "bind@" DEVPATH, entries);
	socklen_t len = sizeof(to);
	int sv[2], nl[2], ret;

	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) || (send(sv[1], msg, nbytes, 0) < 0)) {
		return -1;
	}
	ret = upcie_hotplug_read(sv[0], &ev);
	close(sv[0]);
	close(sv[1]);
	if (ret != 0) {
		printf("# FAILED: a message from a unix socket; ret(%d) kind(%u)\n", ret, ev.kind);
		return -1;
	}

	for (int i = 0; i < 2; ++i) {
		struct sockaddr_nl self = {.nl_family = AF_NETLINK};

		nl[i] = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_USERSOCK);
		if ((nl[i] < 0) || bind(nl[i], (struct sockaddr *)&self, sizeof(self))) {
			printf("# FAILED: a NETLINK_USERSOCK socket; errno(%d)\n", errno);
			return -1;
		}
	}
	if (getsockname(nl[0], (struct sockaddr *)&to, &len) ||
	    (sendto(nl[1], msg, nbytes, 0, (struct sockaddr *)&to, sizeof(to)) < 0)) {
		printf("# FAILED: sending from a netlink socket; errno(%d)\n", errno);
		return -1;
	}
	ret = upcie_hotplug_read(nl[0], &ev);
	close(nl[0]);
	close(nl[1]);
	if (ret != 0) {
		printf("# FAILED: a message from a process's netlink socket; ret(%d) kind(%u)\n",
		       ret, ev.kind);
		return -1;
	}

	return 0;
}

/**
 * upcie_hotplug_open() opens the kernel's uevent socket for any user, with
 * O_NONBLOCK and FD_CLOEXEC
 */
static int
test_the_uevent_socket_opens(void)
{
	struct upcie_hotplug_event ev;
	struct sockaddr_nl addr = {0};
	socklen_t addrlen = sizeof(addr);
	int fd = upcie_hotplug_open();
	int ret;

	if (fd < 0) {
		printf("# FAILED: upcie_hotplug_open(); err(%d)\n", fd);
		return -1;
	}
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
		printf("# FAILED: the uevent socket is open without FD_CLOEXEC\n");
		close(fd);
		return -1;
	}
	if (!(fcntl(fd, F_GETFL) & O_NONBLOCK)) {
		printf("# FAILED: the uevent socket is open without O_NONBLOCK\n");
		close(fd);
		return -1;
	}
	if (getsockname(fd, (struct sockaddr *)&addr, &addrlen) || !(addr.nl_groups & 1)) {
		printf("# FAILED: the socket is not in the uevent group; nl_groups(0x%x)\n",
		       addr.nl_groups);
		close(fd);
		return -1;
	}
	// The kernel may send an event between the open and the read
	ret = upcie_hotplug_read(fd, &ev);
	close(fd);
	if ((ret != -EAGAIN) && (ret < 0)) {
		printf("# FAILED: upcie_hotplug_read(); err(%d)\n", ret);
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
		{"events_of_pci_functions", test_events_of_pci_functions},
		{"an_entry_without_its_nul_is_not_read", test_an_entry_without_its_nul_is_not_read},
		{"a_message_the_kernel_did_not_send_is_skipped",
		 test_a_message_the_kernel_did_not_send_is_skipped},
		{"the_uevent_socket_opens", test_the_uevent_socket_opens},
	};
	int failed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(tests[0]));
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
		int err = tests[i].fn();

		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		failed += err ? 1 : 0;
	}

	return failed ? 1 : 0;
}
