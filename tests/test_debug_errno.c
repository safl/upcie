// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The error of a failed call, when the debug print fails too
 * ==========================================================
 *
 * UPCIE_DEBUG() writes to stderr, and a failed write sets errno. A function that
 * prints after a failed call and then returns -errno returns the error of the
 * print. The test redirects stderr to a pipe with no reader, so every print
 * fails with EPIPE, and each function must return the error of the call that
 * failed. test_debug_errno.c defines UPCIE_DEBUG_ENABLED, so the prints are
 * compiled in every build type. The test makes the open() calls of fixed paths
 * fail with EMFILE, by lowering RLIMIT_NOFILE to the lowest free descriptor.
 */
#ifndef UPCIE_DEBUG_ENABLED
#define UPCIE_DEBUG_ENABLED
#endif
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>
#include <signal.h>
#include <sys/resource.h>

static int saved_stderr = -1;

/**
 * Redirect stderr to a pipe whose read end is closed
 */
static int
stderr_fails(void)
{
	int pipefd[2];

	signal(SIGPIPE, SIG_IGN);
	if (pipe(pipefd)) {
		return -errno;
	}
	close(pipefd[0]);

	saved_stderr = dup(STDERR_FILENO);
	if ((saved_stderr < 0) || (dup2(pipefd[1], STDERR_FILENO) < 0)) {
		close(pipefd[1]);
		return -errno;
	}
	close(pipefd[1]);

	return 0;
}

static void
stderr_restore(void)
{
	dup2(saved_stderr, STDERR_FILENO);
	close(saved_stderr);
	clearerr(stderr);
}

/**
 * Lower RLIMIT_NOFILE so that the next open() fails with EMFILE
 */
static int
nofile_exhaust(struct rlimit *saved)
{
	struct rlimit low;
	int fd;

	fd = dup(STDOUT_FILENO);
	if ((fd < 0) || getrlimit(RLIMIT_NOFILE, saved)) {
		return -errno;
	}
	close(fd);

	low.rlim_cur = fd;
	low.rlim_max = saved->rlim_max;

	return setrlimit(RLIMIT_NOFILE, &low) ? -errno : 0;
}

static int
check(const char *what, int err, int expected)
{
	if (err != expected) {
		printf("FAILED: %s returned err(%d), expected(%d)\n", what, err, expected);
		return 1;
	}

	printf("PASSED: %s returns %d\n", what, expected);
	return 0;
}

static int
test_import(void)
{
	struct hostmem_config config = {
		.backend = HOSTMEM_BACKEND_MEMFD, .pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp = {0};
	char path[] = "/tmp/upcie-debug-errno-XXXXXX";
	int failed = 0;
	int err, fd;

	// An empty file passes the size check, and mmap() of zero bytes fails with EINVAL
	fd = mkstemp(path);
	if (fd < 0) {
		printf("FAILED: mkstemp(); errno(%d)\n", errno);
		return 1;
	}
	close(fd);

	err = hostmem_hugepage_import("/nonexistent/upcie-hugepage", &hp, &config);
	hostmem_hugepage_free(&hp);
	failed += check("hostmem_hugepage_import() of a missing path", err, -ENOENT);

	err = hostmem_hugepage_import(path, &hp, &config);
	hostmem_hugepage_free(&hp);
	unlink(path);
	failed += check("hostmem_hugepage_import() of an empty file", err, -EINVAL);

	return failed;
}

static int
test_no_free_descriptor(void)
{
	struct hostmem_config config = {
		.backend = HOSTMEM_BACKEND_MEMFD, .pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp = {0};
	struct rlimit saved;
	uint64_t phys = 0;
	int hugepgsz = 0;
	int failed = 0;
	int err[3];

	err[0] = nofile_exhaust(&saved);
	if (err[0]) {
		printf("FAILED: lowering RLIMIT_NOFILE; err(%d)\n", err[0]);
		return 1;
	}
	err[0] = hostmem_hugepage_alloc(4096, &hp, &config);
	err[1] = hostmem_pagemap_virt_to_phys((void *)&phys, &phys);
	err[2] = hostmem_config_get_hugepgsz(&hugepgsz);
	setrlimit(RLIMIT_NOFILE, &saved);
	hostmem_hugepage_free(&hp);

	failed += check("hostmem_hugepage_alloc() without a free descriptor", err[0], -EMFILE);
	failed +=
		check("hostmem_pagemap_virt_to_phys() without a free descriptor", err[1], -EMFILE);
	failed +=
		check("hostmem_config_get_hugepgsz() without a free descriptor", err[2], -EMFILE);

	return failed;
}

static int
test_submit_with_an_empty_pool(void)
{
#ifdef NDEBUG
	struct nvme_qpair qp = {0};
	struct nvme_command cmd = {0};
	struct nvme_completion cpl = {0};
	int err;

	// A zeroed pool has no request left; with assert enabled nvme_request_alloc() aborts
	qp.rpool = calloc(1, sizeof(*qp.rpool));
	if (!qp.rpool) {
		printf("FAILED: calloc(); errno(%d)\n", errno);
		return 1;
	}
	err = nvme_qpair_submit_sync(&qp, &cmd, 0, &cpl);
	free(qp.rpool);

	return check("nvme_qpair_submit_sync() with an empty request pool", err, -ENOMEM);
#else
	printf("SKIPPED: nvme_request_alloc() aborts on an empty pool with assert enabled\n");
	return 0;
#endif
}

int
main(void)
{
	int failed = 0;
	int err;

	err = stderr_fails();
	if (err) {
		printf("FAILED: redirecting stderr to a pipe without a reader; err(%d)\n", err);
		return EXIT_FAILURE;
	}
	failed += test_import();
	failed += test_no_free_descriptor();
	failed += test_submit_with_an_empty_pool();
	stderr_restore();

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
