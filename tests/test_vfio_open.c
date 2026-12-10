// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Open the vfio and iommufd handles
 * =================================
 *
 * vfio_group_open() of a group that does not exist needs no device.
 * vfio_cdev_open() opens any path. The test checks /dev/iommu, /dev/vfio/vfio
 * and the groups in /dev/vfio where open() succeeds, and skips each elsewhere.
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

static int
cloexec_or_fail(const char *what, int fd)
{
	int flags = fcntl(fd, F_GETFD);

	if ((flags < 0) || !(flags & FD_CLOEXEC)) {
		printf("FAILED: %s opened fd(%d) without FD_CLOEXEC; flags(%d)\n", what, fd,
		       flags);
		return 1;
	}

	printf("PASSED: %s sets FD_CLOEXEC\n", what);
	return 0;
}

static int
test_cdev_open_sets_cloexec(void)
{
	struct vfio_cdev cdev = {0};
	int err, failed;

	err = vfio_cdev_open("/dev/null", &cdev);
	if (err) {
		printf("FAILED: vfio_cdev_open(/dev/null); err(%d)\n", err);
		return 1;
	}
	failed = cloexec_or_fail("vfio_cdev_open()", cdev.fd);
	vfio_cdev_close(&cdev);

	return failed;
}

static int
test_iommufd_open_sets_cloexec(void)
{
	struct iommufd ctx = {0};
	int err, failed;

	err = iommufd_open(&ctx);
	if (err) {
		printf("SKIPPED: iommufd_open(); err(%d)\n", err);
		return 0;
	}
	failed = cloexec_or_fail("iommufd_open()", ctx.fd);
	iommufd_close(&ctx);

	return failed;
}

static int
test_container_open_sets_cloexec(void)
{
	struct vfio_container container = {0};
	int err, failed;

	err = vfio_container_open(&container);
	if (err) {
		printf("SKIPPED: vfio_container_open(); err(%d)\n", err);
		return 0;
	}
	failed = cloexec_or_fail("vfio_container_open()", container.fd);
	vfio_container_close(&container);

	return failed;
}

static int
test_group_open_sets_cloexec(void)
{
	struct dirent *ent;
	DIR *dir;

	dir = opendir("/dev/vfio");
	if (!dir) {
		printf("SKIPPED: opendir(/dev/vfio); errno(%d)\n", errno);
		return 0;
	}

	while ((ent = readdir(dir))) {
		struct vfio_group group = {0};
		char *end;
		long id;
		int failed;

		id = strtol(ent->d_name, &end, 10);
		if ((end == ent->d_name) || *end) {
			continue;
		}
		if (vfio_group_open((int)id, &group)) {
			continue;
		}
		closedir(dir);

		failed = cloexec_or_fail("vfio_group_open()", group.fd);
		vfio_group_close(&group);

		return failed;
	}
	closedir(dir);

	printf("SKIPPED: no group in /dev/vfio could be opened\n");
	return 0;
}

int
main(void)
{
	int failed = 0;

	failed += test_group_open_returns_the_errno();
	failed += test_cdev_open_sets_cloexec();
	failed += test_iommufd_open_sets_cloexec();
	failed += test_container_open_sets_cloexec();
	failed += test_group_open_sets_cloexec();

	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
