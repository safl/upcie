// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The operations of upcie_device.h that need no device
 *
 * A memfd stands in for the configuration space and for a BAR of a function
 * reached through uio. Opening a function, and everything that goes through a
 * vfio device descriptor, needs one and is not tested here.
 */
#include <upcie/upcie.h>

#define ABSENT_BDF "0000:ff:1f.7"

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

/**
 * A handle as uio would leave it: config at config_offset in a memfd, and
 * BAR 2 mapped from another memfd
 */
static int
fake_uio(struct upcie_device *dev, off_t config_offset)
{
	struct pci_func_bar *bar;

	upcie_device_init(dev);
	snprintf(dev->func.bdf, sizeof(dev->func.bdf), "%s", ABSENT_BDF);
	dev->backend = UPCIE_IPC_BACKEND_UIO;
	dev->config_offset = config_offset;
	dev->config_fd = memfd_create("config", MFD_CLOEXEC);
	if ((dev->config_fd < 0) || ftruncate(dev->config_fd, config_offset + 256)) {
		return -1;
	}

	bar = &dev->func.bars[2];
	bar->fd = memfd_create("bar2", MFD_CLOEXEC);
	if ((bar->fd < 0) || ftruncate(bar->fd, 8192)) {
		return -1;
	}
	bar->size = 8192;
	bar->region = mmap(NULL, bar->size, PROT_READ | PROT_WRITE, MAP_SHARED, bar->fd, 0);

	return (bar->region == MAP_FAILED) ? -1 : 0;
}

static int
test_a_closed_handle(void)
{
	struct upcie_device dev;
	int err;

	upcie_device_init(&dev);
	if (dev.backend || (dev.device_fd != -1) || (dev.config_fd != -1) || (dev.cdev.fd != -1) ||
	    (dev.func.bars[5].fd != -1) || (dev.func.bars[5].id != 5)) {
		printf("# FAILED: init\n");
		return -1;
	}
	upcie_device_close(&dev);

	err = upcie_device_open_uio(&dev, ABSENT_BDF);
	if ((err >= 0) || dev.backend || (dev.config_fd != -1)) {
		printf("# FAILED: open of an absent function; err(%d)\n", err);
		return -1;
	}
	err = upcie_device_open_vfio_cdev(&dev, "not a bdf", NULL);
	if ((err != -EINVAL) || dev.backend || (dev.cdev.fd != -1)) {
		printf("# FAILED: open of a malformed BDF; err(%d)\n", err);
		return -1;
	}
	{
		char path[300];

		memset(path, 'x', sizeof(path) - 1);
		path[0] = '/';
		path[sizeof(path) - 1] = '\0';
		err = upcie_device_open_vfio_cdev(&dev, path, NULL);
		if ((err != -ENAMETOOLONG) || dev.backend || (dev.cdev.fd != -1)) {
			printf("# FAILED: open of a cdev path longer than 255 bytes; err(%d)\n",
			       err);
			return -1;
		}
	}

	return 0;
}

/**
 * The driver a function is bound to picks the open; the function does not
 * exist, so an open that is reached fails in pci_func_open() with -ENOENT
 */
static int
test_open_func_dispatches_by_driver(void)
{
	struct iommufd iommufd = {0};
	struct vfio_group group = {0};
	struct upcie_device dev;
	struct pci_func func = {0};
	char name[32] = "x";
	struct {
		const char *driver;
		struct iommufd *iommufd;
		struct vfio_group *group;
		int want;
	} cases[] = {
		{"", &iommufd, &group, -ENODEV},          {"nvme", &iommufd, &group, -EBUSY},
		{"vfio-pci", NULL, NULL, -EINVAL},        {"vfio-pci", &iommufd, NULL, -EINVAL},
		{"vfio-pci", NULL, &group, -ENOENT},      {"vfio-pci", &iommufd, &group, -ENOENT},
		{"uio_pci_generic", NULL, NULL, -ENOENT},
	};

	if (pci_func_driver(ABSENT_BDF, name, sizeof(name)) || name[0]) {
		printf("# FAILED: the driver of an absent function(%s)\n", name);
		return -1;
	}
	snprintf(func.bdf, sizeof(func.bdf), "%s", ABSENT_BDF);
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err;

		snprintf(func.driver, sizeof(func.driver), "%s", cases[i].driver);
		err = upcie_device_open_func(&dev, &func, cases[i].iommufd, cases[i].group);
		if ((err != cases[i].want) || dev.backend || (dev.config_fd != -1)) {
			printf("# FAILED: driver(%s) iommufd(%d) group(%d); err(%d) want(%d)\n",
			       cases[i].driver, !!cases[i].iommufd, !!cases[i].group, err,
			       cases[i].want);
			return -1;
		}
	}

	return 0;
}

static int
test_config_space(void)
{
	struct upcie_device dev;
	uint16_t cmd = PCI_COMMAND_MEMORY, got = 0;
	uint8_t raw[2];
	int ret = -1, err;

	if (fake_uio(&dev, 4096)) {
		goto out;
	}
	if (upcie_device_config_write(&dev, PCI_COMMAND, &cmd, sizeof(cmd)) ||
	    upcie_device_bus_master_set(&dev, 1) ||
	    upcie_device_config_read(&dev, PCI_COMMAND, &got, sizeof(got)) ||
	    (got != (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER))) {
		printf("# FAILED: bus master set; cmd(0x%x)\n", got);
		goto out;
	}
	// The configuration space starts at config_offset in config_fd
	if ((pread(dev.config_fd, raw, sizeof(raw), 4096 + PCI_COMMAND) != sizeof(raw)) ||
	    (raw[0] != (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER))) {
		printf("# FAILED: config_offset not honoured\n");
		goto out;
	}
	if (upcie_device_bus_master_set(&dev, 0) ||
	    upcie_device_config_read(&dev, PCI_COMMAND, &got, sizeof(got)) ||
	    (got != PCI_COMMAND_MEMORY)) {
		printf("# FAILED: bus master clear; cmd(0x%x)\n", got);
		goto out;
	}
	err = upcie_device_config_read(&dev, 255, &got, sizeof(got));
	if (err != -EIO) {
		printf("# FAILED: a read past the end; err(%d)\n", err);
		goto out;
	}
	err = upcie_device_reset(&dev);
	if (err != -ENOSYS) {
		printf("# FAILED: reset of an absent function; err(%d)\n", err);
		goto out;
	}
	ret = 0;
out:
	upcie_device_close(&dev);
	return ret;
}

static int
test_uio_is_described_as_vfio(void)
{
	struct upcie_device dev;
	struct vfio_device_info info;
	struct vfio_region_info ri;
	int ret = -1, n, fd, config_fd, bar_fd;

	if (fake_uio(&dev, 0)) {
		goto out;
	}
	config_fd = dev.config_fd;
	bar_fd = dev.func.bars[2].fd;

	if (upcie_device_info(&dev, &info) || (info.flags != VFIO_DEVICE_FLAGS_PCI) ||
	    (info.num_regions != VFIO_PCI_NUM_REGIONS) || info.num_irqs) {
		printf("# FAILED: info\n");
		goto out;
	}

	memset(&ri, 0, sizeof(ri));
	ri.index = 2;
	n = upcie_device_region_info(&dev, &ri, sizeof(ri), &fd);
	if ((n != (int)sizeof(ri)) || (ri.index != 2) || (ri.size != 8192) || ri.offset ||
	    (ri.flags != (VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
			  VFIO_REGION_INFO_FLAG_MMAP)) ||
	    (fd != bar_fd)) {
		printf("# FAILED: region_info of BAR 2; n(%d) fd(%d)\n", n, fd);
		goto out;
	}
	for (uint32_t index = 0; index < 8; ++index) {
		if (index == 2) {
			continue;
		}
		ri.index = index;
		n = upcie_device_region_info(&dev, &ri, sizeof(ri), &fd);
		if ((n != -EINVAL) || (fd != -1)) {
			printf("# FAILED: region_info(%u); n(%d)\n", index, n);
			goto out;
		}
	}

	if ((upcie_device_bar_map(&dev, PCI_NBARS) != -EINVAL) || upcie_device_bar_map(&dev, 2)) {
		printf("# FAILED: bar_map\n");
		goto out;
	}

	upcie_device_close(&dev);
	if (is_open(config_fd) || is_open(bar_fd) || dev.backend || dev.func.bars[2].region) {
		printf("# FAILED: close left config(%d) bar(%d) open\n", is_open(config_fd),
		       is_open(bar_fd));
		return -1;
	}
	return 0;
out:
	upcie_device_close(&dev);
	return ret;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"a_closed_handle", test_a_closed_handle},
		{"open_func_dispatches_by_driver", test_open_func_dispatches_by_driver},
		{"config_space", test_config_space},
		{"uio_is_described_as_vfio", test_uio_is_described_as_vfio},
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
