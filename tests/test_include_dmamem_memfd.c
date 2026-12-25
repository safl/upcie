// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_memfd.h included header by header, without upcie/upcie.h
 *
 * The system headers and the uPCIe headers below are those a consumer of
 * v0.13.1 needs for dmamem_memfd.h. The list has no <sys/stat.h>, so
 * dmamem_memfd.h must include <sys/stat.h> itself. When a change makes one of
 * these headers require a header that is not included below, such a consumer
 * and this test fail to compile. UPCIE_DEBUG() needs <string.h> in a build
 * that enables it.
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
