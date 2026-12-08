// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A memfd created with the flags of hostmem_config_init() takes seals
 *
 * memfd_create() with MFD_HUGETLB reserves no hugepage until the file is sized,
 * so this needs none.
 */
#include <upcie/upcie.h>

int
main(void)
{
	struct hostmem_config config = {0};
	int err, fd;

	err = hostmem_config_init(&config);
	if (err) {
		printf("SKIPPED: hostmem_config_init(), no hugepage size; err(%d)\n", err);
		return 77;
	}

	fd = hostmem_internal_memfd_create("test_hostmem_config", config.memfd_flags);
	if (fd < 0) {
		printf("FAILED: memfd_create(0x%x); errno(%d)\n", config.memfd_flags, errno);
		return 1;
	}
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
		printf("FAILED: F_ADD_SEALS; errno(%d)\n", errno);
		close(fd);
		return 1;
	}
	close(fd);

	printf("PASSED: the hugepage memfd takes seals\n");
	return 0;
}
