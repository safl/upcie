// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A PCIe function opened through one of the kernel's user-space drivers
 *
 * A device server uses one struct upcie_device for each device that it serves,
 * and may embed the struct in a struct of its own. struct upcie_device contains
 * the identity and the BARs of the function, in a struct pci_func, and the
 * kernel interface through which the function was opened: vfio-pci through a
 * device cdev bound to an iommufd, vfio-pci through a type1 group, or
 * uio_pci_generic through sysfs. The functions of this header map a BAR,
 * describe a region as VFIO_DEVICE_GET_REGION_INFO does, read and write the
 * configuration space, set and clear Bus Master Enable, and reset the
 * function; a device server needs these for any kind of device.
 *
 * The caller opens and closes the iommufd, the type1 container and the group,
 * since more than one device can use them.
 *
 * @file upcie_device.h
 * @version 0.13.1
 */

#ifndef __UPCIE_DEVICE_H
#define __UPCIE_DEVICE_H

/**
 * The kernel interface through which a device is opened
 */
enum upcie_backend {
	/** vfio-pci, through its device file and an iommufd */
	UPCIE_BACKEND_VFIO_CDEV = 1,
	/** vfio-pci, through its group and a type1 container */
	UPCIE_BACKEND_VFIO_TYPE1 = 2,
	/** uio_pci_generic, with sysfs for the BARs */
	UPCIE_BACKEND_UIO = 3,
};

struct upcie_device {
	struct pci_func func;    ///< The function's identity and its BARs
	int iommu_group;         ///< The IOMMU group of the function; -1 when there is none
	uint8_t backend;         ///< An enum upcie_backend, 0 when not open
	int device_fd;           ///< vfio: the device's descriptor; -1 otherwise
	int config_fd;           ///< The descriptor of the configuration space
	off_t config_offset;     ///< The offset of the configuration space in config_fd
	struct vfio_cdev cdev;   ///< vfio cdev: the device cdev, bound to the iommufd
	struct iommufd *iommufd; ///< vfio cdev: the iommufd the device is attached to
	int attached;            ///< vfio cdev: whether the device is attached to the IOAS
};

static inline void
upcie_device_init(struct upcie_device *dev)
{
	memset(dev, 0, sizeof(*dev));
	dev->iommu_group = -1;
	dev->device_fd = -1;
	dev->config_fd = -1;
	dev->cdev.fd = -1;
	for (int id = 0; id < PCI_NBARS; ++id) {
		dev->func.bars[id].id = id;
		dev->func.bars[id].fd = -1;
	}
}

/**
 * Unmap the BARs, detach and close the device; the handle can be opened again
 */
static inline void
upcie_device_close(struct upcie_device *dev)
{
	for (int id = 0; id < PCI_NBARS; ++id) {
		struct pci_func_bar *bar = &dev->func.bars[id];

		if (bar->region && (dev->backend != UPCIE_BACKEND_UIO)) {
			// The BAR is mapped from device_fd, which pci_bar_unmap() must not close
			munmap(bar->region, bar->size);
			bar->region = NULL;
			bar->fd = -1;
		}
	}
	pci_func_close(&dev->func);

	switch (dev->backend) {
	case UPCIE_BACKEND_VFIO_CDEV:
		if (dev->attached) {
			iommufd_detach(&dev->cdev);
		}
		vfio_cdev_close(&dev->cdev);
		break;
	case UPCIE_BACKEND_VFIO_TYPE1:
		close(dev->device_fd);
		break;
	case UPCIE_BACKEND_UIO:
		close(dev->config_fd);
		break;
	default:
		break;
	}
	upcie_device_init(dev);
}

/**
 * Fill func, and the IOMMU group, of the function at bdf; on error, close the
 * handle
 */
static inline int
upcie_device_func_open(struct upcie_device *dev, const char *bdf)
{
	int err = pci_func_open(bdf, &dev->func);

	if (err) {
		upcie_device_init(dev);
		return err;
	}
	if (vfio_device_get_iommu_group_id(dev->func.bdf, &dev->iommu_group)) {
		dev->iommu_group = -1;
	}
	return 0;
}

static inline int
upcie_device_vfio_config(struct upcie_device *dev)
{
	struct vfio_region_info config = {.argsz = sizeof(config)};

	config.index = VFIO_PCI_CONFIG_REGION_INDEX;
	if (vfio_device_get_region_info(dev->device_fd, &config) < 0) {
		return -errno;
	}
	dev->config_fd = dev->device_fd;
	dev->config_offset = (off_t)config.offset;

	return 0;
}

/**
 * Open a function bound to uio_pci_generic, through sysfs
 *
 * @return 0 on success, negative errno on error, with the handle closed
 */
static inline int
upcie_device_open_uio(struct upcie_device *dev, const char *bdf)
{
	char path[256];
	int err;

	upcie_device_init(dev);
	err = upcie_device_func_open(dev, bdf);
	if (err) {
		return err;
	}
	dev->backend = UPCIE_BACKEND_UIO;
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/config", dev->func.bdf);
	dev->config_fd = open(path, O_RDWR | O_CLOEXEC);
	if (dev->config_fd < 0) {
		err = -errno;
		upcie_device_close(dev);
		return err;
	}

	return 0;
}

/**
 * Write the path of the vfio device cdev of the function at bdf to path, from
 * the vfio-dev directory of the function in sysfs
 *
 * @return 0 on success; -ENOENT when sysfs lists no device cdev for the
 *         function, or when sysfs lists one and /dev/vfio/devices has no file
 *         of that name, as on a kernel built without CONFIG_VFIO_DEVICE_CDEV;
 *         other negative errno on failure
 */
static inline int
upcie_device_vfio_cdev_path(const char *bdf, char *path, size_t nbytes)
{
	struct dirent *ent;
	char dir_path[256];
	DIR *dir;
	int err = -ENOENT;

	snprintf(dir_path, sizeof(dir_path), "/sys/bus/pci/devices/%s/vfio-dev", bdf);
	dir = opendir(dir_path);
	if (!dir) {
		return -errno;
	}
	while ((ent = readdir(dir))) {
		if (!strncmp(ent->d_name, "vfio", 4)) {
			snprintf(path, nbytes, "/dev/vfio/devices/%.*s", 64, ent->d_name);
			err = 0;
			break;
		}
	}
	closedir(dir);
	if (!err && access(path, F_OK)) {
		err = -ENOENT;
	}

	return err;
}

/**
 * Write the address of the function of the device cdev at path to bdf, from
 * the device link of the cdev in /sys/class/vfio-dev
 */
static inline int
upcie_device_vfio_cdev_bdf(const char *path, char *bdf, size_t nbytes)
{
	const char *name = strrchr(path, '/');
	char link[256], target[256];
	ssize_t len;

	snprintf(link, sizeof(link), "/sys/class/vfio-dev/%.64s/device", name ? name + 1 : path);
	len = readlink(link, target, sizeof(target) - 1);
	if (len < 0) {
		return -errno;
	}
	target[len] = '\0';
	name = strrchr(target, '/');
	snprintf(bdf, nbytes, "%.*s", PCI_BDF_LEN, name ? name + 1 : target);

	return 0;
}

/**
 * Open a function bound to vfio-pci through its device cdev, and attach it to
 * the iommufd's IOAS
 *
 * @param dev     The handle to fill
 * @param bdf     The function's address, or the path of its device cdev, as
 *                /dev/vfio/devices/vfio3
 * @param iommufd The iommufd whose IOAS the function is attached to
 *
 * @return 0 on success, negative errno on error, with the handle closed;
 *         -ENAMETOOLONG for a path of 256 bytes or more
 */
static inline int
upcie_device_open_vfio_cdev(struct upcie_device *dev, const char *bdf, struct iommufd *iommufd)
{
	char path[256] = {0}, addr[PCI_BDF_LEN + 1];
	int err = 0;

	upcie_device_init(dev);
	if (bdf[0] == '/') {
		size_t len = strlen(bdf);

		if (len >= sizeof(path)) {
			err = -ENAMETOOLONG;
		} else {
			memcpy(path, bdf, len + 1);
			err = upcie_device_vfio_cdev_bdf(path, addr, sizeof(addr));
			bdf = addr;
		}
	}
	if (!err) {
		err = upcie_device_func_open(dev, bdf);
	}
	if (!err && (path[0] != '/')) {
		err = upcie_device_vfio_cdev_path(dev->func.bdf, path, sizeof(path));
	}
	if (!err) {
		err = vfio_cdev_open(path, &dev->cdev);
	}
	if (err) {
		upcie_device_init(dev);
		return err;
	}
	dev->backend = UPCIE_BACKEND_VFIO_CDEV;
	dev->device_fd = dev->cdev.fd;
	dev->iommufd = iommufd;

	err = iommufd_bind(iommufd, &dev->cdev);
	if (!err) {
		err = iommufd_attach(iommufd, &dev->cdev);
		dev->attached = !err;
	}
	if (!err) {
		err = upcie_device_vfio_config(dev);
	}
	if (err) {
		upcie_device_close(dev);
	}

	return err;
}

/**
 * Open a function bound to vfio-pci through its type1 group, which the caller
 * opened and set a container and an IOMMU on
 *
 * @return 0 on success, negative errno on error, with the handle closed
 */
static inline int
upcie_device_open_vfio_type1(struct upcie_device *dev, const char *bdf, struct vfio_group *group)
{
	int err;

	upcie_device_init(dev);
	err = upcie_device_func_open(dev, bdf);
	if (err) {
		return err;
	}
	dev->device_fd = vfio_group_get_device_fd(group, dev->func.bdf);
	if (dev->device_fd < 0) {
		err = -errno;
		upcie_device_init(dev);
		return err;
	}
	dev->backend = UPCIE_BACKEND_VFIO_TYPE1;
	err = upcie_device_vfio_config(dev);
	if (err) {
		upcie_device_close(dev);
	}

	return err;
}

/**
 * Open a function through the kernel interface of the driver it is bound to
 *
 * For a function bound to vfio-pci, upcie_device_open_bdf() calls
 * upcie_device_open_vfio_cdev() when iommufd is not NULL and the function has a
 * device cdev, and upcie_device_open_vfio_type1() otherwise. For a function
 * bound to uio_pci_generic, it calls upcie_device_open_uio(). The caller opens
 * and closes the group, since every function in an IOMMU group shares it.
 *
 * @param dev     The handle to fill
 * @param bdf     The function, as in "0000:01:00.0"
 * @param iommufd For vfio-pci through a cdev; NULL for none
 * @param group   For vfio-pci through type1, a group the caller set a container
 *                and an IOMMU on; NULL for none
 *
 * @return 0 on success; -ENODEV for a function bound to no driver, or absent;
 *         -EBUSY for one bound to another kernel driver; -EINVAL for vfio-pci
 *         with neither an iommufd and a cdev nor a group; otherwise the return
 *         value of upcie_device_open_uio(), upcie_device_open_vfio_cdev() or
 *         upcie_device_open_vfio_type1()
 */
static inline int
upcie_device_open_bdf(struct upcie_device *dev, const char *bdf, struct iommufd *iommufd,
		      struct vfio_group *group)
{
	char driver[32], path[256];
	int err;

	upcie_device_init(dev);
	err = pci_func_driver(bdf, driver, sizeof(driver));
	if (err) {
		return err;
	}
	if (!strcmp(driver, "uio_pci_generic")) {
		return upcie_device_open_uio(dev, bdf);
	}
	if (strcmp(driver, "vfio-pci")) {
		return driver[0] ? -EBUSY : -ENODEV;
	}
	if (iommufd && !upcie_device_vfio_cdev_path(bdf, path, sizeof(path))) {
		return upcie_device_open_vfio_cdev(dev, bdf, iommufd);
	}
	if (group) {
		return upcie_device_open_vfio_type1(dev, bdf, group);
	}
	return -EINVAL;
}

/**
 * Map a BAR into func.bars[id]
 *
 * @return 0 on success, or when the BAR is mapped already; negative errno on
 *         error
 */
static inline int
upcie_device_bar_map(struct upcie_device *dev, uint8_t id)
{
	struct pci_func_bar *bar;
	struct vfio_region_info region = {.argsz = sizeof(region)};
	void *va;

	if (id >= PCI_NBARS) {
		return -EINVAL;
	}
	bar = &dev->func.bars[id];
	if (bar->region) {
		return 0;
	}
	if (dev->backend == UPCIE_BACKEND_UIO) {
		return pci_bar_map(dev->func.bdf, id, bar);
	}

	region.index = VFIO_PCI_BAR0_REGION_INDEX + id;
	if (vfio_device_get_region_info(dev->device_fd, &region) < 0) {
		return -errno;
	}
	if (!region.size || !(region.flags & VFIO_REGION_INFO_FLAG_MMAP)) {
		return -ENXIO;
	}
	va = vfio_map_region(dev->device_fd, region.size, (off_t)region.offset);
	if (va == MAP_FAILED) {
		return -errno;
	}
	bar->region = va;
	bar->size = region.size;
	bar->id = id;
	bar->fd = -1;

	return 0;
}

/**
 * Read nbytes of the configuration space at offset
 *
 * @return 0 on success; -EIO for a short read; negative errno otherwise
 */
static inline int
upcie_device_config_read(const struct upcie_device *dev, off_t offset, void *buf, size_t nbytes)
{
	ssize_t ret = pread(dev->config_fd, buf, nbytes, dev->config_offset + offset);

	if (ret != (ssize_t)nbytes) {
		return (ret < 0) ? -errno : -EIO;
	}
	return 0;
}

/**
 * Write nbytes of the configuration space at offset
 *
 * @return 0 on success; -EIO for a short write; negative errno otherwise
 */
static inline int
upcie_device_config_write(const struct upcie_device *dev, off_t offset, const void *buf,
			  size_t nbytes)
{
	ssize_t ret = pwrite(dev->config_fd, buf, nbytes, dev->config_offset + offset);

	if (ret != (ssize_t)nbytes) {
		return (ret < 0) ? -errno : -EIO;
	}
	return 0;
}

/**
 * Set Bus Master Enable when on is non-zero, and clear it otherwise. While the
 * bit is clear, the function issues no memory or I/O requests and does no DMA.
 */
static inline int
upcie_device_bus_master_set(const struct upcie_device *dev, int on)
{
	return pci_config_bus_master_set(dev->config_fd, dev->config_offset, on);
}

/**
 * Reset the function with VFIO_DEVICE_RESET, or through uio by writing 1 to the
 * reset file of the function in sysfs
 *
 * The kernel selects the reset method of the function, and saves and restores
 * the configuration space around the reset. The BARs remain mapped.
 *
 * @return 0 on success; when the kernel has no reset method for the function,
 *         -EINVAL through vfio and -ENOSYS through uio; negative errno otherwise
 */
static inline int
upcie_device_reset(const struct upcie_device *dev)
{
	char path[256];
	int fd, err = 0;

	if (dev->backend != UPCIE_BACKEND_UIO) {
		return ioctl(dev->device_fd, VFIO_DEVICE_RESET) ? -errno : 0;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/reset", dev->func.bdf);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		return (errno == ENOENT) ? -ENOSYS : -errno;
	}
	if (write(fd, "1", 1) != 1) {
		err = -errno;
	}
	close(fd);

	return err;
}

/**
 * Fill info as VFIO_DEVICE_GET_INFO does; through uio, fill it for a PCI device
 * with VFIO_PCI_NUM_REGIONS regions and no interrupts
 */
static inline int
upcie_device_info(const struct upcie_device *dev, struct vfio_device_info *info)
{
	if (dev->backend != UPCIE_BACKEND_UIO) {
		info->argsz = sizeof(*info);
		return ioctl(dev->device_fd, VFIO_DEVICE_GET_INFO, info) ? -errno : 0;
	}
	memset(info, 0, sizeof(*info));
	info->argsz = sizeof(*info);
	info->flags = VFIO_DEVICE_FLAGS_PCI;
	info->num_regions = VFIO_PCI_NUM_REGIONS;

	return 0;
}

/**
 * Fill info, of info_nbytes, as VFIO_DEVICE_GET_REGION_INFO does, and set fd to
 * the descriptor that the region is mapped from
 *
 * Through uio, only a mapped BAR is described; fd is the sysfs resource file of
 * the BAR, and info->offset is 0.
 *
 * @return The number of bytes of info filled, or a negative errno; -EINVAL for
 *         a region that uio does not describe, or for info_nbytes below
 *         sizeof(struct vfio_region_info). For a region with capabilities that
 *         fit in info_nbytes, the return value is info_nbytes, and the bytes of
 *         info past the capabilities are zero. info->argsz is the number of
 *         bytes filled or, when info_nbytes is too small for the capabilities,
 *         the number of bytes that the region info and its capabilities need.
 */
static inline int
upcie_device_region_info(const struct upcie_device *dev, struct vfio_region_info *info,
			 size_t info_nbytes, int *fd)
{
	const struct pci_func_bar *bar;

	*fd = -1;
	if (info_nbytes < sizeof(*info)) {
		return -EINVAL;
	}
	if (dev->backend != UPCIE_BACKEND_UIO) {
		// vfio does not report how many bytes of capabilities it writes
		if (info_nbytes > sizeof(*info)) {
			memset(info + 1, 0, info_nbytes - sizeof(*info));
		}
		info->argsz = (uint32_t)info_nbytes;
		if (ioctl(dev->device_fd, VFIO_DEVICE_GET_REGION_INFO, info)) {
			return -errno;
		}
		*fd = dev->device_fd;
		// For a region without capabilities, vfio does not change argsz
		if (!(info->flags & VFIO_REGION_INFO_FLAG_CAPS)) {
			info->argsz = sizeof(*info);
			return sizeof(*info);
		}
		// When argsz is too small for the capabilities, vfio sets argsz to the size
		// they need and cap_offset to 0
		if (!info->cap_offset) {
			return sizeof(*info);
		}
		return (int)info_nbytes;
	}

	if (info->index >= PCI_NBARS) {
		return -EINVAL;
	}
	bar = &dev->func.bars[info->index];
	if (!bar->region) {
		return -EINVAL;
	}
	memset(info, 0, sizeof(*info));
	info->argsz = sizeof(*info);
	info->index = bar->id;
	info->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
		      VFIO_REGION_INFO_FLAG_MMAP;
	info->size = bar->size;
	*fd = bar->fd;

	return sizeof(*info);
}

/**
 * Export nbytes at offset of region index as a dma-buf
 *
 * upcie_device_region_export() needs vfio-pci of Linux 6.19 or later, as
 * vfio_device_bar_export_dmabuf() does.
 *
 * @return The dma-buf, which the caller closes, or a negative errno;
 *         -EOPNOTSUPP for a device opened through uio
 */
static inline int
upcie_device_region_export(const struct upcie_device *dev, uint32_t index, uint64_t offset,
			   uint64_t nbytes)
{
	if (dev->backend == UPCIE_BACKEND_UIO) {
		return -EOPNOTSUPP;
	}

	return vfio_device_bar_export_dmabuf(dev->device_fd, index, offset, nbytes);
}

/**
 * Check whether the function is present by reading its class code and revision
 * ID, which read as all ones for a function that was removed or whose link is
 * down
 *
 * upcie_device_present() does not read the vendor ID, since vfio-pci returns
 * the vendor and device IDs from a copy that vfio-pci made when the device was
 * opened. The read fails with -ENODEV through uio once the kernel has removed
 * the function and its sysfs config file, and through vfio-pci when the host
 * bridge driver returns an error for a configuration read of the function.
 *
 * @return 1 when the read returns a value other than all ones, 0 when it
 *         returns all ones, -ENODEV when the read fails as it does for a
 *         removed function, or another negative errno
 */
static inline int
upcie_device_present(const struct upcie_device *dev)
{
	uint32_t class_rev;
	int err;

	err = upcie_device_config_read(dev, PCI_CLASS_REVISION, &class_rev, sizeof(class_rev));
	if (err) {
		return err;
	}

	return class_rev != 0xFFFFFFFF;
}

/**
 * Create an eventfd and register it with vfio-pci for one of the two interrupts
 * that vfio-pci provides in addition to the function's own
 *
 * vfio-pci signals VFIO_PCI_REQ_IRQ_INDEX when the kernel is about to unbind or
 * remove the device; the unbind or removal waits until the device is closed.
 * vfio-pci signals VFIO_PCI_ERR_IRQ_INDEX when AER or DPC reported an error for
 * the function.
 *
 * @return The eventfd, which the caller closes, -ENOTSUP for a device not open
 *         through vfio-pci or a function without the interrupt, or a negative
 *         errno
 */
static inline int
upcie_device_irq_eventfd(const struct upcie_device *dev, uint32_t index)
{
	if ((dev->backend != UPCIE_BACKEND_VFIO_CDEV) &&
	    (dev->backend != UPCIE_BACKEND_VFIO_TYPE1)) {
		return -ENOTSUP;
	}

	return vfio_device_irq_eventfd(dev->device_fd, index);
}

/**
 * Disable the signalling of the eventfd of upcie_device_irq_eventfd() for the
 * interrupt 'index'; the caller still closes the eventfd
 *
 * @return 0 on success, -ENOTSUP for a device not open through vfio-pci, or
 *         another negative errno
 */
static inline int
upcie_device_irq_disable(const struct upcie_device *dev, uint32_t index)
{
	if ((dev->backend != UPCIE_BACKEND_VFIO_CDEV) &&
	    (dev->backend != UPCIE_BACKEND_VFIO_TYPE1)) {
		return -ENOTSUP;
	}

	return vfio_device_irq_disable(dev->device_fd, index);
}

#endif /* __UPCIE_DEVICE_H */
