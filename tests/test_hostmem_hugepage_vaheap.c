// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The heap of hostmem_hugepage_vaheap.h, with and without CAP_SYS_ADMIN
 * ====================================================================
 *
 * The heap returns memory by virtual address only, so the heap must work in a
 * process that cannot read physical addresses from /proc/self/pagemap, and it
 * must store no physical address in a process that can. The test prints which
 * of the two the process is, from a hostmem_hugepage_alloc() of its own, and
 * tests/test_hostmem_hugepage_vaheap.py runs it as root. The test passes a
 * directory in /tmp as the hugetlbfs mount and the page size as the hugepage
 * size, so it needs no hugepages.
 *
 * With the argument 'hugepages', the test needs reserved hugepages, and
 * tests/test_hostmem_hugepage_vaheap.py runs it so on the CI guests.
 */
#include <upcie/upcie.h>

#define NPAGES 8

#define CHECK(cond)                                                               \
	do {                                                                      \
		if (!(cond)) {                                                    \
			printf("FAILED: %s:%d: %s\n", __func__, __LINE__, #cond); \
			return 1;                                                 \
		}                                                                 \
	} while (0)

static int
inside(struct hostmem_hugepage_vaheap *vaheap, void *ptr, size_t size)
{
	char *base = vaheap->memory.virt, *p = ptr;

	return p && (p >= base) && (p + size <= base + vaheap->memory.size);
}

/**
 * Return 1 when hostmem_hugepage_alloc() fills phys_lut in this process, 0 when
 * it does not, or -1 on error
 */
static int
plain_has_phys_lut(struct hostmem_config *config)
{
	struct hostmem_hugepage plain = {0};
	int has;

	if (hostmem_hugepage_alloc(config->hugepgsz, &plain, config)) {
		return -1;
	}
	has = plain.phys_lut != NULL;
	hostmem_hugepage_free(&plain);

	return has;
}

static int
test_vaheap(struct hostmem_config *config)
{
	const size_t page = config->pagesize;
	struct hostmem_hugepage_vaheap vaheap;
	uint8_t *buf[NPAGES], *a, *b, *arr, *next;
	int fd;

	CHECK(hostmem_hugepage_vaheap_init(NULL, NPAGES * page, config) == -EINVAL);
	CHECK(hostmem_hugepage_vaheap_init(&vaheap, NPAGES * page, NULL) == -EINVAL);
	CHECK(hostmem_hugepage_vaheap_init(&vaheap, NPAGES * page + 1, config) == -EINVAL);
	CHECK(!vaheap.memory.virt && !vaheap.heap.freelist);

	CHECK(!hostmem_hugepage_vaheap_init(&vaheap, NPAGES * page, config));
	CHECK(vaheap.memory.virt && (vaheap.memory.size == NPAGES * page));
	// The heap stores no physical address in either kind of process
	CHECK(!vaheap.memory.phys_lut && !vaheap.memory.nphys && !vaheap.memory.phys);
	CHECK(!hostmem_hugepage_vaheap_used(&vaheap) && !hostmem_hugepage_vaheap_used(NULL));

	// Invalid arguments fail with EINVAL
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc(NULL, page) && (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc(&vaheap, 0) && (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(NULL, page, page) && (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 0) && (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 3 * page) &&
	      (errno == EINVAL));
	// The hugepages are aligned to the hugepage size, which is one page here, and no further
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 2 * page) &&
	      (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_array(&vaheap, 0, page) && (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_array(&vaheap, SIZE_MAX / 2 + 2, 2) &&
	      (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_array(NULL, 1, page) && (errno == EINVAL));

	// Allocations are in the hugepages, page-aligned, writable and do not overlap
	a = hostmem_hugepage_vaheap_alloc(&vaheap, 1);
	b = hostmem_hugepage_vaheap_alloc(&vaheap, page + 1);
	CHECK(inside(&vaheap, a, page) && inside(&vaheap, b, 2 * page));
	CHECK(!((uintptr_t)a % page) && !((uintptr_t)b % page));
	CHECK((b >= a + page) || (a >= b + 2 * page));
	memset(a, 0xA5, page);
	memset(b, 0x5A, 2 * page);
	CHECK((a[0] == 0xA5) && (a[page - 1] == 0xA5) && (b[0] == 0x5A));
	CHECK(hostmem_hugepage_vaheap_used(&vaheap) == 3 * page);

	// An array has the size of its elements, and the next allocation follows it
	arr = hostmem_hugepage_vaheap_alloc_array(&vaheap, 3, 100);
	CHECK(inside(&vaheap, arr, 300) && !((uintptr_t)arr % page));
	memset(arr, 0xC3, 300);
	next = hostmem_hugepage_vaheap_alloc_array(&vaheap, 1, 1);
	CHECK(next == arr + page);
	hostmem_hugepage_vaheap_free(&vaheap, next);
	hostmem_hugepage_vaheap_free(&vaheap, arr);

	// An explicit alignment of at most the hugepage size succeeds
	arr = hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, page);
	CHECK(inside(&vaheap, arr, page) && !((uintptr_t)arr % page));
	CHECK((a[0] == 0xA5) && (b[2 * page - 1] == 0x5A));

	// Pointers that the heap did not return free nothing
	hostmem_hugepage_vaheap_free(&vaheap, NULL);
	hostmem_hugepage_vaheap_free(NULL, a);
	hostmem_hugepage_vaheap_free(&vaheap, (uint8_t *)vaheap.memory.virt - page);
	hostmem_hugepage_vaheap_free(&vaheap, (uint8_t *)vaheap.memory.virt + NPAGES * page);
	hostmem_hugepage_vaheap_free(&vaheap, a + 8);
	// a is the first block of the freelist
	CHECK(!vaheap.heap.freelist->free);

	hostmem_hugepage_vaheap_free(&vaheap, arr);
	hostmem_hugepage_vaheap_free(&vaheap, b);
	hostmem_hugepage_vaheap_free(&vaheap, a);

	// A full heap fails with ENOMEM, and a freed block is allocated again
	for (int i = 0; i < NPAGES; ++i) {
		buf[i] = hostmem_hugepage_vaheap_alloc(&vaheap, page);
		CHECK(buf[i] == (uint8_t *)vaheap.memory.virt + i * page);
	}
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc(&vaheap, 1) && (errno == ENOMEM));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_array(&vaheap, 1, 1) && (errno == ENOMEM));
	hostmem_hugepage_vaheap_free(&vaheap, buf[2]);
	CHECK(hostmem_hugepage_vaheap_alloc(&vaheap, page) == buf[2]);

	// Freed in any order, the blocks coalesce into the whole heap
	for (int i = 0; i < NPAGES; i += 2) {
		hostmem_hugepage_vaheap_free(&vaheap, buf[i]);
	}
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc(&vaheap, 2 * page) && (errno == ENOMEM));
	for (int i = 1; i < NPAGES; i += 2) {
		hostmem_hugepage_vaheap_free(&vaheap, buf[i]);
	}
	CHECK(!hostmem_hugepage_vaheap_used(&vaheap));
	a = hostmem_hugepage_vaheap_alloc(&vaheap, NPAGES * page);
	CHECK(a == vaheap.memory.virt);
	CHECK(hostmem_hugepage_vaheap_used(&vaheap) == NPAGES * page);
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc(&vaheap, NPAGES * page + 1) && (errno == ENOMEM));

	CHECK(hostmem_hugepage_vaheap_pp(&vaheap) > 0);

	// The heap closes the file of its hugepages
	fd = vaheap.memory.fd;
	CHECK(fcntl(fd, F_GETFD) != -1);
	hostmem_hugepage_vaheap_term(&vaheap);
	CHECK(!vaheap.memory.virt && !vaheap.heap.freelist);
	errno = 0;
	CHECK((fcntl(fd, F_GETFD) == -1) && (errno == EBADF));
	hostmem_hugepage_vaheap_term(&vaheap);
	hostmem_hugepage_vaheap_term(NULL);

	// A heap that is not initialised allocates nothing
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, page) && (errno == EINVAL));

	return 0;
}

/**
 * Allocate at alignments up to a hugepage size of four pages
 *
 * mmap() places a file of a directory in /tmp at a multiple of the page size,
 * not of the hugepage size that the test configures, so the test checks the
 * offset in the hugepages where it would check the address on hugetlbfs.
 */
static int
test_alignment(struct hostmem_config *config)
{
	const size_t page = config->pagesize;
	struct hostmem_hugepage_vaheap vaheap;
	uint8_t *a, *b;

	CHECK(!hostmem_hugepage_vaheap_init(&vaheap, NPAGES * page, config));

	a = hostmem_hugepage_vaheap_alloc(&vaheap, page);
	CHECK(a == vaheap.memory.virt);
	// The default alignment is the page size, not the hugepage size
	CHECK(hostmem_hugepage_vaheap_alloc(&vaheap, page) == a + page);
	b = hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 4 * page);
	CHECK(b == a + 4 * page);
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 8 * page) &&
	      (errno == EINVAL));
	errno = 0;
	CHECK(!hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, 3 * page) &&
	      (errno == EINVAL));

	hostmem_hugepage_vaheap_term(&vaheap);

	return 0;
}

/**
 * With the argument 'hugepages', the test allocates from the hugepages that
 * hostmem_config_init() configures, and checks that an allocation aligned to
 * the hugepage size has an address that is a multiple of the hugepage size
 */
static int
test_hugepage_alignment(void)
{
	struct hostmem_hugepage_vaheap vaheap;
	struct hostmem_config config;
	size_t page, hugepgsz;
	uint8_t *a, *b;
	int err;

	err = hostmem_config_init(&config);
	if (err) {
		printf("FAILED: hostmem_config_init(); err(%d)\n", err);
		return 1;
	}
	page = (size_t)config.pagesize;
	hugepgsz = (size_t)config.hugepgsz;
	err = hostmem_hugepage_vaheap_init(&vaheap, 2 * hugepgsz, &config);
	if (err) {
		printf("FAILED: hostmem_hugepage_vaheap_init(); err(%d)\n", err);
		return 1;
	}

	a = hostmem_hugepage_vaheap_alloc(&vaheap, page);
	b = hostmem_hugepage_vaheap_alloc_aligned(&vaheap, page, hugepgsz);
	if (!a || !b || ((uintptr_t)b % hugepgsz) || (b != a + hugepgsz)) {
		printf("FAILED: hostmem_hugepage_vaheap_alloc_aligned() returned %p after %p, "
		       "hugepgsz(%zu)\n",
		       (void *)b, (void *)a, hugepgsz);
		hostmem_hugepage_vaheap_term(&vaheap);
		return 1;
	}
	hostmem_hugepage_vaheap_term(&vaheap);

	printf("PASSED: an allocation aligned to the hugepage size is at a multiple of %zu\n",
	       hugepgsz);

	return 0;
}

int
main(int argc, char **argv)
{
	struct hostmem_config config = {.backend = HOSTMEM_BACKEND_HUGETLBFS};
	char dir[] = "/tmp/upcie-vaheap-XXXXXX";
	int res, has_phys_lut;

	if ((argc == 2) && !strcmp(argv[1], "hugepages")) {
		return test_hugepage_alignment() ? EXIT_FAILURE : EXIT_SUCCESS;
	}

	config.pagesize = getpagesize();
	config.hugepgsz = config.pagesize;

	if (!mkdtemp(dir)) {
		printf("FAILED: mkdtemp(); errno(%d)\n", errno);
		return EXIT_FAILURE;
	}
	snprintf(config.hugetlb_path, sizeof(config.hugetlb_path), "%s", dir);

	has_phys_lut = plain_has_phys_lut(&config);
	res = (has_phys_lut < 0) || test_vaheap(&config);
	if (!res) {
		config.hugepgsz = 4 * config.pagesize;
		res = test_alignment(&config);
	}

	// The heap leaves no file on the mount
	if (rmdir(dir)) {
		printf("FAILED: rmdir(%s); errno(%d)\n", dir, errno);
		return EXIT_FAILURE;
	}
	if (res) {
		return EXIT_FAILURE;
	}

	printf("PASSED: hostmem_hugepage_vaheap stores no physical address; "
	       "hostmem_hugepage_alloc() in this process %s\n",
	       has_phys_lut ? "filled phys_lut" : "left phys_lut NULL");

	return EXIT_SUCCESS;
}
