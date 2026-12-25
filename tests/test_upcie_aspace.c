// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * This program tests the functions of upcie_aspace.h that need no IOMMU and no
 * device
 *
 * The tests cover the reference counts of the type1 groups that the devices of
 * an address space share, with a memfd as the descriptor of a group, the errors
 * returned before anything is opened, the opens that fail on a memfd in place
 * of /dev/iommu or /dev/vfio/vfio, and the dma-buf maps that fail. Opening
 * an iommufd, a container, a group or a device, and the check of the driver of
 * a function against the kind of the address space, need a function bound to
 * vfio-pci or uio_pci_generic and are not tested here.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>

static int g_fake_open;    ///< Whether an open of /dev/iommu or /dev/vfio/vfio returns a memfd
static int g_fake_fd = -1; ///< The descriptor of the last such open

static int
fake_open(const char *path, int flags, ...)
{
	mode_t mode = 0;
	va_list ap;

	if (g_fake_open && (!strcmp(path, "/dev/iommu") || !strcmp(path, "/dev/vfio/vfio"))) {
		g_fake_fd = memfd_create("fake", MFD_CLOEXEC);
		return g_fake_fd;
	}
	va_start(ap, flags);
	if (flags & O_CREAT) {
		mode = va_arg(ap, mode_t);
	}
	va_end(ap);

	return open(path, flags, mode);
}
#define open fake_open
#include <upcie/upcie.h>

#include <sys/resource.h>

#define ABSENT_BDF "0000:ff:1f.7"

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

/**
 * Return whether aspace is as upcie_aspace_close() leaves it
 */
static int
is_closed(const struct upcie_aspace *aspace)
{
	struct upcie_aspace closed;

	if (upcie_aspace_open(&closed,
			      &(struct upcie_aspace_opts){.kind = UPCIE_ASPACE_KIND_NONE})) {
		return 0;
	}
	upcie_aspace_close(&closed);

	return !memcmp(aspace, &closed, sizeof(closed));
}

static int
test_open_and_close(void)
{
	struct upcie_aspace_opts small = {.kind = UPCIE_ASPACE_KIND_NONE, .nbytes = 4096};
	uint8_t want_auto = UPCIE_ASPACE_KIND_TYPE1;
	struct upcie_aspace aspace;
	int err;

#if defined(UPCIE_HAVE_IOMMUFD) && defined(IOMMU_IOAS_MAP_FILE)
	if (!access("/dev/iommu", R_OK | W_OK)) {
		want_auto = UPCIE_ASPACE_KIND_IOMMUFD;
	}
#endif

	err = upcie_aspace_open(&aspace, &(struct upcie_aspace_opts){.kind = 99});
	if ((err != -EINVAL) || !is_closed(&aspace)) {
		printf("# FAILED: an unknown kind; err(%d)\n", err);
		return -1;
	}
	err = upcie_aspace_open(&aspace,
				&(struct upcie_aspace_opts){.kind = UPCIE_ASPACE_KIND_NONE});
	if (err || (aspace.kind != UPCIE_ASPACE_KIND_NONE)) {
		printf("# FAILED: kind NONE; err(%d)\n", err);
		return -1;
	}
	upcie_aspace_close(&aspace);
	if (aspace.kind || (aspace.iommufd.fd != -1) || (aspace.container.fd != -1) ||
	    (aspace.mem.dmem.fd != -1)) {
		printf("# FAILED: close\n");
		return -1;
	}
	// 4096 is not a multiple of a hugepage size, so allocating the memory of the open fails
	err = upcie_aspace_open(&aspace, &small);
	if ((err >= 0) || !is_closed(&aspace)) {
		printf("# FAILED: an open with 4096 bytes of memory; kind(%u) err(%d)\n", aspace.kind,
		       err);
		if (!err) {
			upcie_aspace_close(&aspace);
		}
		return -1;
	}
	if (upcie_aspace_kind_auto() != want_auto) {
		printf("# FAILED: kind_auto\n");
		return -1;
	}

	return 0;
}

/**
 * upcie_aspace_device_open() returns -ENODEV for an absent function in an open
 * address space of each kind, and -EINVAL in an address space that is not open
 */
static int
test_an_absent_function_opens_in_no_kind(void)
{
	struct upcie_aspace aspace;
	struct upcie_device dev;
	const struct {
		uint8_t kind;
		int want;
	} cases[] = {
		{0, -EINVAL},
		{UPCIE_ASPACE_KIND_NONE, -ENODEV},
		{UPCIE_ASPACE_KIND_IOMMUFD, -ENODEV},
		{UPCIE_ASPACE_KIND_TYPE1, -ENODEV},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err;

		// Set the kind directly, since opening an IOMMU kind needs vfio or iommufd
		memset(&aspace, 0, sizeof(aspace));
		aspace.iommufd.fd = -1;
		aspace.container.fd = -1;
		aspace.kind = cases[i].kind;

		memset(&dev, 0xA5, sizeof(dev));
		err = upcie_aspace_device_open(&aspace, &dev, ABSENT_BDF);
		if ((err != cases[i].want) || dev.backend || aspace.groups[0].refs) {
			printf("# FAILED: kind(%u); err(%d) want(%d)\n", cases[i].kind, err,
			       cases[i].want);
			return -1;
		}
	}

	return 0;
}

/**
 * Devices of one IOMMU group share its type1 group, which
 * upcie_aspace_group_put() closes with the last of the devices; with the last
 * group, upcie_aspace_group_put() unmaps the memory of the open and clears
 * iommu_set
 */
static int
test_type1_groups_are_shared(void)
{
	struct upcie_aspace aspace;
	struct upcie_device dev;
	struct vfio_group *group = NULL;
	int fd7 = memfd_create("group7", MFD_CLOEXEC);
	int fd9 = memfd_create("group9", MFD_CLOEXEC);
	int container = memfd_create("container", MFD_CLOEXEC);

	memset(&aspace, 0, sizeof(aspace));
	aspace.kind = UPCIE_ASPACE_KIND_TYPE1;
	aspace.iommu_set = 1;
	// Set mem as mapped at the first group; VFIO_IOMMU_UNMAP_DMA on the memfd fails, where a
	// container would unmap
	aspace.container.fd = container;
	aspace.mem.dmem.vfio_container = &aspace.container;
	aspace.mem.dmem.size = 2 << 20;
	aspace.mem_mapped = 1;
	aspace.groups[0] = (struct upcie_aspace_group){.group.fd = fd7, .id = 7, .refs = 1};
	aspace.groups[2] = (struct upcie_aspace_group){.group.fd = fd9, .id = 9, .refs = 1};

	// upcie_aspace_group_get() for a second device of group 7 returns the open group
	if (upcie_aspace_group_get(&aspace, 7, &group) || (group != &aspace.groups[0].group) ||
	    (aspace.groups[0].refs != 2)) {
		printf("# FAILED: a second device of group 7\n");
		return -1;
	}

	// upcie_aspace_device_close() calls upcie_aspace_group_put() for the group of the device
	upcie_device_init(&dev);
	dev.backend = UPCIE_BACKEND_VFIO_TYPE1;
	dev.iommu_group = 7;
	upcie_aspace_device_close(&aspace, &dev);
	if ((aspace.groups[0].refs != 1) || !is_open(fd7)) {
		printf("# FAILED: close of one of two devices of group 7\n");
		return -1;
	}
	upcie_aspace_group_put(&aspace, 7);
	if (aspace.groups[0].refs || is_open(fd7) || !aspace.iommu_set || !aspace.mem_mapped ||
	    !aspace.mem.dmem.size) {
		printf("# FAILED: close of the last device of group 7\n");
		return -1;
	}
	upcie_aspace_group_put(&aspace, 9);
	if (is_open(fd9) || aspace.iommu_set || aspace.mem_mapped || aspace.mem.dmem.size) {
		printf("# FAILED: close of the last group\n");
		return -1;
	}

	// With every entry in use, upcie_aspace_group_get() returns -ENOSPC for another group
	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		aspace.groups[i] =
			(struct upcie_aspace_group){.group.fd = -1, .id = 100 + i, .refs = 1};
	}
	group = NULL;
	if ((upcie_aspace_group_get(&aspace, 7, &group) != -ENOSPC) || group) {
		printf("# FAILED: a group without a free entry\n");
		return -1;
	}
	memset(aspace.groups, 0, sizeof(aspace.groups));
	close(container);

	return 0;
}

static int
test_memory_needs_a_device_in_type1(void)
{
	struct upcie_aspace aspace;
	struct upcie_aspace_mem mem;
	int err;

	memset(&aspace, 0, sizeof(aspace));
	aspace.kind = UPCIE_ASPACE_KIND_TYPE1;
	err = upcie_aspace_mem_alloc(&aspace, &mem, 2 << 20);
	if ((err != -ENODEV) || mem.hp_alive) {
		printf("# FAILED: type1 memory before a device; err(%d)\n", err);
		return -1;
	}
	aspace.kind = 0;
	err = upcie_aspace_mem_alloc(&aspace, &mem, 2 << 20);
	if (err != -EINVAL) {
		printf("# FAILED: memory of a closed address space; err(%d)\n", err);
		return -1;
	}
	aspace.kind = 99;
	err = upcie_aspace_mem_alloc(&aspace, &mem, 2 << 20);
	if (err != -EINVAL) {
		printf("# FAILED: memory of an unknown kind; err(%d)\n", err);
		return -1;
	}

	return 0;
}

#define SKIP 77

/**
 * Return whether hostmem_config_init() fails, as it does when /proc/meminfo
 * lists no hugepage size; the memory of an address space uses the page sizes
 * of hostmem_config_init()
 */
static int
no_hugepage_size(void)
{
	struct hostmem_config config = {0};

	return hostmem_config_init(&config) != 0;
}

/**
 * upcie_aspace_open() checks iova_where and iova_base before it opens anything;
 * iova_where applies to the memory of the open only, and only a map at the
 * address that fails with -EINVAL or -EEXIST is retried at iova_base.
 * upcie_aspace_open() stores va_bits for the registries of an address space
 * without an IOMMU.
 */
static int
test_the_iova_base_is_checked_and_scoped(void)
{
	if (no_hugepage_size()) {
		return SKIP;
	}

	struct upcie_aspace aspace;
	struct upcie_aspace_mem other;
	struct upcie_aspace_opts unknown = {.kind = UPCIE_ASPACE_KIND_NONE};
	const struct {
		uint8_t where;
		uint64_t base;
	} bad[] = {
		{UPCIE_ASPACE_IOVA_BASE + 1, 1ULL << 32},
		{UPCIE_ASPACE_IOVA_BASE, 0},
		{UPCIE_ASPACE_IOVA_VA_OR_BASE, (1ULL << 32) + 4096},
	};
	int err;

	memset(&other, 0, sizeof(other));
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
		struct upcie_aspace_opts opts = {.kind = UPCIE_ASPACE_KIND_TYPE1,
						 .iova_where = bad[i].where,
						 .iova_base = bad[i].base};

		err = upcie_aspace_open(&aspace, &opts);
		if ((err != -EINVAL) || !is_closed(&aspace)) {
			printf("# FAILED: where(%u) base(0x%" PRIx64 "); err(%d)\n", bad[i].where,
			       bad[i].base, err);
			return -1;
		}
	}

	unknown.iova_where = UPCIE_ASPACE_IOVA_BASE + 1;
	err = upcie_aspace_open(&aspace, &unknown);
	if ((err != -EINVAL) || aspace.kind) {
		printf("# FAILED: no IOMMU and an unknown where; err(%d)\n", err);
		return -1;
	}

	err = upcie_aspace_open(&aspace,
				&(struct upcie_aspace_opts){.kind = UPCIE_ASPACE_KIND_NONE,
							    .iova_where = UPCIE_ASPACE_IOVA_BASE,
							    .va_bits = 39});
	if (err || (aspace.iova_where != UPCIE_ASPACE_IOVA_VA) || (aspace.va_bits != 39)) {
		printf("# FAILED: without an IOMMU, iova_where is not VA or va_bits is not 39; "
		       "err(%d)\n",
		       err);
		return -1;
	}
	upcie_aspace_close(&aspace);

	aspace.iova_where = UPCIE_ASPACE_IOVA_BASE;
	if ((upcie_aspace_iova_where(&aspace, &aspace.mem) != UPCIE_ASPACE_IOVA_BASE) ||
	    (upcie_aspace_iova_where(&aspace, &other) != UPCIE_ASPACE_IOVA_VA)) {
		printf("# FAILED: the base applies to the memory of the open only\n");
		return -1;
	}
	if (!upcie_aspace_iova_fallback(UPCIE_ASPACE_IOVA_BASE, 0) ||
	    !upcie_aspace_iova_fallback(UPCIE_ASPACE_IOVA_VA_OR_BASE, -EINVAL) ||
	    !upcie_aspace_iova_fallback(UPCIE_ASPACE_IOVA_VA_OR_BASE, -EEXIST) ||
	    upcie_aspace_iova_fallback(UPCIE_ASPACE_IOVA_VA_OR_BASE, -ENOMEM) ||
	    upcie_aspace_iova_fallback(UPCIE_ASPACE_IOVA_VA, -EINVAL)) {
		printf("# FAILED: upcie_aspace_iova_fallback()\n");
		return -1;
	}

	aspace.iova_where = UPCIE_ASPACE_IOVA_VA_OR_BASE;
	aspace.mem.dmem.size = 4096;
	aspace.mem.dmem.base_va = (void *)(uintptr_t)(1ULL << 30);
	aspace.mem.dmem.base_iova = 1ULL << 30;
	if (!upcie_aspace_mem_at_va(&aspace)) {
		printf("# FAILED: memory at an IOVA equal to its address is not at its address\n");
		return -1;
	}
	aspace.mem.dmem.base_iova = 1ULL << 32;
	if (upcie_aspace_mem_at_va(&aspace)) {
		printf("# FAILED: memory mapped at the base by the fallback is at its address\n");
		return -1;
	}
	aspace.iova_where = UPCIE_ASPACE_IOVA_BASE;
	aspace.mem.dmem.base_iova = 1ULL << 30;
	if (upcie_aspace_mem_at_va(&aspace)) {
		printf("# FAILED: memory mapped at the base is at its address\n");
		return -1;
	}

	return 0;
}

static int
is_mapped(void *va)
{
	unsigned char vec;

	return !mincore(va, 4096, &vec) || (errno != ENOMEM);
}

static void
type1_with_a_device(struct upcie_aspace *aspace, int container)
{
	memset(aspace, 0, sizeof(*aspace));
	aspace->kind = UPCIE_ASPACE_KIND_TYPE1;
	aspace->iommufd.fd = -1;
	aspace->container.fd = container;
	aspace->iommu_set = 1;
}

/**
 * Return the number of bytes of the mappings of the process that allow no
 * access, such as the reservations of upcie_aspace_dmabuf_map()
 */
static size_t
prot_none_nbytes(void)
{
	FILE *fp = fopen("/proc/self/maps", "re");
	size_t total = 0;
	char line[512];

	if (!fp) {
		return SIZE_MAX;
	}
	while (fgets(line, sizeof(line), fp)) {
		unsigned long lo, hi;
		char perms[5];

		if ((sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) == 3) &&
		    !strcmp(perms, "---p")) {
			total += hi - lo;
		}
	}
	fclose(fp);

	return total;
}

/**
 * When upcie_aspace_dmabuf_map() fails, dmabuf_fd stays open and no range of
 * addresses stays reserved. The tests use a memfd and a pipe as dma-bufs, and a
 * memfd as the iommufd and as the container.
 */
static int
test_a_failed_dmabuf_map_leaves_dmabuf_fd_open(void)
{
	struct upcie_aspace aspace;
	struct upcie_aspace_mem mem;
	int container = memfd_create("container", MFD_CLOEXEC);
	int buf = memfd_create("dmabuf", MFD_CLOEXEC);
	size_t reserved;
	int pipefd[2];
	struct {
		const char *name;
		uint8_t kind;
		int iommu_set;
		int fd;
		int want;
	} cases[] = {
		{"a closed address space", 0, 0, buf, -EINVAL},
		{"no fd", UPCIE_ASPACE_KIND_NONE, 0, -1, -EINVAL},
		{"type1 before a device", UPCIE_ASPACE_KIND_TYPE1, 0, buf, -ENODEV},
		{"type1 and a dma-buf without mmap", UPCIE_ASPACE_KIND_TYPE1, 1, -1, -EOPNOTSUPP},
		{"type1 and a memfd as the container", UPCIE_ASPACE_KIND_TYPE1, 1, buf, -ENOTTY},
		{"none and no dmabuf_import", UPCIE_ASPACE_KIND_NONE, 0, buf, 0},
		{"a memfd as the iommufd", UPCIE_ASPACE_KIND_IOMMUFD, 0, buf, 0},
		{"an unknown kind", 99, 0, buf, -EINVAL},
	};

	if (no_hugepage_size()) {
		close(container);
		close(buf);
		return SKIP;
	}
	if ((container < 0) || (buf < 0) || ftruncate(buf, 2 << 20) || pipe2(pipefd, O_CLOEXEC)) {
		return -1;
	}
	cases[3].fd = pipefd[0];
	reserved = prot_none_nbytes();

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err;

		type1_with_a_device(&aspace, container);
		aspace.kind = cases[i].kind;
		aspace.iommu_set = cases[i].iommu_set;
		aspace.iommufd.fd = container;

		err = upcie_aspace_dmabuf_map(&aspace, &mem, cases[i].fd, 2 << 20);
		// For want 0, any errno passes; the errno depends on the kernel and dmabuf_import
		if (!cases[i].want && (err < 0)) {
			cases[i].want = err;
		}
		if ((err != cases[i].want) || mem.va || mem.dmabuf_alive || mem.import.pages ||
		    (mem.dmem.fd != -1) || !is_open(cases[i].fd < 0 ? buf : cases[i].fd)) {
			printf("# FAILED: %s; err(%d) want(%d)\n", cases[i].name, err,
			       cases[i].want);
			return -1;
		}
	}
	if ((reserved == SIZE_MAX) || (prot_none_nbytes() != reserved)) {
		printf("# FAILED: %zu bytes are reserved after the failed maps, %zu before\n",
		       prot_none_nbytes(), reserved);
		return -1;
	}
	close(pipefd[0]);
	close(pipefd[1]);
	close(buf);
	close(container);

	return 0;
}

/**
 * upcie_aspace_mem_free() closes dmabuf_fd when dmabuf_alive is set, and unmaps
 * the reserved range
 */
static int
test_a_dmabuf_is_freed_with_its_memory(void)
{
	struct upcie_aspace_mem mem;
	int buf = memfd_create("dmabuf", MFD_CLOEXEC);
	void *va = mmap(NULL, 2 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if ((buf < 0) || (va == MAP_FAILED)) {
		return -1;
	}

	// With dmabuf_alive clear, upcie_aspace_mem_free() does not close dmabuf_fd
	memset(&mem, 0, sizeof(mem));
	mem.dmem.fd = -1;
	mem.dmabuf_fd = buf;
	upcie_aspace_mem_free(&mem);
	if (!is_open(buf)) {
		printf("# FAILED: closed dmabuf_fd with dmabuf_alive clear\n");
		return -1;
	}

	mem.dmabuf_alive = 1;
	mem.va = va;
	mem.va_nbytes = 2 << 20;
	upcie_aspace_mem_free(&mem);
	if (is_open(buf) || is_mapped(va) || mem.va || mem.dmabuf_alive) {
		printf("# FAILED: free of a dma-buf's memory\n");
		return -1;
	}

	return 0;
}

/**
 * upcie_aspace_close() closes the type1 groups that are still open
 */
static int
test_close_closes_the_open_groups(void)
{
	struct upcie_aspace aspace;
	int fd = memfd_create("group7", MFD_CLOEXEC);

	memset(&aspace, 0, sizeof(aspace));
	aspace.kind = UPCIE_ASPACE_KIND_TYPE1;
	aspace.container.fd = memfd_create("container", MFD_CLOEXEC);
	aspace.groups[1] = (struct upcie_aspace_group){.group.fd = fd, .id = 7, .refs = 1};
	upcie_aspace_close(&aspace);
	if (is_open(fd)) {
		printf("# FAILED: the group is open after the close\n");
		close(fd);
		return -1;
	}

	return 0;
}

/**
 * After memfd_create() fails in dmamem_from_memfd_at_va(), mem.dmem has no
 * iommufd, a size of 0 and fd -1, so upcie_aspace_mem_free() unmaps nothing
 * from the IOAS
 */
static int
test_memory_that_failed_to_allocate_frees_nothing(void)
{
	struct iommufd fake = {.fd = open("/dev/null", O_RDWR | O_CLOEXEC), .ioas_id = 1};
	struct upcie_aspace_mem mem;
	struct rlimit old, rl;
	int err, ret = -1;

	if ((fake.fd < 0) || getrlimit(RLIMIT_NOFILE, &old)) {
		printf("# FAILED: setup\n");
		goto out;
	}
	// memfd_create() then fails with EMFILE
	rl = (struct rlimit){.rlim_cur = (rlim_t)fake.fd + 1, .rlim_max = old.rlim_max};
	memset(&mem, 0, sizeof(mem));
	if (setrlimit(RLIMIT_NOFILE, &rl)) {
		printf("# FAILED: setrlimit()\n");
		goto out;
	}
	err = dmamem_from_memfd_at_va(&mem.dmem, &fake, 2 << 20, 2 << 20);
	setrlimit(RLIMIT_NOFILE, &old);
	if ((err != -EMFILE) || mem.dmem.iommufd || mem.dmem.size || mem.dmem.owned ||
	    (mem.dmem.fd != -1)) {
		printf("# FAILED: err(%d) iommufd(%p) size(%zu) owned(%d) fd(%d)\n", err,
		       (void *)mem.dmem.iommufd, mem.dmem.size, mem.dmem.owned, mem.dmem.fd);
		goto out;
	}
	upcie_aspace_mem_free(&mem);
	ret = 0;
out:
	if (fake.fd >= 0) {
		close(fake.fd);
	}
	return ret;
}

/**
 * An upcie_aspace_open() that fails closes the descriptor it opened and leaves the struct as
 * upcie_aspace_close() does, also when opts sets iova_where; a memfd in place of /dev/iommu and
 * /dev/vfio/vfio makes the first ioctl() of the open fail
 */
static int
test_a_failed_open_leaves_a_closed_struct(void)
{
	const uint8_t kinds[] = {UPCIE_ASPACE_KIND_IOMMUFD, UPCIE_ASPACE_KIND_TYPE1, 99};

	if (no_hugepage_size()) {
		return SKIP;
	}
	for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
		struct upcie_aspace_opts opts = {.kind = kinds[i],
						 .iova_where = UPCIE_ASPACE_IOVA_BASE,
						 .iova_base = 1ULL << 34};
		struct upcie_aspace aspace;
		int err;

		memset(&aspace, 0xA5, sizeof(aspace));
		g_fake_fd = -1;
		g_fake_open = 1;
		err = upcie_aspace_open(&aspace, &opts);
		g_fake_open = 0;
		if ((err >= 0) || !is_closed(&aspace) || ((g_fake_fd >= 0) && is_open(g_fake_fd))) {
			printf("# FAILED: kind(%u) err(%d) iova_where(%u) iommufd.fd(%d) "
			       "container.fd(%d) fake_fd(%d)\n",
			       kinds[i], err, aspace.iova_where, aspace.iommufd.fd,
			       aspace.container.fd, g_fake_fd);
			return -1;
		}
		if ((kinds[i] == UPCIE_ASPACE_KIND_TYPE1) && (g_fake_fd < 0)) {
			printf("# FAILED: the open of /dev/vfio/vfio was not faked\n");
			return -1;
		}
	}

	return 0;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"open_and_close", test_open_and_close},
		{"an_absent_function_opens_in_no_kind", test_an_absent_function_opens_in_no_kind},
		{"type1_groups_are_shared", test_type1_groups_are_shared},
		{"memory_needs_a_device_in_type1", test_memory_needs_a_device_in_type1},
		{"the_iova_base_is_checked_and_scoped", test_the_iova_base_is_checked_and_scoped},
		{"a_failed_dmabuf_map_leaves_dmabuf_fd_open",
		 test_a_failed_dmabuf_map_leaves_dmabuf_fd_open},
		{"a_dmabuf_is_freed_with_its_memory", test_a_dmabuf_is_freed_with_its_memory},
		{"close_closes_the_open_groups", test_close_closes_the_open_groups},
		{"memory_that_failed_to_allocate_frees_nothing",
		 test_memory_that_failed_to_allocate_frees_nothing},
		{"a_failed_open_leaves_a_closed_struct", test_a_failed_open_leaves_a_closed_struct},
	};
	int failed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(tests[0]));
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
		int err = tests[i].fn();

		if (err == SKIP) {
			printf("ok - %s # SKIP no hugepage size in /proc/meminfo\n",
			       tests[i].name);
			continue;
		}
		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		failed += err ? 1 : 0;
	}

	return failed ? 1 : 0;
}
