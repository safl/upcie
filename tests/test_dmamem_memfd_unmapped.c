// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_from_memfd without an iommufd, and its ranges mapped at an address
 * =========================================================================
 *
 * The test makes a dmamem of a plain-page memfd with no iommufd handle:
 * dmamem_from_memfd() must map the memfd in no IOAS, set base_iova to 0, map a
 * writable CPU view, and seal the memfd against resizing and against further
 * seals. The test passes a duplicate of the fd to dmamem_from_memfd_fd(), as a
 * process that received the fd would, and maps the second page of that second
 * dmamem over a reservation with dmamem_map_at(), which must return the
 * address passed; the mapping and the first dmamem's view must share the pages.
 * dmamem_from_memfd_fd() and dmamem_map_at() must fail with EINVAL for a range
 * past the end, a memfd that can shrink, a file that is no memfd, and a dmamem
 * that does not own its fd, and dmamem_destroy() must close the fd of the
 * second dmamem. A construction that fails, at memfd_create() or at mapping the
 * memfd in an IOAS, leaves the dmamem zeroed with fd -1; the test makes the
 * IOAS mapping fail with an iommufd handle whose fd is a descriptor of
 * /dev/null.
 *
 * The test needs no device and no /dev/iommu. The test prints "OK" and exits 0
 * on success.
 */
#include <upcie/upcie.h>

#include <sys/resource.h>

#define TEST_SIZE (64 * 1024)

static int
check_zeroed(const char *what, int err, int want, const struct dmamem *dmem)
{
	if ((err != want) || dmem->iommufd || dmem->size || dmem->owned || dmem->cpu_va ||
	    (dmem->fd != -1)) {
		fprintf(stderr,
			"FAIL: %s; err(%d) want(%d) iommufd(%p) size(%zu) owned(%d) fd(%d)\n",
			what, err, want, (void *)dmem->iommufd, dmem->size, dmem->owned, dmem->fd);
		return 1;
	}

	return 0;
}

static int
failed_construction_leaves_nothing(void)
{
	struct iommufd fake = {.fd = open("/dev/null", O_RDWR | O_CLOEXEC), .ioas_id = 1};
	struct dmamem dmem;
	struct rlimit old, rl;
	int err, want, ret = 1;

	if ((fake.fd < 0) || getrlimit(RLIMIT_NOFILE, &old)) {
		fprintf(stderr, "FAIL: setup: %s\n", strerror(errno));
		goto out;
	}

	memset(&dmem, 0xff, sizeof(dmem));
	err = dmamem_from_memfd(&dmem, NULL, 4096, 8192);
	if (check_zeroed("an unsupported pgsz", err, -EINVAL, &dmem)) {
		goto out;
	}
	memset(&dmem, 0xff, sizeof(dmem));
	err = dmamem_from_memfd(&dmem, NULL, 4097, 4096);
	if (check_zeroed("a size that is not a multiple of pgsz", err, -EINVAL, &dmem)) {
		goto out;
	}

	// memfd_create() then fails with EMFILE
	rl = (struct rlimit){.rlim_cur = (rlim_t)fake.fd + 1, .rlim_max = old.rlim_max};
	if (setrlimit(RLIMIT_NOFILE, &rl)) {
		fprintf(stderr, "FAIL: setrlimit(): %s\n", strerror(errno));
		goto out;
	}
	err = dmamem_from_memfd_at_va(&dmem, &fake, 2 << 20, 2 << 20);
	setrlimit(RLIMIT_NOFILE, &old);
	if (check_zeroed("a failed memfd_create()", err, -EMFILE, &dmem)) {
		goto out;
	}

	// The IOAS mapping ioctl on /dev/null fails with ENOTTY; without IOMMU_IOAS_MAP_FILE in
	// the UAPI headers, iommufd_ioas_map_file() is a stub that returns -ENOTSUP. The test maps
	// one page, as the memory is locked before the mapping and RLIMIT_MEMLOCK may be small.
	err = dmamem_from_memfd(&dmem, &fake, 4096, 4096);
#ifdef IOMMU_IOAS_MAP_FILE
	want = -ENOTTY;
#else
	want = -ENOTSUP;
#endif
	if (check_zeroed("a failed IOAS mapping", err, want, &dmem)) {
		goto out;
	}
	ret = 0;

out:
	if (fake.fd >= 0) {
		close(fake.fd);
	}
	return ret;
}

int
main(void)
{
	struct dmamem dmem = {0}, held = {0}, borrowed;
	char *resv, *p;
	int fd, seals, err;

	if (failed_construction_leaves_nothing()) {
		return 1;
	}

	err = dmamem_from_memfd_at_va(&dmem, NULL, TEST_SIZE, 4096);
	if (err != -EINVAL) {
		fprintf(stderr, "FAIL: dmamem_from_memfd_at_va(NULL) err(%d), want -EINVAL\n",
			err);
		return 1;
	}

	err = dmamem_from_memfd(&dmem, NULL, TEST_SIZE, 4096);
	if (err) {
		fprintf(stderr, "FAIL: dmamem_from_memfd(NULL) err(%d)\n", err);
		return 1;
	}
	if (dmem.fd < 0 || !dmem.cpu_va || dmem.base_va != dmem.cpu_va || dmem.base_iova ||
	    dmem.iommufd || dmem.size != TEST_SIZE || !dmem.owned ||
	    dmem.backing != DMAMEM_BACKING_MEMFD) {
		fprintf(stderr, "FAIL: unexpected dmamem\n");
		dmamem_pp(&dmem);
		return 1;
	}
	if (!(fcntl(dmem.fd, F_GETFD) & FD_CLOEXEC)) {
		fprintf(stderr, "FAIL: the memfd is not close-on-exec\n");
		return 1;
	}
	if (dmamem_offset_to_iova(&dmem, 4096) != 4096) {
		fprintf(stderr, "FAIL: an offset is not its own IOVA\n");
		return 1;
	}

	seals = fcntl(dmem.fd, F_GET_SEALS);
	if (seals != (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
		fprintf(stderr, "FAIL: seals 0x%x, not shrink, grow and seal\n", seals);
		return 1;
	}
	if (!ftruncate(dmem.fd, TEST_SIZE / 2)) {
		fprintf(stderr, "FAIL: a sealed memfd shrank\n");
		return 1;
	}
	if (!fcntl(dmem.fd, F_ADD_SEALS, F_SEAL_WRITE) || (errno != EPERM)) {
		fprintf(stderr, "FAIL: a seal added to the sealed memfd; errno(%d)\n", errno);
		return 1;
	}

	memset(dmem.cpu_va, 0x5A, TEST_SIZE);

	fd = fcntl(dmem.fd, F_DUPFD_CLOEXEC, 0);
	if (fd < 0 || dmamem_from_memfd_fd(&held, fd, TEST_SIZE)) {
		fprintf(stderr, "FAIL: dmamem_from_memfd_fd()\n");
		return 1;
	}
	if (held.cpu_va || held.fd != fd || !held.owned || held.size != TEST_SIZE ||
	    held.backing != DMAMEM_BACKING_MEMFD) {
		fprintf(stderr, "FAIL: unexpected dmamem from dmamem_from_memfd_fd()\n");
		dmamem_pp(&held);
		return 1;
	}
	if ((dmamem_from_memfd_fd(&(struct dmamem){0}, -1, TEST_SIZE) != -EINVAL) ||
	    (dmamem_from_memfd_fd(&(struct dmamem){0}, fd, 0) != -EINVAL) ||
	    (dmamem_from_memfd_fd(NULL, fd, TEST_SIZE) != -EINVAL)) {
		fprintf(stderr, "FAIL: dmamem_from_memfd_fd() did not return -EINVAL for an "
				"invalid argument\n");
		return 1;
	}
	if (dmamem_from_memfd_fd(&(struct dmamem){0}, fd, 2 * TEST_SIZE) != -EINVAL) {
		fprintf(stderr, "FAIL: dmamem_from_memfd_fd() did not return -EINVAL for a "
				"size past the memfd\n");
		return 1;
	}
	{
		int unsealed = memfd_create("unsealed", MFD_CLOEXEC | MFD_ALLOW_SEALING);

		if ((unsealed < 0) || ftruncate(unsealed, TEST_SIZE) ||
		    (dmamem_from_memfd_fd(&(struct dmamem){0}, unsealed, TEST_SIZE) != -EINVAL) ||
		    fcntl(unsealed, F_ADD_SEALS, F_SEAL_GROW) ||
		    (dmamem_from_memfd_fd(&(struct dmamem){0}, unsealed, TEST_SIZE) != -EINVAL)) {
			fprintf(stderr, "FAIL: dmamem_from_memfd_fd() did not return -EINVAL "
					"for a memfd that can shrink\n");
			return 1;
		}
		close(unsealed);
	}
	{
		int file = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);

		if ((file < 0) ||
		    (dmamem_from_memfd_fd(&(struct dmamem){0}, file, 1) != -EINVAL)) {
			fprintf(stderr, "FAIL: dmamem_from_memfd_fd() did not return -EINVAL "
					"for a file that is no memfd\n");
			return 1;
		}
		close(file);
	}

	resv = mmap(NULL, 2 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (resv == MAP_FAILED) {
		fprintf(stderr, "FAIL: reserving: %s\n", strerror(errno));
		return 1;
	}
	p = dmamem_map_at(&held, resv + 4096, 4096, 4096);
	if (p != resv + 4096) {
		fprintf(stderr, "FAIL: dmamem_map_at() returned %p, not %p\n", (void *)p,
			(void *)(resv + 4096));
		return 1;
	}
	if (p[0] != 0x5A) {
		fprintf(stderr, "FAIL: a write through the first view is not in the mapping\n");
		return 1;
	}
	p[1] = 0x7E;
	if (((char *)dmem.cpu_va)[4096 + 1] != 0x7E) {
		fprintf(stderr, "FAIL: a write through the mapping is not in the first view\n");
		return 1;
	}
	errno = 0;
	if (dmamem_map_at(&held, resv, TEST_SIZE - 4096, 2 * 4096) != MAP_FAILED ||
	    errno != EINVAL) {
		fprintf(stderr, "FAIL: a range past the end mapped\n");
		return 1;
	}
	errno = 0;
	if (dmamem_map_at(&held, resv, TEST_SIZE + 4096, 4096) != MAP_FAILED || errno != EINVAL) {
		fprintf(stderr, "FAIL: an offset past the end mapped\n");
		return 1;
	}
	{
		struct dmamem half = {0};
		int fd2 = fcntl(dmem.fd, F_DUPFD_CLOEXEC, 0);

		if ((fd2 < 0) || dmamem_from_memfd_fd(&half, fd2, TEST_SIZE / 2) ||
		    (half.size != TEST_SIZE / 2)) {
			fprintf(stderr, "FAIL: a dmamem of half the memfd; size(%zu)\n",
				half.size);
			return 1;
		}
		errno = 0;
		if (dmamem_map_at(&half, resv, TEST_SIZE / 2, 4096) != MAP_FAILED ||
		    errno != EINVAL) {
			fprintf(stderr, "FAIL: a range past the dmamem's size mapped\n");
			return 1;
		}
		dmamem_destroy(&half);
	}
	borrowed = held;
	borrowed.owned = 0;
	errno = 0;
	if (dmamem_map_at(&borrowed, resv, 0, 4096) != MAP_FAILED || errno != EINVAL) {
		fprintf(stderr, "FAIL: a dmamem that does not own its fd mapped\n");
		return 1;
	}
	munmap(resv, 2 * 4096);

	dmamem_destroy(&held);
	if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) {
		fprintf(stderr, "FAIL: dmamem_destroy() did not close the fd\n");
		return 1;
	}
	dmamem_destroy(&dmem);

	printf("OK\n");
	return 0;
}
