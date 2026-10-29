// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Exercise the doorbell offsets
 * =============================
 *
 * Pure arithmetic on a CAP value, checked against offsets worked out from the
 * NVMe base specification, so no device is needed.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

struct expect {
	uint8_t dstrd;
	uint32_t qid;
	size_t sqtdbl;
	size_t cqhdbl;
};

static const struct expect g_expect[] = {
	{0, 0, 0x1000, 0x1004},
	{0, 1, 0x1008, 0x100C},
	{1, 1, 0x1010, 0x1018},
	{2, 3, 0x1060, 0x1070},
	{15, 65535, 0x1000 + ((size_t)131070 << 17), 0x1000 + ((size_t)131071 << 17)},
};

int
main(void)
{
	for (size_t i = 0; i < sizeof(g_expect) / sizeof(*g_expect); ++i) {
		const struct expect *e = &g_expect[i];
		uint64_t cap = (uint64_t)e->dstrd << 32;

		if (nvme_reg_cap_get_dstrd(cap) != e->dstrd) {
			printf("FAILED: CAP(0x%" PRIx64 ") gives dstrd(%u)\n", cap,
			       nvme_reg_cap_get_dstrd(cap));
			return 1;
		}
		if (nvme_reg_sqtdbl(cap, e->qid) != e->sqtdbl) {
			printf("FAILED: dstrd(%u) qid(%u): sqtdbl(0x%zx) != 0x%zx\n", e->dstrd,
			       e->qid, nvme_reg_sqtdbl(cap, e->qid), e->sqtdbl);
			return 1;
		}
		if (nvme_reg_cqhdbl(cap, e->qid) != e->cqhdbl) {
			printf("FAILED: dstrd(%u) qid(%u): cqhdbl(0x%zx) != 0x%zx\n", e->dstrd,
			       e->qid, nvme_reg_cqhdbl(cap, e->qid), e->cqhdbl);
			return 1;
		}
	}

	printf("PASSED: doorbell offsets\n");
	return 0;
}
