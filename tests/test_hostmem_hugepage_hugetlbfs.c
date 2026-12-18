// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Create the hugetlbfs file of an allocation
 * ==========================================
 *
 * A temporary directory stands in for the hugetlbfs mount, with a hugepage size
 * of 4096, so no hugepages are needed. Every process, and every struct
 * hostmem_config, starts counting its allocations at zero, so allocations from
 * two processes or two configs use the same count. A file or a symbolic link
 * that is already at the name must make the allocation fail and must be neither
 * written, truncated nor unlinked. A mapped allocation leaves nothing on the
 * mount, and another process imports it by hugepage->path.
 */
#include <upcie/upcie.h>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

static void
config_init(struct hostmem_config *config, const char *dir)
{
	memset(config, 0, sizeof(*config));
	snprintf(config->hugetlb_path, sizeof(config->hugetlb_path), "%s", dir);
	config->backend = HOSTMEM_BACKEND_HUGETLBFS;
	config->pagesize = 4096;
	config->hugepgsz = 4096;
}

static off_t
size_of(const char *path)
{
	struct stat st;

	return stat(path, &st) ? -1 : st.st_size;
}

static int
entries(const char *dir)
{
	struct dirent *entry;
	DIR *d = opendir(dir);
	int count = 0;

	if (!d) {
		return -1;
	}
	while ((entry = readdir(d))) {
		count += strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
	}
	closedir(d);

	return count;
}

static int
lowest_free_fd(void)
{
	int fd = dup(0);

	if (fd >= 0) {
		close(fd);
	}

	return fd;
}

/**
 * Run 'child' in a child process and return its exit status, or -1
 */
static int
in_child(int (*child)(void *), void *arg)
{
	int status;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		_exit(child(arg));
	}
	if ((pid < 0) || (waitpid(pid, &status, 0) != pid) || !WIFEXITED(status)) {
		return -1;
	}

	return WEXITSTATUS(status);
}

static int
alloc_and_free(void *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};

	config_init(&config, dir);
	if (hostmem_hugepage_alloc(4096, &hp, &config)) {
		return 1;
	}
	hostmem_hugepage_free(&hp);

	return 0;
}

static int
alloc_and_exit(void *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};

	config_init(&config, dir);

	return hostmem_hugepage_alloc(4096, &hp, &config) ? 1 : 0;
}

/**
 * Import the allocation at 'hp->path', check that it holds 0xAB, and write 0xCD
 */
static int
import_and_write(void *arg)
{
	struct hostmem_hugepage *hp = arg;
	struct hostmem_hugepage imported = {0};

	if (hostmem_hugepage_import(hp->path, &imported, hp->config)) {
		return 1;
	}
	if (((uint8_t *)imported.virt)[0] != 0xAB) {
		hostmem_hugepage_free(&imported);
		return 2;
	}
	((uint8_t *)imported.virt)[0] = 0xCD;
	hostmem_hugepage_free(&imported);

	return 0;
}

static int
test_alloc_leaves_nothing_on_the_mount(const char *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};
	char proc[64];

	config_init(&config, dir);
	if (hostmem_hugepage_alloc(4096, &hp, &config)) {
		printf("FAILED: alloc in %s\n", dir);
		return 1;
	}
	snprintf(proc, sizeof(proc), "/proc/%d/fd/%d", getpid(), hp.fd);
	if (entries(dir) || strcmp(hp.path, proc)) {
		printf("FAILED: after alloc, %s holds %d entries and path is '%s'\n", dir,
		       entries(dir), hp.path);
		hostmem_hugepage_free(&hp);
		return 1;
	}
	hostmem_hugepage_free(&hp);

	if (in_child(alloc_and_exit, (void *)dir) || entries(dir)) {
		printf("FAILED: a process that exits without free leaves %d entries\n",
		       entries(dir));
		return 1;
	}

	printf("PASSED: alloc leaves nothing on the mount, also when the process exits without "
	       "free\n");
	return 0;
}

static int
test_import_from_another_process(const char *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};
	int err;

	config_init(&config, dir);
	if (hostmem_hugepage_alloc(4096, &hp, &config)) {
		printf("FAILED: alloc in %s\n", dir);
		return 1;
	}
	memset(hp.virt, 0xAB, hp.size);

	err = in_child(import_and_write, &hp);
	if (err || (((uint8_t *)hp.virt)[0] != 0xCD)) {
		printf("FAILED: import of '%s' in another process; status(%d)\n", hp.path, err);
		hostmem_hugepage_free(&hp);
		return 1;
	}
	hostmem_hugepage_free(&hp);

	printf("PASSED: another process imports an allocation by its path\n");
	return 0;
}

static int
test_two_processes(const char *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};

	config_init(&config, dir);
	if (hostmem_hugepage_alloc(4096, &hp, &config)) {
		printf("FAILED: alloc in %s\n", dir);
		return 1;
	}
	memset(hp.virt, 0xAB, hp.size);

	if (in_child(alloc_and_free, (void *)dir)) {
		printf("FAILED: alloc in a second process\n");
		hostmem_hugepage_free(&hp);
		return 1;
	}
	if (((uint8_t *)hp.virt)[0] != 0xAB) {
		printf("FAILED: a second process zeroed the memory of the first\n");
		hostmem_hugepage_free(&hp);
		return 1;
	}
	hostmem_hugepage_free(&hp);

	printf("PASSED: two processes allocate on one mount without sharing a file\n");
	return 0;
}

static int
test_two_configs(const char *dir)
{
	struct hostmem_config first, second;
	struct hostmem_hugepage a = {0}, b = {0};
	int err;

	config_init(&first, dir);
	config_init(&second, dir);
	err = hostmem_hugepage_alloc(4096, &a, &first);
	if (!err) {
		memset(a.virt, 0xAB, a.size);
		err = hostmem_hugepage_alloc(4096, &b, &second);
	}
	if (err || (((uint8_t *)a.virt)[0] != 0xAB)) {
		printf("FAILED: alloc with a second config in one process; err(%d)\n", err);
		hostmem_hugepage_free(&a);
		hostmem_hugepage_free(&b);
		return 1;
	}
	hostmem_hugepage_free(&a);
	hostmem_hugepage_free(&b);

	printf("PASSED: two configs in one process allocate at the same count\n");
	return 0;
}

/**
 * Put a file of four bytes at 'victim', and at the name of the next allocation
 * either that file or a symbolic link to it
 */
static int
test_existing_name(const char *dir, int link)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};
	char name[512], victim[512];
	int err, fd;

	config_init(&config, dir);
	snprintf(victim, sizeof(victim), "%s/victim", dir);
	snprintf(name, sizeof(name), "%s/upcie-%d-%d", dir, getpid(), config.count);

	fd = open(link ? victim : name, O_CREAT | O_EXCL | O_WRONLY, 0600);
	if ((fd < 0) || (write(fd, "keep", 4) != 4) || (link && symlink(victim, name))) {
		printf("FAILED: creating %s; errno(%d)\n", name, errno);
		return 1;
	}
	close(fd);

	err = hostmem_hugepage_alloc(4096, &hp, &config);
	hostmem_hugepage_free(&hp);

	if ((err != -EEXIST) || (size_of(link ? victim : name) != 4)) {
		printf("FAILED: alloc over an existing %s returned err(%d), size(%jd)\n",
		       link ? "link" : "file", err, (intmax_t)size_of(link ? victim : name));
		return 1;
	}
	unlink(name);
	unlink(victim);

	printf("PASSED: alloc over an existing %s returns -EEXIST and leaves it\n",
	       link ? "link" : "file");
	return 0;
}

static int
test_failed_mmap_leaves_nothing_on_the_mount(const char *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage hp = {0};
	int err;

	config_init(&config, dir);

	// Zero is a multiple of hugepgsz and ftruncate() accepts it, but mmap() of zero bytes
	// fails
	err = hostmem_hugepage_alloc(0, &hp, &config);
	hostmem_hugepage_free(&hp);
	if (!err || entries(dir)) {
		printf("FAILED: alloc of zero bytes returned err(%d) and left %d entries\n", err,
		       entries(dir));
		return 1;
	}

	printf("PASSED: an alloc whose mmap() fails leaves nothing on the mount\n");
	return 0;
}

static int
test_retry_after_a_failed_alloc(const char *dir)
{
	struct hostmem_config config;
	struct hostmem_hugepage failed = {0}, retried = {0};
	struct rlimit fsize, low = {0};
	int err, lowest;

	config_init(&config, dir);
	lowest = lowest_free_fd();

	// ftruncate() past RLIMIT_FSIZE fails with EFBIG and raises SIGXFSZ
	signal(SIGXFSZ, SIG_IGN);
	getrlimit(RLIMIT_FSIZE, &fsize);
	low.rlim_max = fsize.rlim_max;
	setrlimit(RLIMIT_FSIZE, &low);
	err = hostmem_hugepage_alloc(4096, &failed, &config);
	setrlimit(RLIMIT_FSIZE, &fsize);
	if (!err) {
		printf("FAILED: alloc past RLIMIT_FSIZE succeeded\n");
		hostmem_hugepage_free(&failed);
		return 1;
	}
	if (lowest_free_fd() != lowest) {
		printf("FAILED: a failed alloc left fd(%d) open\n", lowest);
		return 1;
	}

	err = hostmem_hugepage_alloc(4096, &retried, &config);
	if (err) {
		printf("FAILED: alloc after a failed alloc; err(%d)\n", err);
		return 1;
	}
	hostmem_hugepage_free(&failed);
	memset(retried.virt, 0xAB, retried.size);
	if (in_child(import_and_write, &retried)) {
		printf("FAILED: freeing a failed alloc broke the import of the retry\n");
		hostmem_hugepage_free(&retried);
		return 1;
	}
	if (!(fcntl(retried.fd, F_GETFD) & FD_CLOEXEC)) {
		printf("FAILED: the file of an alloc is open without FD_CLOEXEC\n");
		hostmem_hugepage_free(&retried);
		return 1;
	}
	hostmem_hugepage_free(&retried);

	printf("PASSED: alloc after a failed alloc creates its file again\n");
	return 0;
}

int
main(void)
{
	char dir[] = "/tmp/upcie-hugetlbfs-XXXXXX";
	int failed = 0;

	if (!mkdtemp(dir)) {
		printf("FAILED: mkdtemp(); errno(%d)\n", errno);
		return EXIT_FAILURE;
	}

	failed += test_alloc_leaves_nothing_on_the_mount(dir);
	failed += test_import_from_another_process(dir);
	failed += test_two_processes(dir);
	failed += test_two_configs(dir);
	failed += test_existing_name(dir, 0);
	failed += test_existing_name(dir, 1);
	failed += test_failed_mmap_leaves_nothing_on_the_mount(dir);
	failed += test_retry_after_a_failed_alloc(dir);

	if (rmdir(dir)) {
		printf("FAILED: %s is not empty after every allocation was freed\n", dir);
		failed += 1;
	}

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
