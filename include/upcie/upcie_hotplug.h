// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * PCI hotplug events of the functions a device server can serve
 *
 * The kernel announces on its uevent netlink socket each PCI function it binds
 * to a driver, unbinds, adds or removes. A device server opens the socket with
 * upcie_hotplug_open(), polls the descriptor in its own loop, since uPCIe starts
 * no thread, and reads each event with upcie_hotplug_read(). An event is
 * UPCIE_HOTPLUG_ADDED when the kernel binds a function to vfio-pci or
 * uio_pci_generic, after which the server opens it with
 * upcie_device_open_bdf() and serves it, and UPCIE_HOTPLUG_REMOVED when the
 * kernel unbinds or removes a function, after which a server that serves the
 * function stops serving it. Any user may read the socket, and a message that
 * the kernel did not send is skipped.
 *
 * While a server holds a function open through vfio-pci, the kernel's unbind
 * or removal of the function waits until the server closes it, and the kernel
 * sends the UPCIE_HOTPLUG_REMOVED event only after that close. Such a server
 * learns of the unbind or removal from the eventfd of
 * upcie_device_irq_eventfd() with VFIO_PCI_REQ_IRQ_INDEX, and closes the
 * function when the kernel signals it.
 *
 * @file upcie_hotplug.h
 * @version 0.13.1
 */

#ifndef __UPCIE_HOTPLUG_H
#define __UPCIE_HOTPLUG_H

#include <linux/netlink.h>

#define UPCIE_HOTPLUG_ADDED 1U   ///< Bound to vfio-pci or uio_pci_generic
#define UPCIE_HOTPLUG_REMOVED 2U ///< Unbound from its driver, or removed

/**
 * The largest uevent the kernel sends: an "ACTION@DEVPATH" header, with a DEVPATH of up to
 * PATH_MAX, before an environment of up to UEVENT_BUFFER_SIZE (2048)
 */
#define UPCIE_HOTPLUG_MSG_NBYTES_MAX (32 + 4096 + 2048)

struct upcie_hotplug_event {
	uint32_t kind;   ///< UPCIE_HOTPLUG_ADDED or UPCIE_HOTPLUG_REMOVED
	char bdf[16];    ///< The function, as "0000:01:00.0"
	char driver[32]; ///< For UPCIE_HOTPLUG_ADDED, the driver it was bound to
};

/**
 * Open the kernel's uevent netlink socket, non-blocking
 *
 * @return The descriptor, to poll for POLLIN and close, or a negative errno
 */
static inline int
upcie_hotplug_open(void)
{
	struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = 1};
	int fd, err;

	fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if (fd < 0) {
		return -errno;
	}
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr))) {
		err = -errno;
		close(fd);
		return err;
	}

	return fd;
}

/**
 * Parse one kernel uevent, "ACTION@DEVPATH" then NUL-separated KEY=VALUE
 * entries
 *
 * @return 1 for an event of a PCI function, filled into ev; 0 for a message
 *         that is no such event, as of another subsystem or a bind to another
 *         driver; -EINVAL for a PCI event without a valid PCI_SLOT_NAME
 */
static inline int
upcie_hotplug_parse(const char *msg, size_t nbytes, struct upcie_hotplug_event *ev)
{
	const char *action = NULL, *subsystem = NULL, *slot = NULL, *driver = NULL;
	size_t at = 0;

	memset(ev, 0, sizeof(*ev));
	// The header has no '=' and ends with its NUL; a message from udev
	// starts with "libudev" and has none
	while ((at < nbytes) && msg[at]) {
		at += 1;
	}
	if ((at >= nbytes) || !memchr(msg, '@', at)) {
		return 0;
	}
	for (at += 1; at < nbytes;) {
		const char *entry = msg + at;
		size_t len = strnlen(entry, nbytes - at);

		if (at + len >= nbytes) {
			break;
		}
		if (!strncmp(entry, "ACTION=", 7)) {
			action = entry + 7;
		} else if (!strncmp(entry, "SUBSYSTEM=", 10)) {
			subsystem = entry + 10;
		} else if (!strncmp(entry, "PCI_SLOT_NAME=", 14)) {
			slot = entry + 14;
		} else if (!strncmp(entry, "DRIVER=", 7)) {
			driver = entry + 7;
		}
		at += len + 1;
	}
	if (!action || !subsystem || strcmp(subsystem, "pci")) {
		return 0;
	}
	if (!strcmp(action, "bind") && driver &&
	    (!strcmp(driver, "vfio-pci") || !strcmp(driver, "uio_pci_generic"))) {
		ev->kind = UPCIE_HOTPLUG_ADDED;
		snprintf(ev->driver, sizeof(ev->driver), "%s", driver);
	} else if (!strcmp(action, "unbind") || !strcmp(action, "remove")) {
		ev->kind = UPCIE_HOTPLUG_REMOVED;
	} else {
		return 0;
	}
	if (!slot || (strlen(slot) != PCI_BDF_LEN)) {
		memset(ev, 0, sizeof(*ev));
		return -EINVAL;
	}
	memcpy(ev->bdf, slot, PCI_BDF_LEN + 1);

	return 1;
}

/**
 * Read one message from the descriptor of upcie_hotplug_open()
 *
 * @return 1 for an event, filled into ev; 0 for a message that is no event of
 *         a PCI function or that the kernel did not send; -EAGAIN when none
 *         waits; -ENOBUFS when the socket dropped events, after which the
 *         caller compares what it serves with the functions in sysfs; another
 *         negative errno when reading failed
 */
static inline int
upcie_hotplug_read(int fd, struct upcie_hotplug_event *ev)
{
	char msg[UPCIE_HOTPLUG_MSG_NBYTES_MAX];
	struct sockaddr_nl from = {0};
	struct iovec iov = {.iov_base = msg, .iov_len = sizeof(msg)};
	struct msghdr hdr = {
		.msg_name = &from,
		.msg_namelen = sizeof(from),
		.msg_iov = &iov,
		.msg_iovlen = 1,
	};
	ssize_t n;

	n = recvmsg(fd, &hdr, MSG_DONTWAIT);
	if (n < 0) {
		return -errno;
	}
	// The kernel sends from port 0 to the group; anything else is a process
	if ((hdr.msg_namelen != sizeof(from)) || (from.nl_family != AF_NETLINK) || from.nl_pid ||
	    (hdr.msg_flags & MSG_TRUNC)) {
		memset(ev, 0, sizeof(*ev));
		return 0;
	}

	return upcie_hotplug_parse(msg, (size_t)n, ev) > 0 ? 1 : 0;
}

#endif // __UPCIE_HOTPLUG_H
