// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dma-buf export of a memfd dmamem through udmabuf
 * ================================================
 *
 * dmamem_export_udmabuf() makes a dma-buf of a page-aligned range of a
 * memfd-backed dmamem through /dev/udmabuf. A device that is emulated in
 * software and whose memory is a memfd exports that memory this way, and
 * the process that receives the descriptor maps or imports the dma-buf.
 * UDMABUF_CREATE fails with EINVAL for a memfd that is not sealed against
 * shrinking or is sealed against writes; dmamem_from_memfd() seals against
 * shrinking and not against writes. UDMABUF_CREATE also fails with EINVAL for
 * a range larger than the udmabuf module parameter size_limit_mb, 64 MiB by
 * default, in /sys/module/udmabuf/parameters/size_limit_mb; a larger dmamem
 * is exported as several ranges, or the parameter is raised.
 *
 * The dma-buf references the pages, so the dmamem may be destroyed
 * while the dma-buf is open.
 *
 * @file dmamem_udmabuf.h
 * @version 0.13.1
 */

/**
 * Make a dma-buf of a range of a memfd-backed dmamem.
 *
 * @param dmem    A dmamem whose fd is a memfd (backing DMAMEM_BACKING_MEMFD).
 * @param offset  Page-aligned offset of the range in the dmamem.
 * @param size    Page-aligned size of the range.
 * @param fd      The dma-buf's fd on success, the caller's to close; -1
 *                otherwise.
 *
 * @return 0 on success, negative errno on error: -ENODEV where the kernel has
 * no /dev/udmabuf; the errno of open() when /dev/udmabuf cannot be opened for
 * another reason, such as -EACCES; -EINVAL for a NULL fd, a size of 0, a range
 * outside the dmamem or a dmamem without a memfd; and the errno of
 * UDMABUF_CREATE otherwise, which is EINVAL for a range that is not
 * page-aligned, for a range larger than the udmabuf module's size_limit_mb and
 * for a memfd without F_SEAL_SHRINK or with F_SEAL_WRITE.
 */
static inline int
dmamem_export_udmabuf(const struct dmamem *dmem, uint64_t offset, size_t size, int *fd)
{
	struct udmabuf_create create = {0};
	int dev, err = 0;

	if (!fd) {
		return -EINVAL;
	}
	*fd = -1;
	if (!dmem || dmem->fd < 0 || dmem->backing != DMAMEM_BACKING_MEMFD || !size ||
	    offset > dmem->size || size > dmem->size - offset) {
		return -EINVAL;
	}

	dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
	if (dev < 0) {
		err = errno == ENOENT ? -ENODEV : -errno;
		UPCIE_DEBUG("FAILED: open(/dev/udmabuf); errno(%d)", errno);
		return err;
	}

	create.memfd = (uint32_t)dmem->fd;
	create.flags = UDMABUF_FLAGS_CLOEXEC;
	create.offset = offset;
	create.size = size;
	*fd = ioctl(dev, UDMABUF_CREATE, &create);
	if (*fd < 0) {
		err = -errno;
		*fd = -1;
		UPCIE_DEBUG("FAILED: ioctl(UDMABUF_CREATE); errno(%d)", -err);
	}

	close(dev);
	return err;
}
