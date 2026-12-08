// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The parts of upcie_aspace.h that need no IOMMU and no device
 *
 * The counting of the type1 groups that its devices share, with a memfd
 * standing in for a group, the errors before anything is opened, and the
 * dma-buf maps that fail. Opening
 * an iommufd, a container, a group or a device, and which drivers fit which
 * kind, needs a function bound to vfio-pci or uio_pci_generic and is not
 * tested here.
 */
#include <upcie/upcie.h>

#include <sys/resource.h>

#define ABSENT_BDF "0000:ff:1f.7"

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

static int
test_open_and_close(void)
{
	uint8_t want_auto = UPCIE_ASPACE_KIND_TYPE1;
	struct upcie_aspace aspace;
	int err;

#if defined(UPCIE_HAVE_IOMMUFD) && defined(IOMMU_IOAS_MAP_FILE)
	if (!access("/dev/iommu", R_OK | W_OK)) {
		want_auto = UPCIE_ASPACE_KIND_IOMMUFD;
	}
#endif

	err = upcie_aspace_open(&aspace, &(struct upcie_aspace_opts){.kind = 99});
	if ((err != -EINVAL) || aspace.kind) {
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
	if (aspace.kind || (aspace.iommufd.fd != -1) || (aspace.container.fd != -1)) {
		printf("# FAILED: close\n");
		return -1;
	}
	if (upcie_aspace_kind_auto() != want_auto) {
		printf("# FAILED: kind_auto\n");
		return -1;
	}

	return 0;
}

/**
 * An open address space of any kind finds an absent function bound to no
 * driver; a closed one opens nothing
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

		// Set by hand: an IOMMU kind needs the kernel's vfio to open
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
 * Devices of one IOMMU group share its type1 group, which closes with the last
 * of them, and the container's IOMMU goes with its last group, the memory of
 * the open unmapped before it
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
	// As mapped at the first group; the unmap fails on a memfd, as the kernel's would not
	aspace.container.fd = container;
	aspace.mem.dmem.vfio_container = &aspace.container;
	aspace.mem.dmem.size = 2 << 20;
	aspace.mem_mapped = 1;
	aspace.groups[0] = (struct upcie_aspace_group){.group.fd = fd7, .id = 7, .refs = 1};
	aspace.groups[2] = (struct upcie_aspace_group){.group.fd = fd9, .id = 9, .refs = 1};

	// A second device of group 7 takes the open group
	if (upcie_aspace_group_get(&aspace, 7, &group) || (group != &aspace.groups[0].group) ||
	    (aspace.groups[0].refs != 2)) {
		printf("# FAILED: a second device of group 7\n");
		return -1;
	}

	// The device's close puts its group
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

	// With every entry in use, a group none of them has is refused
	for (int i = 0; i < UPCIE_ASPACE_GROUPS_MAX; ++i) {
		aspace.groups[i] =
			(struct upcie_aspace_group){.group.fd = -1, .id = 100 + i, .refs = 1};
	}
	group = NULL;
	if ((upcie_aspace_group_get(&aspace, 7, &group) != -ENOSPC) || group) {
		printf("# FAILED: a group past the last free entry\n");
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
 * Memory of an address space takes its page sizes from hostmem_config_init(),
 * which fails where /proc/meminfo gives no hugepage size
 */
static int
no_hugepage_size(void)
{
	struct hostmem_config config = {0};

	return hostmem_config_init(&config) != 0;
}

/**
 * upcie_aspace_open() checks where and the base before it opens anything; only the
 * memory of the open is placed, and only an IOMMU's rejection of the address
 * moves it to the base. va_bits is kept for the registries of an address space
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
		if ((err != -EINVAL) || aspace.kind || (aspace.container.fd != -1)) {
			printf("# FAILED: where(%u) base(0x%" PRIx64 "); err(%d)\n", bad[i].where,
			       bad[i].base, err);
			return -1;
		}
	}

	err = upcie_aspace_open(&aspace,
				&(struct upcie_aspace_opts){.kind = UPCIE_ASPACE_KIND_NONE,
							    .iova_where = UPCIE_ASPACE_IOVA_BASE,
							    .va_bits = 39});
	if (err || (aspace.iova_where != UPCIE_ASPACE_IOVA_VA) || (aspace.va_bits != 39)) {
		printf("# FAILED: no IOMMU ignores the base and keeps va_bits; err(%d)\n", err);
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
		printf("# FAILED: when the map moves to the base\n");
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
		printf("# FAILED: memory moved to the base is at its address\n");
		return -1;
	}
	aspace.iova_where = UPCIE_ASPACE_IOVA_BASE;
	aspace.mem.dmem.base_iova = 1ULL << 30;
	if (upcie_aspace_mem_at_va(&aspace)) {
		printf("# FAILED: memory placed at the base is at its address\n");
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
 * The bytes of the process's mappings that allow no access, as the reservations of
 * upcie_aspace_dmabuf_map() do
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
 * A dma-buf that does not map leaves its fd with the caller and nothing
 * reserved; a memfd and a pipe stand in for dma-bufs, and a memfd for the
 * iommufd and the container
 */
static int
test_a_dmabuf_that_does_not_map_stays_with_the_caller(void)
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
		{"type1 and a container that is not", UPCIE_ASPACE_KIND_TYPE1, 1, buf, -ENOTTY},
		{"none and no dmabuf_import", UPCIE_ASPACE_KIND_NONE, 0, buf, 0},
		{"an iommufd that is not", UPCIE_ASPACE_KIND_IOMMUFD, 0, buf, 0},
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
		// Unknown outside a kernel and module that refuse it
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
		printf("# FAILED: the failed maps left %zu bytes reserved, from %zu\n",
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
 * The memory of a dma-buf goes with it: the fd held, and the reserved range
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

	// A fd not held is not closed
	memset(&mem, 0, sizeof(mem));
	mem.dmem.fd = -1;
	mem.dmabuf_fd = buf;
	upcie_aspace_mem_free(&mem);
	if (!is_open(buf)) {
		printf("# FAILED: closed a dma-buf not held\n");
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
 * Closing an address space closes the type1 groups its devices left open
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
 * A memfd that cannot be created leaves the memory as zeroed, so freeing it
 * unmaps nothing from the IOAS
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
		{"a_dmabuf_that_does_not_map_stays_with_the_caller",
		 test_a_dmabuf_that_does_not_map_stays_with_the_caller},
		{"a_dmabuf_is_freed_with_its_memory", test_a_dmabuf_is_freed_with_its_memory},
		{"close_closes_the_open_groups", test_close_closes_the_open_groups},
		{"memory_that_failed_to_allocate_frees_nothing",
		 test_memory_that_failed_to_allocate_frees_nothing},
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
