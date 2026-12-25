// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * This program tests the functions of upcie_device.h that need no device
 *
 * A memfd contains the configuration space, and a second memfd a BAR, of a
 * function opened through uio. Opening a function needs a device and is not
 * tested here. For a vfio device, the tests use a memfd as the descriptor, and
 * the ioctl() defined below handles VFIO_DEVICE_GET_REGION_INFO on it.
 */
#include <upcie/upcie.h>
#include <stdarg.h>

#define ABSENT_BDF "0000:ff:1f.7"

static int g_vfio_fd = -1; ///< The memfd on which ioctl() handles VFIO_DEVICE_GET_REGION_INFO
static int g_vfio_calls;   ///< The number of VFIO_DEVICE_GET_REGION_INFO calls on g_vfio_fd

/**
 * This definition replaces the ioctl() of the C library in this program
 *
 * For VFIO_DEVICE_GET_REGION_INFO on g_vfio_fd, ioctl() fills the region info as vfio-pci does:
 * region 0 has no capabilities, and region 1 has a capability of 16 bytes. ioctl() passes every
 * other call to the kernel with syscall(SYS_ioctl).
 */
#ifdef __GLIBC__
int
ioctl(int fd, unsigned long request, ...)
#else
// musl declares the request as an int
int
ioctl(int fd, int request, ...)
#endif
{
	struct vfio_region_info *info;
	uint32_t caps_nbytes = 16;
	va_list ap;
	unsigned long arg;

	va_start(ap, request);
	arg = va_arg(ap, unsigned long);
	va_end(ap);

	if ((fd != g_vfio_fd) || ((unsigned long)request != VFIO_DEVICE_GET_REGION_INFO)) {
		return syscall(SYS_ioctl, fd, request, arg);
	}

	g_vfio_calls += 1;
	info = (struct vfio_region_info *)arg;
	if ((info->argsz < sizeof(*info)) || (info->index > 1)) {
		errno = EINVAL;
		return -1;
	}
	info->flags = VFIO_REGION_INFO_FLAG_READ;
	info->size = 4096;
	info->offset = 0;
	// For a region without capabilities, vfio-pci returns cap_offset as the caller wrote it
	if (info->index == 1) {
		info->flags |= VFIO_REGION_INFO_FLAG_CAPS;
		if (info->argsz < sizeof(*info) + caps_nbytes) {
			info->argsz = sizeof(*info) + caps_nbytes;
			info->cap_offset = 0;
		} else {
			memset(info + 1, 0xAB, caps_nbytes);
			info->cap_offset = sizeof(*info);
		}
	}

	return 0;
}

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

/**
 * Return whether dev is as upcie_device_init() leaves it
 */
static int
is_closed(const struct upcie_device *dev)
{
	struct upcie_device closed;

	memset(&closed, 0xA5, sizeof(closed));
	upcie_device_init(&closed);

	return !memcmp(dev, &closed, sizeof(closed));
}

/**
 * Fill dev as for a function opened through uio, with the configuration space
 * at config_offset in a memfd and BAR 2 mapped from a second memfd
 */
static int
fake_uio(struct upcie_device *dev, off_t config_offset)
{
	struct pci_func_bar *bar;

	upcie_device_init(dev);
	snprintf(dev->func.bdf, sizeof(dev->func.bdf), "%s", ABSENT_BDF);
	dev->backend = UPCIE_BACKEND_UIO;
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
	struct vfio_group group = {.fd = -1};
	struct upcie_device dev;
	int err;

	upcie_device_init(&dev);
	if (dev.backend || (dev.iommu_group != -1) || (dev.device_fd != -1) ||
	    (dev.config_fd != -1) || (dev.cdev.fd != -1) || (dev.func.bars[5].fd != -1) ||
	    (dev.func.bars[5].id != 5)) {
		printf("# FAILED: init\n");
		return -1;
	}
	upcie_device_close(&dev);

	memset(&dev, 0xA5, sizeof(dev));
	err = upcie_device_open_uio(&dev, ABSENT_BDF);
	if ((err >= 0) || !is_closed(&dev)) {
		printf("# FAILED: uio open of an absent function; err(%d) bdf(%s)\n", err,
		       dev.func.bdf);
		return -1;
	}
	memset(&dev, 0xA5, sizeof(dev));
	err = upcie_device_open_vfio_type1(&dev, ABSENT_BDF, &group);
	if ((err >= 0) || !is_closed(&dev)) {
		printf("# FAILED: type1 open of an absent function; err(%d) bdf(%s)\n", err,
		       dev.func.bdf);
		return -1;
	}
	memset(&dev, 0xA5, sizeof(dev));
	err = upcie_device_open_vfio_cdev(&dev, ABSENT_BDF, NULL);
	if ((err >= 0) || !is_closed(&dev)) {
		printf("# FAILED: cdev open of an absent function; err(%d) bdf(%s)\n", err,
		       dev.func.bdf);
		return -1;
	}
	memset(&dev, 0xA5, sizeof(dev));
	err = upcie_device_open_vfio_cdev(&dev, "not a bdf", NULL);
	if ((err != -EINVAL) || !is_closed(&dev)) {
		printf("# FAILED: open of a malformed BDF; err(%d)\n", err);
		return -1;
	}
	{
		char path[300];

		memset(path, 'x', sizeof(path) - 1);
		path[0] = '/';
		path[sizeof(path) - 1] = '\0';
		memset(&dev, 0xA5, sizeof(dev));
		err = upcie_device_open_vfio_cdev(&dev, path, NULL);
		if ((err != -ENAMETOOLONG) || !is_closed(&dev)) {
			printf("# FAILED: open of a cdev path longer than 255 bytes; err(%d)\n",
			       err);
			return -1;
		}
	}

	return 0;
}

/**
 * pci_func_driver() returns an empty name for a function that does not exist,
 * and upcie_device_open_bdf() returns -ENODEV for it
 */
static int
test_an_absent_function_has_no_driver(void)
{
	struct iommufd iommufd = {0};
	struct vfio_group group = {0};
	struct upcie_device dev;
	char name[32] = "x";
	int err;

	if (pci_func_driver(ABSENT_BDF, name, sizeof(name)) || name[0]) {
		printf("# FAILED: the driver of an absent function(%s)\n", name);
		return -1;
	}
	memset(&dev, 0xA5, sizeof(dev));
	err = upcie_device_open_bdf(&dev, ABSENT_BDF, &iommufd, &group);
	if ((err != -ENODEV) || !is_closed(&dev)) {
		printf("# FAILED: open_bdf of an absent function; err(%d)\n", err);
		return -1;
	}

	return 0;
}

/**
 * upcie_device_open_bdf() returns -EBUSY for a function bound to a driver other than vfio-pci or
 * uio_pci_generic, and upcie_device_open_vfio_cdev() returns -ENOENT for it; when sysfs lists no
 * such function, the test checks nothing and passes
 */
static int
test_a_function_of_another_driver_is_busy(void)
{
	struct iommufd iommufd = {0};
	struct vfio_group group = {0};
	struct upcie_device dev;
	struct dirent *entry;
	char driver[32], bdf[PCI_BDF_LEN + 1];
	DIR *dir;
	int err;

	dir = opendir("/sys/bus/pci/devices");
	while (dir && (entry = readdir(dir))) {
		if ((entry->d_name[0] == '.') || (strlen(entry->d_name) >= sizeof(bdf)) ||
		    pci_func_driver(entry->d_name, driver, sizeof(driver)) || !driver[0] ||
		    !strcmp(driver, "vfio-pci") || !strcmp(driver, "uio_pci_generic")) {
			continue;
		}
		if (strchr(driver, '/')) {
			printf("# FAILED: pci_func_driver() of %s returned a path: %s\n",
			       entry->d_name, driver);
			closedir(dir);
			return -1;
		}
		memcpy(bdf, entry->d_name, strlen(entry->d_name) + 1);
		closedir(dir);
		err = upcie_device_open_bdf(&dev, bdf, &iommufd, &group);
		if ((err != -EBUSY) || dev.backend || (dev.config_fd != -1)) {
			printf("# FAILED: open_bdf of %s on %s; err(%d)\n", bdf, driver, err);
			return -1;
		}
		err = upcie_device_open_vfio_cdev(&dev, bdf, NULL);
		if ((err != -ENOENT) || dev.func.bdf[0] || (dev.iommu_group != -1)) {
			printf("# FAILED: open_vfio_cdev of %s on %s; err(%d) bdf(%s) group(%d)\n",
			       bdf, driver, err, dev.func.bdf, dev.iommu_group);
			return -1;
		}
		return 0;
	}
	if (dir) {
		closedir(dir);
	}
	printf("# no function is bound to a driver other than vfio-pci or uio_pci_generic\n");

	return 0;
}

/**
 * upcie_device_open_vfio_cdev() returns -ENAMETOOLONG for a device cdev path of 256 bytes, and
 * another error for a path of 255 bytes
 */
static int
test_a_cdev_path_of_256_bytes_is_too_long(void)
{
	struct upcie_device dev;
	char path[257];
	int err;

	memset(path, 'a', sizeof(path));
	path[0] = '/';
	path[256] = '\0';
	err = upcie_device_open_vfio_cdev(&dev, path, NULL);
	if (err != -ENAMETOOLONG) {
		printf("# FAILED: a path of 256 bytes; err(%d)\n", err);
		return -1;
	}
	path[255] = '\0';
	err = upcie_device_open_vfio_cdev(&dev, path, NULL);
	if ((err == -ENAMETOOLONG) || !err) {
		printf("# FAILED: a path of 255 bytes; err(%d)\n", err);
		return -1;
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
		printf("# FAILED: PCI_COMMAND is not at config_offset in config_fd\n");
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
	n = upcie_device_region_info(&dev, &ri, sizeof(ri) - 1, &fd);
	if ((n != -EINVAL) || (fd != -1)) {
		printf("# FAILED: region_info with info_nbytes below sizeof(ri); n(%d)\n", n);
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
	n = upcie_device_region_export(&dev, 2, 0, 4096);
	if (n != -EOPNOTSUPP) {
		printf("# FAILED: region_export through uio; n(%d)\n", n);
		goto out;
	}

	upcie_device_close(&dev);
	if (is_open(config_fd) || is_open(bar_fd) || dev.backend || dev.func.bars[2].region) {
		printf("# FAILED: config(%d) bar(%d) are open after close\n", is_open(config_fd),
		       is_open(bar_fd));
		return -1;
	}
	return 0;
out:
	upcie_device_close(&dev);
	return ret;
}

/**
 * upcie_device_close() of a vfio handle unmaps the BARs and closes device_fd
 */
static int
test_vfio_close_unmaps_and_closes(void)
{
	struct upcie_device dev;
	struct pci_func_bar *bar;
	unsigned char vec;
	void *region;
	int fd, err;

	upcie_device_init(&dev);
	dev.backend = UPCIE_BACKEND_VFIO_TYPE1;
	dev.device_fd = memfd_create("vfio", MFD_CLOEXEC);
	if ((dev.device_fd < 0) || ftruncate(dev.device_fd, 4096)) {
		printf("# FAILED: memfd; errno(%d)\n", errno);
		return -1;
	}
	fd = dev.device_fd;

	// Set BAR 0 as upcie_device_bar_map() sets it: mapped from device_fd, with bar->fd -1
	bar = &dev.func.bars[0];
	region = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (region == MAP_FAILED) {
		printf("# FAILED: mmap(); errno(%d)\n", errno);
		close(fd);
		return -1;
	}
	bar->region = region;
	bar->size = 4096;

	upcie_device_close(&dev);

	errno = 0;
	err = mincore(region, 4096, &vec);
	if ((err != -1) || (errno != ENOMEM)) {
		printf("# FAILED: BAR 0 is mapped after close; mincore(%d) errno(%d)\n", err,
		       errno);
		return -1;
	}
	if (is_open(fd)) {
		printf("# FAILED: device_fd is open after close\n");
		return -1;
	}
	if (dev.backend || (dev.device_fd != -1) || dev.func.bars[0].region) {
		printf("# FAILED: backend, device_fd or BAR 0 is set after close\n");
		return -1;
	}

	return 0;
}

/**
 * Each byte that upcie_device_region_info() returns as filled is a byte that vfio wrote or a zero,
 * never a byte that was in the buffer of the caller before the call
 */
static int
test_vfio_region_info_reports_what_was_written(void)
{
	struct upcie_device dev;
	uint8_t buf[sizeof(struct vfio_region_info) + 64];
	struct vfio_region_info *ri = (struct vfio_region_info *)buf;
	size_t caps_at = sizeof(*ri);
	int ret = -1, n, fd;

	upcie_device_init(&dev);
	dev.backend = UPCIE_BACKEND_VFIO_TYPE1;
	dev.device_fd = memfd_create("vfio", MFD_CLOEXEC);
	if (dev.device_fd < 0) {
		goto out;
	}
	g_vfio_fd = dev.device_fd;

	memset(buf, 0x5A, sizeof(buf));
	ri->index = 0;
	n = upcie_device_region_info(&dev, ri, sizeof(*ri) - 1, &fd);
	if ((n != -EINVAL) || (fd != -1) || g_vfio_calls || (buf[0] != 0x5A)) {
		printf("# FAILED: info_nbytes below sizeof(*ri); n(%d) calls(%d)\n", n,
		       g_vfio_calls);
		goto out;
	}

	n = upcie_device_region_info(&dev, ri, sizeof(buf), &fd);
	if ((n != (int)sizeof(*ri)) || (fd != dev.device_fd) || (ri->size != 4096) ||
	    (ri->argsz != (uint32_t)n)) {
		printf("# FAILED: region 0 without capabilities; n(%d) argsz(%u)\n", n, ri->argsz);
		goto out;
	}

	memset(buf, 0x5A, sizeof(buf));
	ri->index = 1;
	n = upcie_device_region_info(&dev, ri, sizeof(*ri) + 8, &fd);
	if ((n != (int)sizeof(*ri)) || !(ri->flags & VFIO_REGION_INFO_FLAG_CAPS) ||
	    (ri->argsz != sizeof(*ri) + 16)) {
		printf("# FAILED: region 1 with info_nbytes too small for its capabilities; n(%d)\n",
		       n);
		goto out;
	}

	memset(buf, 0x5A, sizeof(buf));
	ri->index = 1;
	n = upcie_device_region_info(&dev, ri, sizeof(buf), &fd);
	if ((n != (int)sizeof(buf)) || (ri->cap_offset != caps_at) || (buf[caps_at] != 0xAB) ||
	    (buf[caps_at + 15] != 0xAB)) {
		printf("# FAILED: region 1 with its capabilities; n(%d)\n", n);
		goto out;
	}
	for (size_t i = caps_at + 16; i < sizeof(buf); ++i) {
		if (buf[i]) {
			printf("# FAILED: byte %zu past the capabilities is 0x%02x\n", i, buf[i]);
			goto out;
		}
	}
	ret = 0;

out:
	g_vfio_fd = -1;
	if (dev.device_fd >= 0) {
		close(dev.device_fd);
	}
	return ret;
}

/**
 * upcie_device_present() returns 0 for a function whose class code and revision
 * ID read as all ones, and upcie_device_irq_eventfd() returns -ENOTSUP for a
 * device that is not open through vfio-pci
 */
static int
test_presence_and_interrupts(void)
{
	struct upcie_device dev;
	uint32_t class_rev = 0x01080200;
	uint16_t vendor_id = 0xFFFF;
	int ret = -1, err;

	if (fake_uio(&dev, 0)) {
		goto out;
	}
	// upcie_device_present() does not read the vendor ID, which vfio-pci
	// returns from a copy
	if (upcie_device_config_write(&dev, PCI_CLASS_REVISION, &class_rev, sizeof(class_rev)) ||
	    upcie_device_config_write(&dev, PCI_VENDOR_ID, &vendor_id, sizeof(vendor_id)) ||
	    (upcie_device_present(&dev) != 1)) {
		printf("# FAILED: upcie_device_present() of a function with a class code\n");
		goto out;
	}
	class_rev = 0xFFFFFFFF;
	if (upcie_device_config_write(&dev, PCI_CLASS_REVISION, &class_rev, sizeof(class_rev)) ||
	    (upcie_device_present(&dev) != 0)) {
		printf("# FAILED: upcie_device_present() of a function reading all ones\n");
		goto out;
	}
	if (ftruncate(dev.config_fd, 1) || (upcie_device_present(&dev) != -EIO)) {
		printf("# FAILED: upcie_device_present() with a short configuration read\n");
		goto out;
	}
	err = upcie_device_irq_eventfd(&dev, VFIO_PCI_REQ_IRQ_INDEX);
	if ((err != -ENOTSUP) ||
	    (upcie_device_irq_disable(&dev, VFIO_PCI_REQ_IRQ_INDEX) != -ENOTSUP)) {
		printf("# FAILED: the request interrupt of a uio device\n");
		goto out;
	}
	dev.backend = 0;
	if (upcie_device_irq_eventfd(&dev, VFIO_PCI_ERR_IRQ_INDEX) != -ENOTSUP) {
		printf("# FAILED: the error interrupt of a device that is not open\n");
		goto out;
	}
	// The ioctls fail with ENOTTY on the memfd that fake_uio() created
	dev.backend = UPCIE_BACKEND_VFIO_CDEV;
	dev.device_fd = dev.config_fd;
	err = upcie_device_irq_eventfd(&dev, VFIO_PCI_REQ_IRQ_INDEX);
	if ((err != -ENOTTY) ||
	    (upcie_device_irq_disable(&dev, VFIO_PCI_REQ_IRQ_INDEX) != -ENOTTY)) {
		printf("# FAILED: a descriptor that is not of a vfio device; err(%d)\n", err);
		dev.device_fd = -1;
		goto out;
	}
	dev.device_fd = -1;
	dev.backend = UPCIE_BACKEND_UIO;
	ret = 0;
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
		{"an_absent_function_has_no_driver", test_an_absent_function_has_no_driver},
		{"a_function_of_another_driver_is_busy",
		 test_a_function_of_another_driver_is_busy},
		{"a_cdev_path_of_256_bytes_is_too_long",
		 test_a_cdev_path_of_256_bytes_is_too_long},
		{"config_space", test_config_space},
		{"uio_is_described_as_vfio", test_uio_is_described_as_vfio},
		{"vfio_close_unmaps_and_closes", test_vfio_close_unmaps_and_closes},
		{"vfio_region_info_reports_what_was_written",
		 test_vfio_region_info_reports_what_was_written},
		{"presence_and_interrupts", test_presence_and_interrupts},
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
