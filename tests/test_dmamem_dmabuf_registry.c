// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The checks dmamem_register_dmabuf() makes before it attaches a dma-buf
 *
 * The test passes a memfd as the dma-buf, since the checks only read its size
 * with lseek(), and the addresses are never dereferenced. Attaching a memfd
 * fails, with or without the dmabuf_import module, so the last case checks
 * only that a failed attach leaves no registration and no open descriptor.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>

#define GRANULE (2ULL << 20)
#define BASE (8ULL << 30)

static int
lowest_free_fd(void)
{
	int fd = open("/dev/null", O_RDONLY);

	close(fd);

	return fd;
}

static int
expect(struct dmamem *dmem, struct dmamem_dmabuf_backend *backend, int fd, uint64_t va,
       uint64_t offset, int expected, const char *what)
{
	struct upcie_mem_info mem = {
		.kind = UPCIE_MEM_KIND_HOST,
		.va = va,
		.nbytes = 4096,
		.dmabuf_offset = offset,
		.dmabuf_fd = fd,
	};
	int err;

	err = dmamem_register_dmabuf(dmem, backend, &mem);
	if ((err != expected) || (backend->fd != -1)) {
		printf("not ok - %s: err(%d), expected(%d), backend.fd(%d)\n", what, err, expected,
		       backend->fd);
		return 1;
	}
	printf("ok - %s\n", what);

	return 0;
}

int
main(void)
{
	struct dmamem_dmabuf_backend backend;
	struct dmamem dmem;
	int fd, free_fd, err, fails = 0;
	int pipefd[2];

	fd = memfd_create("dmabuf_registry", MFD_CLOEXEC);
	if ((fd < 0) || ftruncate(fd, 2 * GRANULE)) {
		printf("not ok - memfd; errno(%d)\n", errno);
		return 1;
	}
	err = dmamem_from_dmabuf_registry(&dmem, &backend, GRANULE, 65);
	if ((err != -EINVAL) || (dmem.fd != -1)) {
		printf("not ok - a failed dmamem_from_dmabuf_registry(): err(%d), fd(%d)\n", err,
		       dmem.fd);
		fails++;
	} else {
		printf("ok - a failed dmamem_from_dmabuf_registry() sets fd to -1\n");
	}

	err = dmamem_from_dmabuf_registry(&dmem, &backend, GRANULE, 40);
	if (err) {
		printf("not ok - dmamem_from_dmabuf_registry(); err(%d)\n", err);
		return 1;
	}

	err = dmamem_register(&dmem, (void *)(uintptr_t)(BASE + 0x1000), 4096);
	if (err != -EINVAL) {
		printf("not ok - dmamem_register() outside dmamem_register_dmabuf(): err(%d)\n",
		       err);
		fails++;
	} else {
		printf("ok - dmamem_register() fails outside dmamem_register_dmabuf()\n");
	}

	fails += expect(&dmem, &backend, fd, 0x1000, 0x2000, -EINVAL,
			"an offset past va fails with -EINVAL");
	fails += expect(&dmem, &backend, fd, BASE + 2 * GRANULE, 2 * GRANULE, -EIO,
			"va past the end of the dma-buf fails with -EIO");
	if (pipe2(pipefd, O_CLOEXEC)) {
		printf("not ok - pipe2(); errno(%d)\n", errno);
		return 1;
	}
	fails += expect(&dmem, &backend, pipefd[0], BASE + 0x1000, 0x1000, -EIO,
			"a descriptor that lseek() cannot size fails with -EIO");
	close(pipefd[0]);
	close(pipefd[1]);
	fails += expect(&dmem, &backend, fd, BASE + 0x2000, 0x1000, -EOPNOTSUPP,
			"a dma-buf not aligned to the granularity fails with -EOPNOTSUPP");

	free_fd = lowest_free_fd();
	err = dmamem_register_dmabuf(&dmem, &backend,
				     &(struct upcie_mem_info){.va = BASE + 0x1000,
							      .nbytes = 4096,
							      .dmabuf_offset = 0x1000,
							      .dmabuf_fd = fd});
	if (!err) {
		printf("not ok - a memfd attached as a dma-buf\n");
		fails++;
	}
	if (lowest_free_fd() != free_fd) {
		printf("not ok - the failed attach left a descriptor open\n");
		fails++;
	}
	if (dmamem_unregister(&dmem, (void *)(uintptr_t)(BASE + 0x1000)) != -EINVAL) {
		printf("not ok - the failed attach left a registration\n");
		fails++;
	}
	if (!fails) {
		printf("ok - a failed attach leaves no registration and no descriptor\n");
	}

	dmamem_destroy(&dmem);
	close(fd);
	printf("1..7\n");

	return fails ? 1 : 0;
}
