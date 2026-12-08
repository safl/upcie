// SPDX-License-Identifier: GPL-2.0
/*
 * dmabuf_import_owner - two processes, one descriptor number, two buffers
 * ======================================================================
 *
 * The module stores an import on the open file of the device that the import
 * was made on. A descriptor number refers to a file only in the process that
 * has the descriptor open, so when two processes import different buffers
 * under the same number, DMABUF_IMPORT_DESCRIBE must report each process's own
 * buffer, and a second open of the device must not find an import made on the
 * first. DMABUF_IMPORT_ATTACH must fail with EOPNOTSUPP and create no import.
 *
 * What is compared is the byte count rather than the segment count. udmabuf
 * merges pages and the mapping may coalesce further, so how many segments a
 * buffer arrives as depends on where its pages landed; how many bytes it is
 * does not.
 *
 * Target-side (needs the stock /dev/udmabuf for UDMABUF_CREATE and the module
 * at /dev/dmabuf_import). The test exits 0 when every check passes, 1 when
 * DMABUF_IMPORT_DESCRIBE does not report a process's own buffer, a second open
 * of the device finds an import, or DMABUF_IMPORT_ATTACH does not fail with
 * EOPNOTSUPP, and 2 on an error of the test itself.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <linux/udmabuf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../module/dmabuf_import.h"

/* Both processes dup2() their dma-buf to this number, so the two imports
 * differ only in the process that made them. */
#define SHARED_FD 100

#define SMALL_PAGES 4
#define LARGE_PAGES 32

static int create_udmabuf(int udmabuf_fd, size_t size)
{
	struct udmabuf_create create;
	int memfd, dmabuf_fd;

	memfd = memfd_create("udmabuf-owner", MFD_ALLOW_SEALING);
	if (memfd < 0) {
		perror("memfd_create");
		return -1;
	}
	if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) || ftruncate(memfd, size)) {
		perror("seal/ftruncate");
		return -1;
	}

	memset(&create, 0, sizeof(create));
	create.memfd = memfd;
	create.offset = 0;
	create.size = size;

	dmabuf_fd = ioctl(udmabuf_fd, UDMABUF_CREATE, &create);
	close(memfd); /* the dma-buf holds what it needs of it */
	if (dmabuf_fd < 0) {
		perror("UDMABUF_CREATE");
		return -1;
	}
	return dmabuf_fd;
}

/* A descriptor closed without a DETACH leaves its import behind, and the
 * number can then be given to another buffer. Answering for the new buffer
 * with the old import would hand out the wrong addresses, so it is refused;
 * nothing is torn down, since the old import's addresses may still be in a
 * device. Returns 0 when refused as it should be, 1 when it answered anyway. */
static int reused_number_is_refused(int udmabuf_fd)
{
	struct dmabuf_import_attach_bdf attach;
	struct dmabuf_import_describe describe;
	int import_fd, small, large;

	import_fd = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	if (import_fd < 0) {
		perror("open /dev/dmabuf_import");
		return -1;
	}

	small = create_udmabuf(udmabuf_fd, (size_t)SMALL_PAGES * 4096);
	if (small < 0 || dup2(small, SHARED_FD) < 0) {
		return -1;
	}
	close(small);

	memset(&attach, 0, sizeof(attach));
	attach.fd = SHARED_FD;
	if (ioctl(import_fd, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		perror("attach the first buffer");
		return -1;
	}

	close(SHARED_FD); /* no DETACH: the import stays, as it is meant to */

	large = create_udmabuf(udmabuf_fd, (size_t)LARGE_PAGES * 4096);
	if (large < 0 || dup2(large, SHARED_FD) < 0) {
		return -1;
	}
	close(large);

	memset(&describe, 0, sizeof(describe));
	describe.fd = SHARED_FD;
	if (!ioctl(import_fd, DMABUF_IMPORT_DESCRIBE, &describe)) {
		fprintf(stderr,
			"FAIL: a re-used descriptor was answered with %llu pages,"
			" the buffer it now names is %d\n",
			(unsigned long long)(describe.nbytes / 4096), LARGE_PAGES);
		return 1;
	}
	if (errno != ESTALE) {
		fprintf(stderr, "FAIL: refused with errno %d, expected ESTALE\n", errno);
		return 1;
	}

	/* The same refusal on the way in, not only on the way out. */
	memset(&attach, 0, sizeof(attach));
	attach.fd = SHARED_FD;
	if (!ioctl(import_fd, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		fprintf(stderr, "FAIL: re-attach on a re-used descriptor was allowed\n");
		return 1;
	}
	if (errno != ESTALE) {
		fprintf(stderr, "FAIL: re-attach refused with errno %d, expected ESTALE\n",
			errno);
		return 1;
	}

	/* Detaching the import the number used to name settles it, and must work
	 * even though that descriptor is long gone. */
	if (ioctl(import_fd, DMABUF_IMPORT_DETACH, &(int){SHARED_FD})) {
		perror("detach the stale import");
		return 1;
	}

	memset(&attach, 0, sizeof(attach));
	attach.fd = SHARED_FD;
	if (ioctl(import_fd, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		perror("attach after detaching the stale import");
		return 1;
	}

	printf("re-used descriptor: refused until detached, as it should be\n");
	close(import_fd);

	return 0;
}

/* Import `pages` pages on SHARED_FD; returns the size in pages that the module
 * reports back for it, REFUSED when the module answered ESTALE, or -1 on
 * error. import_fd is left open, since closing it detaches the import. */
#define REFUSED (-2)

static int import_on_shared_fd(int pages)
{
	struct dmabuf_import_describe describe;
	struct dmabuf_import_attach_bdf attach;
	int udmabuf_fd, import_fd, dmabuf_fd;

	udmabuf_fd = open("/dev/udmabuf", O_RDWR);
	if (udmabuf_fd < 0) {
		perror("open /dev/udmabuf");
		return -1;
	}
	import_fd = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	if (import_fd < 0) {
		perror("open /dev/dmabuf_import");
		return -1;
	}

	dmabuf_fd = create_udmabuf(udmabuf_fd, (size_t)pages * 4096);
	if (dmabuf_fd < 0)
		return -1;

	if (dup2(dmabuf_fd, SHARED_FD) < 0) {
		perror("dup2");
		return -1;
	}

	memset(&attach, 0, sizeof(attach));
	attach.fd = SHARED_FD;
	if (ioctl(import_fd, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		if (errno == ESTALE)
			return REFUSED;
		perror("DMABUF_IMPORT_ATTACH_BDF");
		return -1;
	}

	memset(&describe, 0, sizeof(describe));
	describe.fd = SHARED_FD;
	if (ioctl(import_fd, DMABUF_IMPORT_DESCRIBE, &describe)) {
		if (errno == ESTALE)
			return REFUSED;
		perror("DMABUF_IMPORT_DESCRIBE");
		return -1;
	}

	return (int)(describe.nbytes / 4096);
}

/* Parent imports SMALL_PAGES and holds it; child imports LARGE_PAGES on the
 * same descriptor number. Returns the count the child was given, REFUSED when
 * the module answered it ESTALE, or -1 on error. The page counts and these
 * two ride the child's exit status, so they must all stay under 254. */
#define EXIT_REFUSED 254
#define EXIT_ERROR   255

static int collide(void)
{
	int sync_pipe[2], parent_count, status;
	pid_t pid;
	char tok;

	if (pipe(sync_pipe)) {
		perror("pipe");
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return -1;
	}

	if (pid == 0) {
		int count;

		close(sync_pipe[1]);
		if (read(sync_pipe[0], &tok, 1) != 1)
			_exit(EXIT_ERROR);

		count = import_on_shared_fd(LARGE_PAGES);
		if (count == REFUSED)
			_exit(EXIT_REFUSED);
		_exit(count < 0 ? EXIT_ERROR : count);
	}

	close(sync_pipe[0]);

	parent_count = import_on_shared_fd(SMALL_PAGES);
	if (parent_count != SMALL_PAGES) {
		fprintf(stderr, "parent: got %d pages, expected %d\n", parent_count,
			SMALL_PAGES);
		return -1;
	}

	if (write(sync_pipe[1], "x", 1) != 1)
		return -1;
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status))
		return -1;
	if (WEXITSTATUS(status) == EXIT_ERROR)
		return -1;

	if (WEXITSTATUS(status) == EXIT_REFUSED)
		return REFUSED;

	return WEXITSTATUS(status);
}

/* Import on one open of the device and look the import up through a second
 * open. Returns 0 when the lookup on the second open finds nothing, 1 when it
 * finds the import, -1 on error. */
static int other_file_finds_nothing(int udmabuf_fd)
{
	struct dmabuf_import_attach_bdf attach;
	struct dmabuf_import_describe describe;
	int first, second, dmabuf_fd;

	first = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	second = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	if (first < 0 || second < 0) {
		perror("open /dev/dmabuf_import");
		return -1;
	}
	dmabuf_fd = create_udmabuf(udmabuf_fd, (size_t)SMALL_PAGES * 4096);
	if (dmabuf_fd < 0)
		return -1;

	memset(&attach, 0, sizeof(attach));
	attach.fd = dmabuf_fd;
	if (ioctl(first, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		perror("attach on the first open");
		return -1;
	}

	memset(&describe, 0, sizeof(describe));
	describe.fd = dmabuf_fd;
	if (!ioctl(second, DMABUF_IMPORT_DESCRIBE, &describe)) {
		fprintf(stderr, "FAIL: a second open of the device found the import\n");
		return 1;
	}
	if (!ioctl(second, DMABUF_IMPORT_DETACH, &dmabuf_fd)) {
		fprintf(stderr, "FAIL: a second open of the device detached the import\n");
		return 1;
	}

	memset(&describe, 0, sizeof(describe));
	describe.fd = dmabuf_fd;
	if (ioctl(first, DMABUF_IMPORT_DESCRIBE, &describe)) {
		perror("describe on the first open");
		return -1;
	}

	close(second);
	close(first);
	close(dmabuf_fd);

	return 0;
}

/* Returns 0 when DMABUF_IMPORT_ATTACH fails with EOPNOTSUPP and creates no
 * import, 1 otherwise, -1 on error. */
static int old_attach_is_unsupported(int udmabuf_fd)
{
	struct dmabuf_import_describe describe;
	struct dmabuf_import_attach attach;
	int import_fd, dmabuf_fd;

	import_fd = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	if (import_fd < 0) {
		perror("open /dev/dmabuf_import");
		return -1;
	}
	dmabuf_fd = create_udmabuf(udmabuf_fd, (size_t)SMALL_PAGES * 4096);
	if (dmabuf_fd < 0)
		return -1;

	memset(&attach, 0, sizeof(attach));
	attach.fd = dmabuf_fd;
	if (!ioctl(import_fd, DMABUF_IMPORT_ATTACH, &attach)) {
		fprintf(stderr, "FAIL: DMABUF_IMPORT_ATTACH succeeded\n");
		return 1;
	}
	if (errno != EOPNOTSUPP) {
		fprintf(stderr, "FAIL: DMABUF_IMPORT_ATTACH failed with errno %d, expected"
				" EOPNOTSUPP\n", errno);
		return 1;
	}

	memset(&describe, 0, sizeof(describe));
	describe.fd = dmabuf_fd;
	if (!ioctl(import_fd, DMABUF_IMPORT_DESCRIBE, &describe)) {
		fprintf(stderr, "FAIL: DMABUF_IMPORT_ATTACH created an import\n");
		return 1;
	}

	printf("DMABUF_IMPORT_ATTACH failed with EOPNOTSUPP, as expected\n");
	close(dmabuf_fd);
	close(import_fd);

	return 0;
}

int main(void)
{
	int count, udmabuf_fd, stale, other, old;

	udmabuf_fd = open("/dev/udmabuf", O_RDWR);
	if (udmabuf_fd < 0) {
		perror("open /dev/udmabuf");
		return 2;
	}

	stale = reused_number_is_refused(udmabuf_fd);
	if (stale < 0) {
		return 2;
	}
	other = other_file_finds_nothing(udmabuf_fd);
	old = old_attach_is_unsupported(udmabuf_fd);
	if (other < 0 || old < 0) {
		return 2;
	}
	close(udmabuf_fd);

	/* collide() returns REFUSED when the second import fails with ESTALE.
	 * The child imports through its own open of the device, on which the
	 * descriptor number has no import yet, so ESTALE is a defect of the
	 * module, and the check below reports it as a failure. */
	count = collide();
	if (count == -1)
		return 2;

	if (count == REFUSED)
		printf("second import failed with ESTALE; its own is %d pages\n",
		       LARGE_PAGES);
	else
		printf("second import has %d pages, its own buffer has %d\n", count,
		       LARGE_PAGES);

	if (count != LARGE_PAGES) {
		fprintf(stderr, "FAIL: DMABUF_IMPORT_DESCRIBE did not report the second"
				" process's own buffer\n");
		return 1;
	}

	return (stale || other || old) ? 1 : 0;
}
