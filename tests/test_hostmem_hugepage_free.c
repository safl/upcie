// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Free a hugepage descriptor without a mapping or an open file
 * ============================================================
 *
 * A caller's cleanup path frees a descriptor whether or not the allocation
 * succeeded. The test makes hostmem_hugepage_alloc() fail without hugepages:
 * in ftruncate(), by lowering RLIMIT_FSIZE below the size of the hugetlbfs
 * file, and in mmap(), by requesting 2^19 hugepages.
 * hostmem_hugepage_import() fails in open() of a missing path, and in mmap() of
 * an empty file. Before the alloc of a bad size, the alloc whose ftruncate()
 * fails, the import of a NULL path and the import whose open() fails, the test
 * sets virt to a mapped page and phys_lut to a table that the caller owns, as
 * in a reused descriptor, so hostmem_hugepage_free() must neither unmap the
 * page nor free the table.
 *
 * Freeing an import, failed or not, must not unlink the imported file.
 */
#include <upcie/upcie.h>
#include <signal.h>
#include <sys/resource.h>

static uint64_t caller_lut[4];

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

static void *
map_page(void)
{
	void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return (page == MAP_FAILED) ? NULL : page;
}

static int
is_mapped(void *page)
{
	unsigned char vec;

	return !mincore(page, 4096, &vec);
}

/**
 * Set the descriptor as a reused one can have it: virt is a page that the
 * caller mapped, and phys_lut is a table that the caller owns
 */
static void
reuse(struct hostmem_hugepage *hp, void *page)
{
	memset(hp, 0, sizeof(*hp));
	hp->virt = page;
	hp->size = 4096;
	hp->phys_lut = caller_lut;
}

static int
test_free_of_a_zeroed_descriptor(void)
{
	struct hostmem_hugepage hp = {0};
	int fd;

	fd = open("/dev/null", O_RDONLY);
	if ((fd < 0) || (dup2(fd, 0) != 0)) {
		printf("FAILED: dup2() of /dev/null to fd 0 failed; errno(%d)\n", errno);
		return 1;
	}
	close(fd);

	hostmem_hugepage_free(&hp);
	if (!is_open(0)) {
		printf("FAILED: freeing a zeroed descriptor closed fd 0\n");
		return 1;
	}

	hostmem_hugepage_free(&hp);
	if (!is_open(0)) {
		printf("FAILED: freeing a descriptor twice closed fd 0\n");
		return 1;
	}

	printf("PASSED: freeing a zeroed descriptor, once and twice, leaves fd 0 open\n");
	return 0;
}

static int
test_alloc_with_an_unknown_backend(void)
{
	struct hostmem_config config = {.pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp = {0};
	int err, fd;

	fd = open("/dev/null", O_RDONLY);
	if ((fd < 0) || (dup2(fd, 0) != 0)) {
		printf("FAILED: dup2() of /dev/null to fd 0 failed; errno(%d)\n", errno);
		return 1;
	}
	close(fd);

	err = hostmem_hugepage_alloc(4096, &hp, &config);
	hostmem_hugepage_free(&hp);
	if ((err != -EINVAL) || !is_open(0)) {
		printf("FAILED: alloc with backend(%d) returned err(%d); fd 0 is %s\n",
		       config.backend, err, is_open(0) ? "open" : "closed");
		return 1;
	}

	printf("PASSED: alloc with an unknown backend returns -EINVAL and leaves fd 0 open\n");
	return 0;
}

static int
test_zeroed_config(void)
{
	struct hostmem_config config = {0};
	struct hostmem_hugepage hp = {0};
	int err;

	err = hostmem_hugepage_alloc(4096, &hp, &config);
	hostmem_hugepage_free(&hp);
	if (err != -EINVAL) {
		printf("FAILED: alloc with a zeroed config returned err(%d)\n", err);
		return 1;
	}

	config.backend = HOSTMEM_BACKEND_MEMFD;
	err = hostmem_hugepage_alloc(4096, &hp, &config);
	hostmem_hugepage_free(&hp);
	config.backend = 0;
	if (err != -EINVAL) {
		printf("FAILED: alloc with a memfd backend and hugepgsz 0 returned err(%d)\n",
		       err);
		return 1;
	}

	err = hostmem_hugepage_import("/dev/null", &hp, &config);
	hostmem_hugepage_free(&hp);
	if (err != -EINVAL) {
		printf("FAILED: import with a zeroed config returned err(%d)\n", err);
		return 1;
	}

	// alloc writes and import reads one byte per pagesize bytes, so pagesize must be above 0.
	// The import opens a memfd of 4096 bytes, so that only hugepgsz and pagesize can make
	// hostmem_hugepage_import() fail
	{
		struct {
			int hugepgsz;
			int pagesize;
			int alloc;
		} cases[] = {
			{4096, 0, 1}, {4096, -1, 1}, {0, 4096, 0}, {4096, 0, 0}, {4096, -1, 0},
		};
		char path[64];
		int fd = memfd_create("upcie-sizes", MFD_CLOEXEC);

		if ((fd < 0) || ftruncate(fd, 4096)) {
			printf("FAILED: memfd_create() or ftruncate(); errno(%d)\n", errno);
			return 1;
		}
		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		config.backend = HOSTMEM_BACKEND_MEMFD;
		for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
			config.hugepgsz = cases[i].hugepgsz;
			config.pagesize = cases[i].pagesize;
			err = cases[i].alloc ? hostmem_hugepage_alloc(4096, &hp, &config)
					     : hostmem_hugepage_import(path, &hp, &config);
			hostmem_hugepage_free(&hp);
			if (err != -EINVAL) {
				printf("FAILED: %s with hugepgsz(%d) pagesize(%d) returned "
				       "err(%d)\n",
				       cases[i].alloc ? "alloc" : "import", cases[i].hugepgsz,
				       cases[i].pagesize, err);
				close(fd);
				return 1;
			}
		}
		close(fd);
	}

	printf("PASSED: alloc and import with a zeroed config, hugepgsz 0 or pagesize 0 or less "
	       "return -EINVAL\n");
	return 0;
}

static int
test_free_after_a_failed_alloc(void)
{
	struct hostmem_config config = {0};
	struct hostmem_hugepage hp;
	struct rlimit fsize, low = {0};
	char dir[] = "/tmp/upcie-hugepage-free-XXXXXX";
	void *page = map_page();
	int err, other;

	if (!page || !mkdtemp(dir)) {
		printf("FAILED: map_page() or mkdtemp(); errno(%d)\n", errno);
		return 1;
	}
	snprintf(config.hugetlb_path, sizeof(config.hugetlb_path), "%s", dir);
	config.backend = HOSTMEM_BACKEND_HUGETLBFS;
	config.pagesize = 4096;
	config.hugepgsz = 4096;

	reuse(&hp, page);
	if (hostmem_hugepage_alloc(4097, &hp, &config) != -EINVAL) {
		printf("FAILED: alloc of a size that is not a multiple of hugepgsz did not return "
		       "-EINVAL\n");
		return 1;
	}
	hostmem_hugepage_free(&hp);
	if (!is_mapped(page)) {
		printf("FAILED: freeing an alloc of a bad size unmapped the caller's page\n");
		return 1;
	}

	reuse(&hp, page);

	// ftruncate() past RLIMIT_FSIZE fails with EFBIG and raises SIGXFSZ
	signal(SIGXFSZ, SIG_IGN);
	getrlimit(RLIMIT_FSIZE, &fsize);
	low.rlim_max = fsize.rlim_max;
	setrlimit(RLIMIT_FSIZE, &low);
	err = hostmem_hugepage_alloc(4096, &hp, &config);
	setrlimit(RLIMIT_FSIZE, &fsize);
	if (!err) {
		printf("FAILED: alloc past RLIMIT_FSIZE succeeded\n");
		hostmem_hugepage_free(&hp);
		rmdir(dir);
		return 1;
	}

	// open() returns the lowest free descriptor, which the failed alloc opened and closed
	other = open("/dev/null", O_RDONLY);
	if (other < 0) {
		printf("FAILED: open(/dev/null); errno(%d)\n", errno);
		return 1;
	}

	hostmem_hugepage_free(&hp);
	rmdir(dir);

	if (!is_open(other)) {
		printf("FAILED: freeing a failed alloc closed the test's fd(%d)\n", other);
		return 1;
	}
	close(other);
	if (!is_mapped(page)) {
		printf("FAILED: freeing a failed alloc unmapped the caller's page\n");
		return 1;
	}
	munmap(page, 4096);

	printf("PASSED: freeing a failed alloc closes no descriptor and unmaps no page\n");
	return 0;
}

static int
test_free_of_an_alloc(void)
{
	struct hostmem_config config = {0};
	struct hostmem_hugepage hp = {0};
	char dir[] = "/tmp/upcie-hugepage-free-XXXXXX";
	void *virt;
	int err, fd;

	if (!mkdtemp(dir)) {
		printf("FAILED: mkdtemp(); errno(%d)\n", errno);
		return 1;
	}
	snprintf(config.hugetlb_path, sizeof(config.hugetlb_path), "%s", dir);
	config.backend = HOSTMEM_BACKEND_HUGETLBFS;
	config.pagesize = 4096;
	config.hugepgsz = 4096;

	err = hostmem_hugepage_alloc(4096, &hp, &config);
	if (err) {
		printf("FAILED: alloc in %s returned err(%d)\n", dir, err);
		rmdir(dir);
		return 1;
	}
	virt = hp.virt;
	fd = hp.fd;
	hostmem_hugepage_free(&hp);
	rmdir(dir);

	if (is_open(fd) || is_mapped(virt)) {
		printf("FAILED: freeing an alloc left fd(%d) %s and the mapping %s\n", fd,
		       is_open(fd) ? "open" : "closed", is_mapped(virt) ? "mapped" : "unmapped");
		return 1;
	}

	printf("PASSED: freeing an alloc closes its file and unmaps its memory\n");
	return 0;
}

static int
test_free_after_a_failed_mmap(void)
{
	struct hostmem_config config = {0};
	struct hostmem_hugepage hp = {0};
	size_t size;
	int err, other, probe;

	config.backend = HOSTMEM_BACKEND_MEMFD;
	config.memfd_flags = MFD_HUGETLB;
	config.pagesize = 4096;
	if (hostmem_config_get_hugepgsz(&config.hugepgsz)) {
		printf("SKIPPED: no hugepage size in /proc/meminfo\n");
		return 0;
	}
	size = (size_t)config.hugepgsz << 19;

	probe = hostmem_internal_memfd_create("probe", config.memfd_flags);
	if (probe < 0) {
		printf("SKIPPED: memfd_create(MFD_HUGETLB); errno(%d)\n", errno);
		return 0;
	}
	err = ftruncate(probe, size);
	close(probe);
	if (err) {
		printf("SKIPPED: ftruncate() of a hugetlb memfd; errno(%d)\n", errno);
		return 0;
	}

	err = hostmem_hugepage_alloc(size, &hp, &config);
	if (!err) {
		printf("SKIPPED: %zu bytes of hugepages were available\n", size);
		hostmem_hugepage_free(&hp);
		return 0;
	}

	other = open("/dev/null", O_RDONLY);
	if (other < 0) {
		printf("FAILED: open(/dev/null); errno(%d)\n", errno);
		return 1;
	}

	hostmem_hugepage_free(&hp);

	if (!is_open(other)) {
		printf("FAILED: freeing a failed mapping closed the test's fd(%d)\n", other);
		return 1;
	}
	close(other);

	printf("PASSED: freeing a failed mapping closes no descriptor\n");
	return 0;
}

static int
test_free_after_a_failed_import_open(void)
{
	struct hostmem_config config = {
		.backend = HOSTMEM_BACKEND_MEMFD, .pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp;
	void *page = map_page();

	if (!page) {
		printf("FAILED: map_page(); errno(%d)\n", errno);
		return 1;
	}
	reuse(&hp, page);
	if (hostmem_hugepage_import(NULL, &hp, &config) != -EINVAL) {
		printf("FAILED: import of a NULL path did not return -EINVAL\n");
		return 1;
	}
	hostmem_hugepage_free(&hp);
	if (!is_mapped(page)) {
		printf("FAILED: freeing an import of a NULL path unmapped the caller's page\n");
		return 1;
	}

	reuse(&hp, page);
	if (!hostmem_hugepage_import("/nonexistent/upcie-hugepage", &hp, &config)) {
		printf("FAILED: import of a missing path succeeded\n");
		return 1;
	}
	hostmem_hugepage_free(&hp);

	if (!is_mapped(page)) {
		printf("FAILED: freeing a failed import unmapped the caller's page\n");
		return 1;
	}
	munmap(page, 4096);

	printf("PASSED: freeing a failed import leaves the caller's page mapped\n");
	return 0;
}

static int
test_free_after_a_failed_import_mmap(void)
{
	struct hostmem_config config = {
		.backend = HOSTMEM_BACKEND_MEMFD, .pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp = {0};
	char path[] = "/tmp/upcie-hugepage-import-XXXXXX";
	int fd, other;

	// An empty file passes the size check, and mmap() of zero bytes fails
	fd = mkstemp(path);
	if (fd < 0) {
		printf("FAILED: mkstemp(); errno(%d)\n", errno);
		return 1;
	}
	close(fd);

	if (!hostmem_hugepage_import(path, &hp, &config)) {
		printf("FAILED: import of an empty file succeeded\n");
		hostmem_hugepage_free(&hp);
		unlink(path);
		return 1;
	}
	unlink(path);

	other = open("/dev/null", O_RDONLY);
	if (other < 0) {
		printf("FAILED: open(/dev/null); errno(%d)\n", errno);
		return 1;
	}

	hostmem_hugepage_free(&hp);

	if (!is_open(other)) {
		printf("FAILED: freeing a failed import closed the test's fd(%d)\n", other);
		return 1;
	}
	close(other);

	printf("PASSED: freeing a failed import mapping closes no descriptor\n");
	return 0;
}

/**
 * Import a file of the given size, check the result against 'expected', free the
 * import, and check that the file still exists
 */
static int
import_and_free(const char *dir, off_t size, int expected)
{
	struct hostmem_config config = {
		.backend = HOSTMEM_BACKEND_HUGETLBFS, .pagesize = 4096, .hugepgsz = 4096};
	struct hostmem_hugepage hp = {0};
	char path[sizeof(hp.path)];
	void *virt;
	int err, fd;

	snprintf(config.hugetlb_path, sizeof(config.hugetlb_path), "%s", dir);
	snprintf(path, sizeof(path), "%s/exported", dir);
	fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if ((fd < 0) || ftruncate(fd, size)) {
		printf("FAILED: creating %s; errno(%d)\n", path, errno);
		return 1;
	}
	close(fd);

	err = hostmem_hugepage_import(path, &hp, &config);
	if ((err != expected) || (!err && !hp.virt)) {
		printf("FAILED: import of %jd bytes returned err(%d), expected(%d)\n",
		       (intmax_t)size, err, expected);
		hostmem_hugepage_free(&hp);
		unlink(path);
		return 1;
	}
	if (!err && !(fcntl(hp.fd, F_GETFD) & FD_CLOEXEC)) {
		printf("FAILED: the file of an import is open without FD_CLOEXEC\n");
		hostmem_hugepage_free(&hp);
		unlink(path);
		return 1;
	}
	virt = hp.virt;
	fd = hp.fd;
	hostmem_hugepage_free(&hp);
	if (!err && (is_open(fd) || is_mapped(virt))) {
		printf("FAILED: freeing the import of %jd bytes left fd(%d) %s and the mapping "
		       "%s\n",
		       (intmax_t)size, fd, is_open(fd) ? "open" : "closed",
		       is_mapped(virt) ? "mapped" : "unmapped");
		unlink(path);
		return 1;
	}

	if (access(path, F_OK)) {
		printf("FAILED: freeing the import of %jd bytes unlinked the file\n",
		       (intmax_t)size);
		return 1;
	}
	unlink(path);

	printf("PASSED: freeing the import of %jd bytes does not unlink the file\n",
	       (intmax_t)size);
	return 0;
}

static int
test_free_of_an_import_leaves_the_file(void)
{
	char dir[] = "/tmp/upcie-hugepage-import-XXXXXX";
	int failed = 0;

	if (!mkdtemp(dir)) {
		printf("FAILED: mkdtemp(); errno(%d)\n", errno);
		return 1;
	}

	failed += import_and_free(dir, 4096, 0);
	failed += import_and_free(dir, 1000, -EINVAL);
	rmdir(dir);

	return failed;
}

static int
test_config_memfd_is_cloexec(void)
{
	struct hostmem_config config = {0};
	int fd;

	if (hostmem_config_init(&config)) {
		printf("SKIPPED: hostmem_config_init() found no supported hugepage size\n");
		return 0;
	}
	fd = hostmem_internal_memfd_create("probe", config.memfd_flags);
	if (fd < 0) {
		printf("SKIPPED: memfd_create(0x%x); errno(%d)\n", config.memfd_flags, errno);
		return 0;
	}
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
		printf("FAILED: a memfd with the memfd_flags of hostmem_config_init() is open "
		       "without FD_CLOEXEC\n");
		close(fd);
		return 1;
	}
	close(fd);

	printf("PASSED: hostmem_config_init() sets MFD_CLOEXEC\n");
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += test_free_after_a_failed_alloc();
	failed += test_free_of_an_alloc();
	failed += test_free_after_a_failed_mmap();
	failed += test_free_after_a_failed_import_open();
	failed += test_free_after_a_failed_import_mmap();
	failed += test_free_of_an_import_leaves_the_file();
	failed += test_free_of_a_zeroed_descriptor();
	failed += test_alloc_with_an_unknown_backend();
	failed += test_zeroed_config();
	failed += test_config_memfd_is_cloexec();

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
