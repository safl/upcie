// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_heap.h included header by header, without upcie/upcie.h
 *
 * The system headers and the uPCIe headers below are those a consumer of
 * v0.13.1 needs for dmamem_heap.h, with neither upcie/pci.h nor the umbrella
 * header. When a change makes one of these headers require a header that is
 * not included below, such a consumer and this test fail to compile.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/memfd.h>
#include <linux/vfio.h>

#include <upcie/debug.h>
#include <upcie/dmabuf.h>
#include <upcie/vfio_cdev.h>
#include <upcie/iommufd.h>
#include <upcie/vfioctl.h>
#include <upcie/dmamem_registry.h>
#include <upcie/dmamem.h>
#include <upcie/dmamem_heap.h>

int
main(void)
{
	struct dmamem dmem = {0};
	struct dmamem_heap heap;
	size_t offset;

	dmem.size = 4096;
	if (dmamem_heap_init(&heap, &dmem, 4096) || dmamem_heap_alloc(&heap, 4096, &offset)) {
		return 1;
	}
	dmamem_heap_term(&heap);

	return 0;
}
