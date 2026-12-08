// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_memfd.h included header by header, without upcie/upcie.h
 *
 * The system headers and the uPCIe headers below are those a consumer of
 * v0.13.1 needs for dmamem_memfd.h, which has no <sys/stat.h> among them. A
 * header that starts to need another one breaks such a consumer, and this
 * fails to compile. <string.h> is for UPCIE_DEBUG() in a build that enables
 * it.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include <upcie/debug.h>
#include <upcie/dmabuf.h>
#include <upcie/experimental/iommu_map_pa.h>
#include <upcie/vfio_cdev.h>
#include <upcie/iommufd.h>
#include <upcie/vfioctl.h>
#include <upcie/dmamem_registry.h>
#include <upcie/dmamem.h>
#include <upcie/dmamem_memfd.h>

int
main(void)
{
	struct dmamem dmem;

	if (dmamem_from_memfd(&dmem, NULL, 0, 4096) != -EINVAL) {
		return 1;
	}
	if (dmamem_from_memfd_fd(&dmem, -1, 4096) != -EINVAL) {
		return 1;
	}

	return 0;
}
