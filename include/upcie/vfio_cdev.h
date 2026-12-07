// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * vfio device cdev helper for user-space
 * ======================================
 *
 * The modern vfio device model exposes each device as its own character device
 * under /dev/vfio/devices/vfioN, opened directly without the legacy container
 * and group dance (see vfioctl.h for that). A cdev is opened here, then bound
 * and attached to an iommufd IOAS via the iommufd_bind/iommufd_attach helpers
 * in iommufd.h.
 *
 * struct vfio_cdev is a plain handle: the open cdev fd plus the device id the
 * kernel assigns at bind time. Region and mmap helpers that take a raw device
 * fd (vfio_device_get_region_info, vfio_map_region) live in vfioctl.h and work
 * on this fd too.
 *
 * With vfio noiommu mode on (enable_unsafe_noiommu_mode), a device without an
 * IOMMU gets a cdev as well, named noiommu-vfioN. It is opened, bound and
 * attached the same way, but no IOMMU translates its DMA: it consumes physical
 * addresses. vfio_cdev_open() records which kind was opened in `noiommu`.
 *
 * @file vfio_cdev.h
 * @version 0.13.1
 */

struct vfio_cdev {
	int fd;         ///< vfio device cdev file descriptor
	uint32_t devid; ///< Device id assigned by iommufd_bind (VFIO_DEVICE_BIND_IOMMUFD)
	int noiommu;    ///< 1 when the device has no IOMMU and consumes physical addresses
};

/**
 * Whether an open vfio device cdev is that of a device without an IOMMU
 *
 * The kernel names such a cdev noiommu-vfioN. The name is read from sysfs by
 * device number, so it is correct for any path the cdev was opened through. `path`
 * is used only when the sysfs entry cannot be read.
 *
 * @param fd An open vfio device cdev
 * @param path The path it was opened through
 * @return 1 when the device has no IOMMU, 0 otherwise.
 */
static inline int
vfio_cdev_is_noiommu(int fd, const char *path)
{
	char link[64] = {0};
	char target[256] = {0};
	const char *name = path;
	struct stat st;

	if (!fstat(fd, &st) && S_ISCHR(st.st_mode)) {
		snprintf(link, sizeof(link), "/sys/dev/char/%u:%u", major(st.st_rdev),
			 minor(st.st_rdev));
		if (readlink(link, target, sizeof(target) - 1) > 0) {
			name = target;
		}
	}

	if (strrchr(name, '/')) {
		name = strrchr(name, '/') + 1;
	}

	return !strncmp(name, "noiommu-", 8);
}

/**
 * Open a vfio device cdev
 *
 * @param path Path to the device cdev, e.g. /dev/vfio/devices/vfio0, or
 * /dev/vfio/devices/noiommu-vfio0 for a device without an IOMMU
 * @param cdev Assigns the file-descriptor to cdev.fd, and to cdev.noiommu
 * whether the device has no IOMMU
 * @return On success, 0 is returned. On error, negative errno is returned to
 * indicate the error.
 */
static inline int
vfio_cdev_open(const char *path, struct vfio_cdev *cdev)
{
	cdev->fd = open(path, O_RDWR);
	if (cdev->fd == -1) {
		return -errno;
	}

	cdev->devid = 0;
	cdev->noiommu = vfio_cdev_is_noiommu(cdev->fd, path);

	return 0;
}

/**
 * Close a vfio device cdev
 *
 * Closing the device detaches it from any IOAS and unbinds it from iommufd.
 *
 * @param cdev Pointer to a cdev handle (see vfio_cdev_open)
 * @return On success, 0 is returned. On error, negative errno is returned to
 * indicate the error.
 */
static inline int
vfio_cdev_close(struct vfio_cdev *cdev)
{
	if (close(cdev->fd) == -1) {
		return -errno;
	}

	return 0;
}
