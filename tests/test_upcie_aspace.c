// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The parts of upcie_aspace.h that need no IOMMU and no device
 *
 * The counting of the type1 groups that its devices share, with a memfd
 * standing in for a group, and the errors before anything is opened. Opening
 * an iommufd, a container, a group or a device, and which drivers fit which
 * kind, needs a function bound to vfio-pci or uio_pci_generic and is not
 * tested here.
 */
#include <upcie/upcie.h>

#define ABSENT_BDF "0000:ff:1f.7"

static int
is_open(int fd)
{
	return fcntl(fd, F_GETFD) != -1;
}

static int
test_open_and_close(void)
{
	struct upcie_aspace aspace;
	int err;

	err = upcie_aspace_open(&aspace, 99, 0);
	if ((err != -EINVAL) || aspace.kind) {
		printf("# FAILED: an unknown kind; err(%d)\n", err);
		return -1;
	}
	err = upcie_aspace_open(&aspace, UPCIE_IPC_ASPACE_KIND_NONE, 0);
	if (err || (aspace.kind != UPCIE_IPC_ASPACE_KIND_NONE)) {
		printf("# FAILED: kind NONE; err(%d)\n", err);
		return -1;
	}
	upcie_aspace_close(&aspace);
	if (aspace.kind || (aspace.iommufd.fd != -1) || (aspace.container.fd != -1)) {
		printf("# FAILED: close\n");
		return -1;
	}
	if (upcie_aspace_kind_auto() != (access("/dev/iommu", R_OK | W_OK)
						 ? UPCIE_IPC_ASPACE_KIND_TYPE1
						 : UPCIE_IPC_ASPACE_KIND_IOMMUFD)) {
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
		{UPCIE_IPC_ASPACE_KIND_NONE, -ENODEV},
		{UPCIE_IPC_ASPACE_KIND_IOMMUFD, -ENODEV},
		{UPCIE_IPC_ASPACE_KIND_TYPE1, -ENODEV},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err;

		// Set by hand: an IOMMU kind needs the kernel's vfio to open
		memset(&aspace, 0, sizeof(aspace));
		aspace.iommufd.fd = -1;
		aspace.container.fd = -1;
		aspace.kind = cases[i].kind;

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
	aspace.kind = UPCIE_IPC_ASPACE_KIND_TYPE1;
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
	dev.backend = UPCIE_IPC_BACKEND_VFIO_TYPE1;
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
	aspace.kind = UPCIE_IPC_ASPACE_KIND_TYPE1;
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
	};
	int failed = 0;

	printf("1..%zu\n", sizeof(tests) / sizeof(tests[0]));
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
		int err = tests[i].fn();

		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		failed += err ? 1 : 0;
	}

	return failed ? 1 : 0;
}
