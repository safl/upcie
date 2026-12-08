// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_export_udmabuf of a memfd dmamem
 * =======================================
 *
 * The test makes a dmamem of a plain-page memfd with no iommufd, exports its
 * second and third pages as a dma-buf through /dev/udmabuf, and maps the
 * dma-buf. The mapping must contain those two pages, a write through the
 * mapping must change the memfd, and the mapping must keep its content after
 * dmamem_destroy(). dmamem_export_udmabuf() must return -EINVAL for a range
 * past the end, for a dmamem that is not of a memfd and for a NULL fd.
 *
 * The test needs /dev/udmabuf and nothing else; without /dev/udmabuf, the test
 * checks the -EINVAL cases and exits 77. The test prints "OK" and exits 0 on
 * success.
 */
#include <upcie/upcie.h>

#define TEST_SIZE (64 * 1024)

int
main(void)
{
	struct dmamem dmem = {0}, other = {0};
	uint8_t *view;
	int fd, err;

	err = dmamem_from_memfd(&dmem, NULL, TEST_SIZE, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_memfd(NULL) err(%d)\n", err);
		return 1;
	}
	memset(dmem.cpu_va, 0x11, 4096);
	memset((char *)dmem.cpu_va + 4096, 0x22, 2 * 4096);

	if (dmamem_export_udmabuf(&dmem, TEST_SIZE - 4096, 2 * 4096, &fd) != -EINVAL || fd != -1) {
		fprintf(stderr, "FAIL: a range past the end exported\n");
		return 1;
	}
	other = dmem;
	other.backing = DMAMEM_BACKING_DMABUF;
	if (dmamem_export_udmabuf(&other, 0, 4096, &fd) != -EINVAL) {
		fprintf(stderr, "FAIL: a dmamem of no memfd exported\n");
		return 1;
	}
	if (dmamem_export_udmabuf(&dmem, 0, 4096, NULL) != -EINVAL) {
		fprintf(stderr, "FAIL: dmamem_export_udmabuf() with a NULL fd did not return "
				"-EINVAL\n");
		return 1;
	}

	if (access("/dev/udmabuf", R_OK | W_OK)) {
		int absent = errno;

		if ((absent == ENOENT) &&
		    ((dmamem_export_udmabuf(&dmem, 4096, 2 * 4096, &fd) != -ENODEV) ||
		     (fd != -1))) {
			fprintf(stderr, "FAIL: dmamem_export_udmabuf() did not return -ENODEV "
					"without /dev/udmabuf\n");
			return 1;
		}
		printf("SKIP: /dev/udmabuf is not available: %s\n", strerror(absent));
		return 77;
	}

	err = dmamem_export_udmabuf(&dmem, 4096, 2 * 4096, &fd);
	if (err || fd < 0) {
		fprintf(stderr, "FAIL: dmamem_export_udmabuf() err(%d)\n", err);
		return 1;
	}
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
		fprintf(stderr, "FAIL: the dma-buf is not close-on-exec\n");
		return 1;
	}

	view = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (view == MAP_FAILED) {
		fprintf(stderr, "FAIL: mmap() of the dma-buf: %s\n", strerror(errno));
		return 1;
	}
	if (view[0] != 0x22 || view[2 * 4096 - 1] != 0x22) {
		fprintf(stderr, "FAIL: the dma-buf does not map the memfd at the offset\n");
		return 1;
	}
	view[5] = 0x33;
	if (((uint8_t *)dmem.cpu_va)[4096 + 5] != 0x33) {
		fprintf(stderr, "FAIL: a write through the dma-buf did not change the memfd\n");
		return 1;
	}

	dmamem_destroy(&dmem);
	if (view[5] != 0x33) {
		fprintf(stderr, "FAIL: the dma-buf mapping changed after dmamem_destroy()\n");
		return 1;
	}
	munmap(view, 2 * 4096);
	close(fd);

	printf("OK\n");
	return 0;
}
