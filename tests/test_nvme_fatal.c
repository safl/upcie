// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller paths on registers in host memory
 * =================================================
 *
 * The reset: -ENOTSUP for a CAP.MPSMIN above 0, after the wait for CSTS.RDY=0 and with CC.EN left
 * at 0.
 *
 * No device is needed, and no thread plays the controller: the registers do not change during a
 * case.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#define CAP_TO 1      ///< CAP.TO in units of 500 ms
#define CAP_MPSMIN 48 ///< Bit offset of CAP.MPSMIN

static uint8_t *
bar0_map(uint64_t cap, uint32_t csts)
{
	uint8_t *bar0 =
		mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	assert(bar0 != MAP_FAILED);
	*(volatile uint64_t *)bar0 = cap;
	mmio_write32(bar0, NVME_REG_CSTS, csts);

	return bar0;
}

/**
 * Reset a controller reporting the given CAP.MPSMIN and CSTS, and compare the result
 *
 * CC is checked as well: the reset must leave CC.EN=0 whatever it returns.
 */
static int
reset_expect(const char *what, uint8_t mpsmin, uint32_t csts, int expected)
{
	struct nvme_controller ctrlr = {0};
	uint64_t cap = ((uint64_t)CAP_TO << 24) | ((uint64_t)mpsmin << CAP_MPSMIN);
	uint64_t cap_out = ~0ULL;
	uint8_t *bar0 = bar0_map(cap, csts);
	uint32_t cc;
	int err;

	// As a controller left enabled by a previous user
	nvme_mmio_cc_write(bar0, nvme_reg_cc_set_en(0, 0x1));

	err = nvme_controller_reset_via_bar0(&ctrlr, bar0, &cap_out);
	cc = nvme_mmio_cc_read(bar0);
	munmap(bar0, 0x1000);

	if (err != expected || nvme_reg_cc_get_en(cc) || (!err && cap_out != cap) ||
	    (err && cap_out != ~0ULL)) {
		printf("FAILED: reset of %s; err(%d) expected(%d) cc(0x%08" PRIx32
		       ") cap(0x%016" PRIx64 ") cap_out(0x%016" PRIx64 ")\n",
		       what, err, expected, cc, cap, cap_out);
		return 1;
	}

	printf("PASSED: reset of %s; err(%d) cc(0x%08" PRIx32 ")\n", what, err, cc);
	return 0;
}

int
main(void)
{
	int failed = 0;

	// An assert() aborts before buffered output reaches a pipe; keep the lines before it
	setvbuf(stdout, NULL, _IOLBF, 0);

	failed += reset_expect("a controller with CAP.MPSMIN=0", 0, 0x0, 0);
	failed += reset_expect("a controller with CAP.MPSMIN=1", 1, 0x0, -ENOTSUP);
	failed += reset_expect("a controller with CAP.MPSMIN=15", 15, 0x0, -ENOTSUP);
	// The wait comes first: a controller that does not disable is not reported as unsupported
	failed += reset_expect("a controller with CAP.MPSMIN=1 and CSTS.RDY stuck", 1, 0x1,
			       -ETIMEDOUT);

	return failed ? 1 : 0;
}
