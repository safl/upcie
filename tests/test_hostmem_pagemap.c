// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Physical addresses from /proc/self/pagemap
 * ==========================================
 *
 * In the pagemap that a process without CAP_SYS_ADMIN reads, the kernel
 * reports page frame number 0 for every page. hostmem_pagemap_virt_to_phys()
 * must then return -EPERM rather than physical address 0, a hugepage
 * allocated or imported must have no phys_lut, and hostmem_heap_init() must
 * succeed without physical addresses. With CAP_SYS_ADMIN, the physical address
 * is the one pagemap reports. The test checks the case of the running process,
 * and config.hugetlb_path is a directory that mkdtemp() creates, not a
 * hugetlbfs mount.
 *
 * An address above the task size has no pagemap entry, and
 * hostmem_pagemap_virt_to_phys() returns -EIO.
 */
#include <upcie/upcie.h>
#include <signal.h>
#include <sys/wait.h>

#ifndef NDEBUG
/**
 * Return 1 when hostmem_heap_block_vtp() (dma=0) or hostmem_dma_v2p() (dma=1)
 * aborts, and 0 otherwise
 */
static int
lookup_aborts(struct hostmem_heap *heap, void *block, int dma)
{
	int status = 0;
	pid_t pid = fork();

	if (pid == 0) {
		// The assert must fail; the child writes its message to /dev/null, not to the test log
		int null = open("/dev/null", O_WRONLY);

		if (null >= 0) {
			dup2(null, STDERR_FILENO);
		}
		if (dma) {
			hostmem_dma_v2p(heap, block);
		} else {
			hostmem_heap_block_vtp(heap, block);
		}
		_exit(0);
	}
	if ((pid < 0) || (waitpid(pid, &status, 0) != pid)) {
		return 0;
	}

	return WIFSIGNALED(status) && (WTERMSIG(status) == SIGABRT);
}
#endif

/**
 * Return the page frame number that pagemap reports for virt, or -1 when the
 * page is not present
 */
static int64_t
raw_pfn(void *virt)
{
	uint64_t entry = 0;
	off_t off = (off_t)((uintptr_t)virt / getpagesize()) * 8;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	if (fd < 0) {
		return -1;
	}
	if ((pread(fd, &entry, 8, off) != 8) || !(entry & (1ULL << 63))) {
		close(fd);
		return -1;
	}
	close(fd);

	return (int64_t)(entry & ((1ULL << 55) - 1));
}

int
main(void)
{
	struct hostmem_config config = {.backend = HOSTMEM_BACKEND_HUGETLBFS,
					.pagesize = 4096,
					.hugepgsz = 4096,
					.hugepgsz_shift = 12};
	struct hostmem_hugepage hp = {0}, imported = {0};
	struct hostmem_heap heap;
	void *block;
	char dir[] = "/tmp/upcie-pagemap-XXXXXX";
	uint64_t phys = 0;
	volatile char *page;
	int64_t pfn;
	int err;

	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		printf("FAILED: mmap(); errno(%d)\n", errno);
		return EXIT_FAILURE;
	}
	page[0] = 1;

	pfn = raw_pfn((void *)page);
	if (pfn < 0) {
		printf("FAILED: no pagemap entry for a present page\n");
		return EXIT_FAILURE;
	}

	err = hostmem_pagemap_virt_to_phys((void *)(page + 0x123), &phys);
	if (!pfn && (err != -EPERM)) {
		printf("FAILED: page frame number 0; err(%d) phys(0x%" PRIx64
		       "), expected -EPERM\n",
		       err, phys);
		return EXIT_FAILURE;
	}
	if (pfn && (err || (phys != (uint64_t)pfn * getpagesize() + 0x123))) {
		printf("FAILED: page frame number 0x%" PRIx64 "; err(%d) phys(0x%" PRIx64 ")\n",
		       (uint64_t)pfn, err, phys);
		return EXIT_FAILURE;
	}

	// Above the task size, pread() of pagemap returns 0 bytes and leaves errno as it was
	phys = 0;
	errno = 0;
	err = hostmem_pagemap_virt_to_phys((void *)0xffff800000000000ULL, &phys);
	if ((err != -EIO) || phys) {
		printf("FAILED: an address above the task size; err(%d) phys(0x%" PRIx64 ")\n",
		       err, phys);
		return EXIT_FAILURE;
	}

	if (!mkdtemp(dir)) {
		printf("FAILED: mkdtemp(); errno(%d)\n", errno);
		return EXIT_FAILURE;
	}
	snprintf(config.hugetlb_path, sizeof(config.hugetlb_path), "%s", dir);

	// Non-zero values before the calls, so that the checks detect a call that does not set phys
	// or nphys
	hp.phys = 1;
	hp.nphys = 7;
	imported.phys = 1;
	imported.nphys = 7;
	err = hostmem_hugepage_alloc(4096, &hp, &config);
	if (err) {
		printf("FAILED: hostmem_hugepage_alloc(); err(%d)\n", err);
		rmdir(dir);
		return EXIT_FAILURE;
	}
	err = hostmem_hugepage_import(hp.path, &imported, &config);
	if (err || imported.nphys ||
	    (!pfn && (hp.phys_lut || hp.nphys || hp.phys || imported.phys)) ||
	    (pfn && (!hp.phys_lut || (hp.nphys != 1) || !hp.phys || (hp.phys != imported.phys)))) {
		printf("FAILED: import err(%d); alloc phys_lut(%p) nphys(%zu) phys(0x%" PRIx64
		       "); import nphys(%zu) phys(0x%" PRIx64 ")\n",
		       err, (void *)hp.phys_lut, hp.nphys, hp.phys, imported.nphys, imported.phys);
		hostmem_hugepage_free(&imported);
		hostmem_hugepage_free(&hp);
		rmdir(dir);
		return EXIT_FAILURE;
	}
	hostmem_hugepage_free(&imported);
	hostmem_hugepage_free(&hp);

	err = hostmem_heap_init(&heap, 8192, &config);
	if (err) {
		printf("FAILED: hostmem_heap_init(); err(%d)\n", err);
		rmdir(dir);
		return EXIT_FAILURE;
	}
	block = hostmem_heap_block_alloc(&heap, 4096);
	phys = 0;
	err = block ? hostmem_heap_block_virt_to_phys(&heap, block, &phys) : -ENOMEM;
	if ((hostmem_heap_has_phys(&heap) != (pfn != 0)) || (!pfn && (err != -EPERM)) ||
	    (pfn && (err || !phys))) {
		printf("FAILED: heap has_phys(%d); virt_to_phys err(%d) phys(0x%" PRIx64 ")\n",
		       hostmem_heap_has_phys(&heap), err, phys);
		hostmem_heap_term(&heap);
		rmdir(dir);
		return EXIT_FAILURE;
	}
#ifndef NDEBUG
	if (!pfn && (!lookup_aborts(&heap, block, 0) || !lookup_aborts(&heap, block, 1))) {
		printf("FAILED: a lookup in a heap without physical addresses did not abort\n");
		hostmem_heap_term(&heap);
		rmdir(dir);
		return EXIT_FAILURE;
	}
#endif
	if (pfn && ((hostmem_heap_block_vtp(&heap, block) != phys) ||
		    (hostmem_dma_v2p(&heap, block) != phys))) {
		printf("FAILED: hostmem_heap_block_vtp() or hostmem_dma_v2p() differs from "
		       "0x%" PRIx64 "\n",
		       phys);
		hostmem_heap_term(&heap);
		rmdir(dir);
		return EXIT_FAILURE;
	}
	hostmem_heap_term(&heap);
	rmdir(dir);

	printf("PASSED: pagemap %s\n", pfn ? "reports physical addresses"
					   : "reports page frame number 0, and "
					     "hostmem_pagemap_virt_to_phys() returns -EPERM");

	return EXIT_SUCCESS;
}
