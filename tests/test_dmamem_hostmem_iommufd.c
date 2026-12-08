// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_from_hostmem_iommufd() keeps the hugepages' file descriptor
 * ==================================================================
 *
 * The test wraps an allocation as a dmamem through an IOAS with no device
 * attached, with a memfd mapping in place of the hugepages, and checks that
 * the dmamem's fd is the allocation's file descriptor and that dmamem_destroy()
 * leaves the descriptor open.
 *
 * The test needs neither a device nor hugepages, only /dev/iommu and an
 * RLIMIT_MEMLOCK that covers the mapping. The test prints "OK" and exits 0 on
 * success.
 */
#include <upcie/upcie.h>

#define TEST_SIZE (64 * 1024)

static int
run(struct iommufd *iommufd)
{
	struct hostmem_hugepage hp = {0};
	struct dmamem dmem;
	int err, ret = 1;

	hp.fd = memfd_create("test_dmamem_hostmem_iommufd", MFD_CLOEXEC);
	if (hp.fd < 0 || ftruncate(hp.fd, TEST_SIZE)) {
		fprintf(stderr, "FAIL: memfd: %s\n", strerror(errno));
		return 1;
	}
	hp.virt = mmap(NULL, TEST_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, hp.fd, 0);
	if (hp.virt == MAP_FAILED) {
		fprintf(stderr, "FAIL: mmap(): %s\n", strerror(errno));
		close(hp.fd);
		return 1;
	}
	hp.size = TEST_SIZE;

	err = dmamem_from_hostmem_iommufd(&dmem, iommufd, &hp);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_hostmem_iommufd() err(%d): %s\n", err,
			strerror(-err));
		goto out;
	}
	if (dmem.fd != hp.fd) {
		fprintf(stderr, "FAIL: the dmamem's fd(%d) is not the hugepages' fd(%d)\n",
			dmem.fd, hp.fd);
		dmamem_destroy(&dmem);
		goto out;
	}
	dmamem_destroy(&dmem);
	if (fcntl(hp.fd, F_GETFD) == -1) {
		fprintf(stderr, "FAIL: dmamem_destroy() closed the hugepages' fd\n");
		goto out;
	}
	ret = 0;

out:
	munmap(hp.virt, TEST_SIZE);
	close(hp.fd);
	return ret;
}

int
main(void)
{
	struct iommufd iommufd = {0};
	int err;

	err = iommufd_open(&iommufd);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_open() err(%d): %s\n", err, strerror(-err));
		return 1;
	}

	err = iommufd_ioas_alloc(&iommufd);
	if (err) {
		fprintf(stderr, "FAIL: iommufd_ioas_alloc() err(%d): %s\n", err, strerror(-err));
		iommufd_close(&iommufd);
		return 1;
	}

	err = run(&iommufd);

	iommufd_destroy(&iommufd, iommufd.ioas_id);
	iommufd_close(&iommufd);
	if (!err) {
		printf("OK\n");
	}
	return err ? 1 : 0;
}
