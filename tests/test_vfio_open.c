// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Open the vfio and iommufd handles
 * =================================
 *
 * vfio_group_open() of a group that does not exist needs no device.
 */
#include <upcie/upcie.h>

static int
test_group_open_returns_the_errno(void)
{
	struct vfio_group group = {0};
	int err;

	err = vfio_group_open(INT32_MAX, &group);
	if (err != -ENOENT) {
		printf("FAILED: vfio_group_open() of a missing group returned err(%d), expected "
		       "-ENOENT\n",
		       err);
		return 1;
	}

	printf("PASSED: vfio_group_open() returns the errno of open()\n");
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += test_group_open_returns_the_errno();

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
