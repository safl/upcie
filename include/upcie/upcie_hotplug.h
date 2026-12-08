// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * PCI hotplug events of the functions a device server can serve
 *
 * The kernel sends a message on its uevent netlink socket for each PCI function
 * that it binds to a driver, unbinds, adds or removes. A device server opens
 * the socket with upcie_hotplug_open(), polls the descriptor in its own loop,
 * since uPCIe starts no thread, and reads each event with upcie_hotplug_read().
 * An event is UPCIE_HOTPLUG_ADDED when the kernel binds a function to vfio-pci
 * or uio_pci_generic, after which the server opens the function with
 * upcie_device_open_bdf() and serves it, and UPCIE_HOTPLUG_REMOVED when the
 * kernel unbinds or removes a function, after which a server that serves the
 * function stops serving it. Any user may open and read the socket. A process
 * with CAP_NET_ADMIN can send a message to the socket, so upcie_hotplug_read()
 * returns 0 for a message whose sender is not the kernel, port ID 0.
 *
 * While a server has a function open through vfio-pci, the kernel's unbind
 * or removal of the function waits until the server closes it, and the kernel
 * sends the UPCIE_HOTPLUG_REMOVED event only after that close. Such a server
 * polls the eventfd of upcie_device_irq_eventfd() with VFIO_PCI_REQ_IRQ_INDEX,
 * which vfio-pci signals when the kernel is about to unbind or remove the
 * function, and closes the function when the eventfd is signalled.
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
 * The size in bytes of the largest uevent that the kernel sends: a header
 * "ACTION@DEVPATH" with a DEVPATH of up to PATH_MAX bytes, followed by an
 * environment of up to UEVENT_BUFFER_SIZE (2048) bytes
 */
#define UPCIE_HOTPLUG_MSG_NBYTES_MAX (32 + 4096 + 2048)

struct upcie_hotplug_event {
	uint32_t kind;   ///< UPCIE_HOTPLUG_ADDED or UPCIE_HOTPLUG_REMOVED
	char bdf[16];    ///< The function, as "0000:01:00.0"
	char driver[32]; ///< For UPCIE_HOTPLUG_ADDED, the driver of the function
};

/**
 * Open the kernel's uevent netlink socket, non-blocking
 *
 * @return The socket descriptor, which the caller polls for POLLIN and closes,
 *         or a negative errno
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
 *         that is not such an event, such as a message of another subsystem or
 *         of a bind to another driver; -EINVAL for a PCI event whose
 *         PCI_SLOT_NAME is missing or is not a BDF as the kernel prints it,
 *         such as 0000:01:00.0
 */
static inline int
upcie_hotplug_parse(const char *msg, size_t nbytes, struct upcie_hotplug_event *ev)
{
	const char *action = NULL, *subsystem = NULL, *slot = NULL, *driver = NULL;
	char text[PCI_BDF_LEN + 1];
	struct pci_addr addr;
	size_t at = 0;

	memset(ev, 0, sizeof(*ev));
	// The kernel's header "ACTION@DEVPATH" contains an '@' and ends with a
	// NUL; the header of a message from udev is "libudev", without an '@'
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
	if (!slot || (strlen(slot) != PCI_BDF_LEN) || pci_addr_from_text(slot, &addr) ||
	    pci_addr_to_text(&addr, text) || strcmp(text, slot)) {
		memset(ev, 0, sizeof(*ev));
		return -EINVAL;
	}
	memcpy(ev->bdf, slot, PCI_BDF_LEN + 1);

	return 1;
}

/**
 * Read one message from the descriptor of upcie_hotplug_open()
 *
 * @return 1 for an event, filled into ev; 0 for a message that is not an
 *         event of a PCI function or that the kernel did not send; -EAGAIN
 *         when no message is queued; -ENOBUFS when the kernel discarded
 *         messages because the receive buffer of the socket was full, after
 *         which the caller compares the functions that it serves with the
 *         functions in sysfs; another negative errno when recvmsg() failed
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
	// The kernel sends from port ID 0; another port ID is that of a process
	if ((hdr.msg_namelen != sizeof(from)) || (from.nl_family != AF_NETLINK) || from.nl_pid ||
	    (hdr.msg_flags & MSG_TRUNC)) {
		memset(ev, 0, sizeof(*ev));
		return 0;
	}

	return upcie_hotplug_parse(msg, (size_t)n, ev) > 0 ? 1 : 0;
}

#endif // __UPCIE_HOTPLUG_H
