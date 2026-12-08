// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The errors of dmamem_from_vaddr() and dmamem_adopt_iova()
 * =========================================================
 *
 * Both constructors return -EINVAL for a NULL dmem, a NULL iommufd, an iommufd
 * that is not open and a size of 0, and dmamem_from_vaddr() also for a NULL
 * vaddr, and leave dmem unchanged. When the mapping into the IOAS fails,
 * dmamem_from_vaddr() returns the error and leaves dmem zeroed with fd -1. The
 * test uses /dev/null as the iommufd, so the mapping ioctl fails with ENOTTY.
 *
 * The test needs no device and no /dev/iommu.
 */
#include <upcie/upcie.h>

#define FILL 0xA5

static int
is_filled(const struct dmamem *dmem)
{
	struct dmamem want;

	memset(&want, FILL, sizeof(want));

	return !memcmp(dmem, &want, sizeof(want));
}

static int
invalid_arguments(struct iommufd *open_iommufd)
{
	struct iommufd closed = {.fd = -1};
	char mem[64];
	struct dmamem dmem;
	const struct {
		const char *name;
		struct dmamem *dmem;
		struct iommufd *iommufd;
		void *vaddr;
		size_t size;
	} cases[] = {
		{"a NULL dmem", NULL, open_iommufd, mem, sizeof(mem)},
		{"a NULL iommufd", &dmem, NULL, mem, sizeof(mem)},
		{"an iommufd that is not open", &dmem, &closed, mem, sizeof(mem)},
		{"a size of 0", &dmem, open_iommufd, mem, 0},
		{"a NULL vaddr", &dmem, open_iommufd, NULL, sizeof(mem)},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err;

		memset(&dmem, FILL, sizeof(dmem));
		err = dmamem_from_vaddr(cases[i].dmem, cases[i].iommufd, cases[i].vaddr,
					cases[i].size, IOMMU_IOAS_MAP_READABLE, 0);
		if ((err != -EINVAL) || !is_filled(&dmem)) {
			fprintf(stderr, "FAIL: dmamem_from_vaddr() with %s; err(%d)\n",
				cases[i].name, err);
			return 1;
		}
		if (!cases[i].vaddr) {
			continue;
		}
		err = dmamem_adopt_iova(cases[i].dmem, cases[i].iommufd, 1ULL << 32,
					cases[i].size);
		if ((err != -EINVAL) || !is_filled(&dmem)) {
			fprintf(stderr, "FAIL: dmamem_adopt_iova() with %s; err(%d)\n",
				cases[i].name, err);
			return 1;
		}
	}

	return 0;
}

static int
failed_mapping(struct iommufd *iommufd)
{
	struct dmamem dmem, want;
	char mem[64];
	int err;

	memset(&want, 0, sizeof(want));
	want.fd = -1;
	memset(&dmem, FILL, sizeof(dmem));
	err = dmamem_from_vaddr(&dmem, iommufd, mem, sizeof(mem), IOMMU_IOAS_MAP_READABLE, 0);
	if ((err >= 0) || (err == -EINVAL) || memcmp(&dmem, &want, sizeof(want))) {
		fprintf(stderr, "FAIL: dmamem_from_vaddr() with a failed mapping; err(%d) fd(%d)\n",
			err, dmem.fd);
		return 1;
	}

	return 0;
}

int
main(void)
{
	struct iommufd iommufd = {.fd = open("/dev/null", O_RDWR | O_CLOEXEC), .ioas_id = 1};
	int failed;

	if (iommufd.fd < 0) {
		fprintf(stderr, "FAIL: open(/dev/null): %s\n", strerror(errno));
		return 1;
	}
	failed = invalid_arguments(&iommufd) || failed_mapping(&iommufd);
	close(iommufd.fd);
	if (!failed) {
		printf("OK\n");
	}

	return failed;
}
