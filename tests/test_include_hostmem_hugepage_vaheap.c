// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * hostmem_hugepage_vaheap.h included header by header, without upcie/upcie.h
 *
 * The headers below are those hostmem_hugepage.h needs. A consumer that
 * includes them also includes hostmem_hugepage_vaheap.h, and not
 * upcie_heap.h, which hostmem_hugepage_vaheap.h includes itself.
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/memfd.h>

#include <upcie/debug.h>
#include <upcie/hostmem.h>
#include <upcie/hostmem_config.h>
#include <upcie/hostmem_hugepage.h>
#include <upcie/hostmem_hugepage_vaheap.h>

int
main(void)
{
	struct hostmem_hugepage_vaheap vaheap = {0};

	errno = 0;
	if (hostmem_hugepage_vaheap_alloc(&vaheap, 1) || (errno != EINVAL)) {
		return 1;
	}
	hostmem_hugepage_vaheap_term(&vaheap);

	return 0;
}
