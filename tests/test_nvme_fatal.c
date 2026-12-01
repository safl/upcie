// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller paths on registers in host memory
 * =================================================
 *
 * The reset: -ENOTSUP for a CAP.MPSMIN above 0, after the wait for CSTS.RDY=0 and with CC.EN left
 * at 0.
 *
 * The three waits on CSTS: -ENODEV at once for all ones, -EIO at once for CSTS.CFS under the wait
 * for CSTS.RDY=1 or for CSTS.SHST=complete, and only once the time is up under the wait for
 * CSTS.RDY=0.
 *
 * No device is needed, and no thread plays the controller: the registers do not change during a
 * case.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>
#include <time.h>

#define CAP_TO 1      ///< CAP.TO in units of 500 ms
#define CAP_MPSMIN 48 ///< Bit offset of CAP.MPSMIN
#define WAIT_MS 200   ///< Time given to a wait on CSTS

#define CSTS_RDY 0x1u
#define CSTS_CFS 0x2u
#define CSTS_SHST_COMPLETE ((uint32_t)NVME_CSTS_SHST_COMPLETE << 2)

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

/**
 * A removed controller reads every register as all ones, CAP.MPSMIN=15 among them; the reset
 * reports the removal, not an unsupported page size
 */
static int
test_reset_removed(void)
{
	struct nvme_controller ctrlr = {0};
	uint64_t cap_out = 0;
	uint8_t *bar0 = bar0_map(~0ULL, ~0U);
	int err;

	memset(bar0, 0xff, 0x1000);

	err = nvme_controller_reset_via_bar0(&ctrlr, bar0, &cap_out);
	munmap(bar0, 0x1000);

	if (err != -ENODEV || cap_out) {
		printf("FAILED: reset of a removed controller; err(%d) expected(%d) "
		       "cap_out(0x%016" PRIx64 ")\n",
		       err, -ENODEV, cap_out);
		return 1;
	}

	printf("PASSED: reset of a removed controller; err(%d)\n", err);
	return 0;
}

/**
 * Run one of the waits on a CSTS that does not change, and compare the result and the time taken
 *
 * With 'at_once' the wait must return well before WAIT_MS, on what the first read says; without
 * it the wait must have lasted WAIT_MS.
 */
static int
wait_expect(const char *name, int (*wait)(void *mmio, int timeout_ms), uint32_t csts, int expected,
	    int at_once)
{
	uint8_t *bar0 = bar0_map(0, csts);
	struct timespec begin, end;
	int64_t elapsed_us;
	int err;

	clock_gettime(CLOCK_MONOTONIC, &begin);
	err = wait(bar0, WAIT_MS);
	clock_gettime(CLOCK_MONOTONIC, &end);
	munmap(bar0, 0x1000);

	elapsed_us = (int64_t)(end.tv_sec - begin.tv_sec) * 1000000 +
		     (end.tv_nsec - begin.tv_nsec) / 1000;

	if (err != expected || (at_once && elapsed_us >= WAIT_MS * 1000 / 2) ||
	    (!at_once && elapsed_us < WAIT_MS * 1000)) {
		printf("FAILED: %s with CSTS=0x%08" PRIx32 "; err(%d) expected(%d) "
		       "elapsed_us(%" PRId64 ") at_once(%d)\n",
		       name, csts, err, expected, elapsed_us, at_once);
		return 1;
	}

	printf("PASSED: %s with CSTS=0x%08" PRIx32 "; err(%d) elapsed_us(%" PRId64 ")\n", name,
	       csts, err, elapsed_us);
	return 0;
}

static int
test_wait_until_ready(void)
{
	const char *name = "wait for CSTS.RDY=1";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_RDY, 0, 1);
	// CSTS.RDY is what is waited for; CSTS.CFS next to it does not undo it
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_RDY | CSTS_CFS, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, CSTS_CFS, -EIO, 1);
	// All ones has CSTS.RDY set; it is not a ready controller
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_ready, 0x0, -ETIMEDOUT, 0);

	return failed;
}

static int
test_wait_until_not_ready(void)
{
	const char *name = "wait for CSTS.RDY=0";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, 0x0, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_CFS, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_RDY, -ETIMEDOUT, 0);
	// CSTS.CFS does not end the wait, a controller being disabled may still report it
	failed += wait_expect(name, nvme_mmio_csts_wait_until_not_ready, CSTS_RDY | CSTS_CFS, -EIO,
			      0);

	return failed;
}

static int
test_wait_until_shutdown_complete(void)
{
	const char *name = "wait for CSTS.SHST=complete";
	int failed = 0;

	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_SHST_COMPLETE, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_CFS | CSTS_SHST_COMPLETE, 0, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete,
			      CSTS_RDY | CSTS_CFS, -EIO, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete, ~0U, -ENODEV, 1);
	failed += wait_expect(name, nvme_mmio_csts_wait_until_shutdown_complete, CSTS_RDY,
			      -ETIMEDOUT, 0);

	return failed;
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
	failed += test_reset_removed();

	failed += test_wait_until_ready();
	failed += test_wait_until_not_ready();
	failed += test_wait_until_shutdown_complete();

	return failed ? 1 : 0;
}
