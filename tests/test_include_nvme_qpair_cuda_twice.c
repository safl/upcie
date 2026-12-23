// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * nvme_qpair_cuda.h included twice
 *
 * upcie_cuda.h includes nvme_qpair_cuda.h, and a consumer's HIP header can
 * include nvme_qpair_cuda.h again in the same translation unit. Without an
 * include guard the second include redefines struct nvme_qpair_cuda, and the
 * translation unit does not compile. nvme_qpair_cuda.h compiles without the
 * CUDA toolkit on the host side.
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>
#include <upcie/nvme/nvme_qpair_cuda.h>
#include <upcie/nvme/nvme_qpair_cuda.h>

int
main(void)
{
	struct nvme_qpair_cuda qp = {0};

	return qp.depth;
}
