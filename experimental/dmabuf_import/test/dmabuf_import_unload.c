// SPDX-License-Identifier: GPL-2.0
/*
 * dmabuf_import_unload - an import of a process that exits without a DETACH
 * ========================================================================
 *
 * The module stores an import on the open file of the device that the import
 * was made on, so the module detaches the import in dmabuf_import_release()
 * when the kernel closes the file of a process that exits without a DETACH.
 *
 * The parent creates a dma-buf, and a child attaches it with
 * DMABUF_IMPORT_ATTACH_BDF and exits without detaching. An import increments
 * the reference count of the dma-buf's file, which the "count" line of the
 * dma-buf's fdinfo shows. After the parent reaps the child, the count must be
 * 1, for the parent's one descriptor; a higher count means that the module did
 * not release the import when the child exited.
 *
 * Target-side (needs the stock /dev/udmabuf for UDMABUF_CREATE and the module
 * at /dev/dmabuf_import). The test exits 0 when the module released the
 * import, and 1 when the module did not release it or when the test could not
 * create the dma-buf or the import.
 */
#define _GNU_SOURCE

#include <fcntl.h>
#include <linux/memfd.h>
#include <linux/udmabuf.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../module/dmabuf_import.h"

#define BUFFER_SIZE (2UL * 1024 * 1024)

static int create_dmabuf(void)
{
	struct udmabuf_create create = {0};
	int udmabuf_fd, memfd, dmabuf_fd;

	udmabuf_fd = open("/dev/udmabuf", O_RDWR);
	if (udmabuf_fd < 0) {
		perror("open /dev/udmabuf");
		return -1;
	}

	memfd = memfd_create("dmabuf-import-unload", MFD_ALLOW_SEALING);
	if (memfd < 0) {
		perror("memfd_create");
		return -1;
	}
	if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) || ftruncate(memfd, BUFFER_SIZE)) {
		perror("seal/ftruncate");
		return -1;
	}

	create.memfd = memfd;
	create.size = BUFFER_SIZE;
	dmabuf_fd = ioctl(udmabuf_fd, UDMABUF_CREATE, &create);
	close(memfd); /* the dma-buf holds what it needs of it */
	close(udmabuf_fd);
	if (dmabuf_fd < 0) {
		perror("UDMABUF_CREATE");
		return -1;
	}

	return dmabuf_fd;
}

/* Return the reference count of the dma-buf's file from its fdinfo */
static long dmabuf_count(int dmabuf_fd)
{
	char path[64], line[128];
	long count = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", dmabuf_fd);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "count: %ld", &count) == 1)
			break;
	}
	fclose(f);

	return count;
}

static int attach_and_exit(int dmabuf_fd)
{
	struct dmabuf_import_attach_bdf attach = {0};
	int import_fd;

	import_fd = open(DMABUF_IMPORT_DEVPATH, O_RDWR);
	if (import_fd < 0) {
		perror("open " DMABUF_IMPORT_DEVPATH);
		return 1;
	}

	attach.fd = dmabuf_fd;
	if (ioctl(import_fd, DMABUF_IMPORT_ATTACH_BDF, &attach)) {
		perror("DMABUF_IMPORT_ATTACH_BDF");
		return 1;
	}

	printf("%zu MiB imported as %u segments, count %ld; exiting without detaching it\n",
	       BUFFER_SIZE / (1024 * 1024), attach.count, dmabuf_count(dmabuf_fd));
	fflush(stdout);

	return 0;
}

int main(void)
{
	long count;
	int dmabuf_fd, status;
	pid_t pid;

	dmabuf_fd = create_dmabuf();
	if (dmabuf_fd < 0)
		return 1;
	if (dmabuf_count(dmabuf_fd) != 1) {
		printf("FAILED: a new dma-buf has count %ld\n", dmabuf_count(dmabuf_fd));
		return 1;
	}

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (!pid)
		_exit(attach_and_exit(dmabuf_fd));

	if ((waitpid(pid, &status, 0) != pid) || !WIFEXITED(status) || WEXITSTATUS(status))
		return 1;

	count = dmabuf_count(dmabuf_fd);
	if (count != 1) {
		printf("FAILED: the dma-buf has count %ld after the process exited\n", count);
		return 1;
	}

	printf("PASSED: the import was released when the process exited\n");
	return 0;
}
