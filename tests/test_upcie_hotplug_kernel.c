// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The PCI hotplug events that the kernel sends when it unbinds a function and
 * binds it again
 *
 * Usage: test_upcie_hotplug_kernel <bdf> <driver>
 *
 * Run as root, with the function bound to a driver. The test unbinds the
 * function, binds the function to <driver>, vfio-pci or uio_pci_generic,
 * through driver_override, and requires upcie_hotplug_read() to return the
 * UPCIE_HOTPLUG_REMOVED and then the UPCIE_HOTPLUG_ADDED event of the function.
 */
#include <upcie/upcie.h>
#include <poll.h>

static int
sysfs_write(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0) {
		return -errno;
	}
	n = write(fd, text, strlen(text));
	if (n < 0) {
		n = -errno;
	}
	close(fd);

	return n < 0 ? (int)n : 0;
}

/**
 * Read events until an event of 'kind' for 'bdf' is read, or until no message
 * arrives for 5 seconds
 */
static int
await_event(int fd, uint32_t kind, const char *bdf, struct upcie_hotplug_event *ev)
{
	struct pollfd pfd = {.fd = fd, .events = POLLIN};

	for (;;) {
		int ret = poll(&pfd, 1, 5000);

		if (ret < 0) {
			return -errno;
		}
		if (!ret) {
			return -ETIMEDOUT;
		}
		while ((ret = upcie_hotplug_read(fd, ev)) >= 0) {
			if (ret == 1 && ev->kind == kind && !strcmp(ev->bdf, bdf)) {
				return 0;
			}
		}
		if (ret != -EAGAIN) {
			return ret;
		}
	}
}

int
main(int argc, char **argv)
{
	struct upcie_hotplug_event ev = {0};
	char unbind[PATH_MAX], override[PATH_MAX];
	int fd, err;

	if (argc != 3 || strlen(argv[1]) != PCI_BDF_LEN) {
		fprintf(stderr, "Usage: %s <bdf> <driver>\n", argv[0]);
		return 2;
	}
	snprintf(unbind, sizeof(unbind), "/sys/bus/pci/devices/%s/driver/unbind", argv[1]);
	snprintf(override, sizeof(override), "/sys/bus/pci/devices/%s/driver_override", argv[1]);

	fd = upcie_hotplug_open();
	if (fd < 0) {
		printf("# FAILED: upcie_hotplug_open(); err(%d)\n", fd);
		return 1;
	}

	err = sysfs_write(unbind, argv[1]);
	if (!err) {
		err = await_event(fd, UPCIE_HOTPLUG_REMOVED, argv[1], &ev);
	}
	if (err) {
		printf("# FAILED: the event of the unbind of %s; err(%d)\n", argv[1], err);
		goto out;
	}

	err = sysfs_write(override, argv[2]);
	if (!err) {
		err = sysfs_write("/sys/bus/pci/drivers_probe", argv[1]);
	}
	if (!err) {
		err = await_event(fd, UPCIE_HOTPLUG_ADDED, argv[1], &ev);
	}
	sysfs_write(override, "\n");
	if (!err && strcmp(ev.driver, argv[2])) {
		err = -EINVAL;
	}
	if (err) {
		printf("# FAILED: the event of the bind of %s to %s; err(%d) driver(%s)\n", argv[1],
		       argv[2], err, ev.driver);
		goto out;
	}

	printf("# PASSED: upcie_hotplug_read() returned the unbind of %s and its bind to %s\n",
	       argv[1], argv[2]);

out:
	close(fd);

	return err ? 1 : 0;
}
