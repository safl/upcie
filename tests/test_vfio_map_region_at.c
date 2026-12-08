// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * vfio_map_region_at over a reservation
 * =====================================
 *
 * The test reserves an address range with PROT_NONE and maps a memfd over its
 * second half with vfio_map_region_at(), as a program maps a CPU view of device
 * memory over a reserved device pointer. The test passes the memfd as the vfio
 * device fd: vfio_map_region_at() calls mmap() on the fd that it is passed, so
 * the test needs no device. The test checks that vfio_map_region_at() returns
 * the address passed and that a store through the mapping changes the memfd at
 * the offset passed.
 *
 * The test prints "OK" and exits 0 on success.
 */
#include <upcie/upcie.h>

#define TEST_SIZE (64 * 1024)

int
main(void)
{
	uint8_t byte = 0;
	char *resv, *p;
	int fd;

	fd = syscall(SYS_memfd_create, "upcie-test", 0);
	if (fd < 0 || ftruncate(fd, 2 * TEST_SIZE)) {
		fprintf(stderr, "FAIL: memfd: %s\n", strerror(errno));
		return 1;
	}

	resv = mmap(NULL, 2 * TEST_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
		    -1, 0);
	if (resv == MAP_FAILED) {
		fprintf(stderr, "FAIL: reserving: %s\n", strerror(errno));
		return 1;
	}

	p = vfio_map_region_at(fd, resv + TEST_SIZE, TEST_SIZE, TEST_SIZE);
	if (p != resv + TEST_SIZE) {
		fprintf(stderr, "FAIL: vfio_map_region_at() returned %p, not %p: %s\n", (void *)p,
			(void *)(resv + TEST_SIZE),
			p == MAP_FAILED ? strerror(errno) : "a different address");
		return 1;
	}

	p[1] = 0x7E;
	if (pread(fd, &byte, 1, TEST_SIZE + 1) != 1 || byte != 0x7E) {
		fprintf(stderr, "FAIL: the store did not change the file at the offset\n");
		return 1;
	}

	munmap(resv, 2 * TEST_SIZE);
	close(fd);
	printf("OK\n");
	return 0;
}
