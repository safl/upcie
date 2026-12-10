// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * dmamem_iommu_map_pa error paths, without the module
 * ===================================================
 *
 * Checks that dmamem_iommu_map_pa_populate() gives back everything it took
 * when the inner backend fails, and that a failed dmamem_iommu_map_pa_attach()
 * leaves no handle that dmamem_iommu_map_pa_release() deletes a second time,
 * and that -EADDRINUSE fails the installation into the first device and counts
 * as installed for a device after it.
 *
 * ioctl(), calloc() and free() are replaced before the headers are included,
 * since the decorator is inline there. The UAPI header comes from the source
 * tree so the test builds without the DKMS package installed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../experimental/iommu_map_pa/module/iommu_map_pa.h"

#define NHANDLES 64

static long g_nalloc;
static int g_nadd;
static int g_fail_add = -1;
static int g_fail_errno = EIO;
static int g_live[NHANDLES];
static uint64_t g_next_handle;
static int g_stale_del;

static void *
counted_calloc(size_t nmemb, size_t size)
{
	void *ptr = calloc(nmemb, size);

	if (ptr) {
		g_nalloc++;
	}

	return ptr;
}

static void
counted_free(void *ptr)
{
	if (ptr) {
		g_nalloc--;
	}
	free(ptr);
}

static int
fake_ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	void *arg;

	(void)fd;
	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (request == IOMMU_MAP_PA) {
		struct iommu_map_pa_req *req = arg;

		if (g_nadd++ == g_fail_add) {
			errno = g_fail_errno;
			return -1;
		}
		if (g_next_handle + 1 >= NHANDLES) {
			errno = EIO;
			return -1;
		}
		req->map_handle = ++g_next_handle;
		g_live[req->map_handle] = 1;

		return 0;
	}
	if (request == IOMMU_UNMAP_PA) {
		struct iommu_unmap_pa_req *req = arg;

		if (req->map_handle >= NHANDLES || !g_live[req->map_handle]) {
			g_stale_del++;
			errno = ENOENT;
			return -1;
		}
		g_live[req->map_handle] = 0;

		return 0;
	}

	errno = ENOTTY;
	return -1;
}

#define calloc counted_calloc
#define free counted_free
#define ioctl fake_ioctl

#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#define GRAN 4096UL
#define NLUT 4

static int g_inner_err;
static int g_next_fd = 100;

static int
inner_populate(void *ctx, uint64_t va, uint64_t base, size_t size, uint64_t granularity,
	       uint64_t *lut_out, size_t nlut, struct dmabuf *attach_out)
{
	(void)ctx;
	(void)va;
	(void)size;

	if (g_inner_err) {
		return g_inner_err;
	}
	for (size_t i = 0; i < nlut; ++i) {
		lut_out[i] = base + i * granularity;
	}
	attach_out->fd = g_next_fd++;

	return 0;
}

static void
imp_init(struct dmamem_iommu_map_pa *imp)
{
	memset(imp, 0, sizeof(*imp));
	imp->fd = 3;
	strcpy(imp->bdfs[0], "0000:01:00.0");
	imp->nbdfs = 1;
	imp->window_base = 0x100000000ULL;
	imp->window_size = 1ULL << 30;
	imp->populate = inner_populate;
}

static int
live_handles(void)
{
	int n = 0;

	for (int i = 0; i < NHANDLES; ++i) {
		n += g_live[i];
	}

	return n;
}

static int
test_populate_unwinds(void)
{
	struct dmamem_iommu_map_pa imp;
	struct dmabuf attach = {.fd = -1};
	uint64_t lut[NLUT];
	int err;

	imp_init(&imp);
	g_inner_err = -EIO;

	err = dmamem_iommu_map_pa_populate(&imp, 0x200000, 0x200000, NLUT * GRAN, GRAN, lut, NLUT,
					   &attach);
	g_inner_err = 0;
	if (err != -EIO) {
		fprintf(stderr, "FAIL: populate gave err(%d), expected -EIO\n", err);
		return 1;
	}
	if (g_nalloc) {
		fprintf(stderr, "FAIL: populate left %ld allocation(s) behind\n", g_nalloc);
		return 1;
	}

	printf("OK: a failed inner populate gives back everything\n");
	return 0;
}

static int
test_populate_first_in_use(void)
{
	struct dmamem_iommu_map_pa imp;
	struct dmabuf attach = {.fd = -1};
	uint64_t lut[NLUT];
	int err;

	imp_init(&imp);
	g_fail_add = g_nadd;
	g_fail_errno = EADDRINUSE;

	err = dmamem_iommu_map_pa_populate(&imp, 0x200000, 0x200000, NLUT * GRAN, GRAN, lut, NLUT,
					   &attach);
	g_fail_add = -1;
	g_fail_errno = EIO;
	if (err != -EADDRINUSE) {
		fprintf(stderr, "FAIL: populate gave err(%d), expected -EADDRINUSE\n", err);
		return 1;
	}
	if (imp.maps) {
		fprintf(stderr, "FAIL: populate recorded a mapping it did not install\n");
		return 1;
	}
	if (g_nalloc) {
		fprintf(stderr, "FAIL: populate left %ld allocation(s) behind\n", g_nalloc);
		return 1;
	}

	printf("OK: -EADDRINUSE on the first device fails the populate\n");
	return 0;
}

static int
test_populate_second_in_use(void)
{
	struct dmamem_iommu_map_pa imp;
	struct dmabuf attach = {.fd = -1};
	uint64_t lut[NLUT];
	int err;

	imp_init(&imp);
	strcpy(imp.bdfs[1], "0000:02:00.0");
	imp.nbdfs = 2;
	g_fail_add = g_nadd + 1;
	g_fail_errno = EADDRINUSE;

	err = dmamem_iommu_map_pa_populate(&imp, 0x200000, 0x200000, NLUT * GRAN, GRAN, lut, NLUT,
					   &attach);
	g_fail_add = -1;
	g_fail_errno = EIO;
	if (err) {
		fprintf(stderr, "FAIL: populate gave err(%d), expected 0\n", err);
		return 1;
	}
	if (!imp.maps || imp.maps->handles[1]) {
		fprintf(stderr, "FAIL: populate did not count the second device as installed\n");
		return 1;
	}

	dmamem_iommu_map_pa_release(&imp, &attach);
	if (g_stale_del) {
		fprintf(stderr, "FAIL: release deleted %d handle(s) it did not own\n",
			g_stale_del);
		return 1;
	}
	if (live_handles()) {
		fprintf(stderr, "FAIL: %d handle(s) still mapped after release\n", live_handles());
		return 1;
	}
	if (g_nalloc) {
		fprintf(stderr, "FAIL: %ld allocation(s) left after release\n", g_nalloc);
		return 1;
	}

	printf("OK: -EADDRINUSE on a device after the first counts as installed\n");
	return 0;
}

static int
test_attach_unwinds(void)
{
	struct dmamem_iommu_map_pa imp;
	struct dmabuf attach[2];
	uint64_t lut[NLUT];
	int err;

	imp_init(&imp);

	for (int i = 0; i < 2; ++i) {
		memset(&attach[i], 0, sizeof(attach[i]));
		err = dmamem_iommu_map_pa_populate(&imp, 0x200000 * (i + 1), 0x200000 * (i + 1),
						   NLUT * GRAN, GRAN, lut, NLUT, &attach[i]);
		if (err) {
			fprintf(stderr, "FAIL: populate(%d) err(%d)\n", i, err);
			return 1;
		}
	}

	g_fail_add = g_nadd + 1;
	err = dmamem_iommu_map_pa_attach(&imp, "0000:02:00.0");
	g_fail_add = -1;
	if (err != -EIO) {
		fprintf(stderr, "FAIL: attach gave err(%d), expected -EIO\n", err);
		return 1;
	}
	if (imp.nbdfs != 1) {
		fprintf(stderr, "FAIL: a failed attach left nbdfs(%u)\n", imp.nbdfs);
		return 1;
	}

	for (int i = 0; i < 2; ++i) {
		dmamem_iommu_map_pa_release(&imp, &attach[i]);
	}
	if (g_stale_del) {
		fprintf(stderr,
			"FAIL: release deleted %d handle(s) the failed attach had undone\n",
			g_stale_del);
		return 1;
	}
	if (live_handles()) {
		fprintf(stderr, "FAIL: %d handle(s) still mapped after release\n", live_handles());
		return 1;
	}
	if (g_nalloc) {
		fprintf(stderr, "FAIL: %ld allocation(s) left after release\n", g_nalloc);
		return 1;
	}

	printf("OK: a failed attach leaves nothing for release to delete twice\n");
	return 0;
}

static int
test_failed_init_leaves_no_fd(void)
{
	struct dmamem_iommu_map_pa imp;
	struct dmamem dmem = {0};
	int err;

	imp_init(&imp);
	imp.populate = NULL;

	err = dmamem_from_iommu_map_pa(&dmem, &imp, GRAN, 65, NULL, inner_populate, NULL, NULL);
	if (!err) {
		fprintf(stderr, "FAIL: a registry of 65 bits of address space was accepted\n");
		return 1;
	}
	if (dmem.fd != -1) {
		fprintf(stderr, "FAIL: a refused registry init left fd(%d)\n", dmem.fd);
		return 1;
	}

	printf("OK: a refused dmamem_from_iommu_map_pa() leaves fd -1\n");
	return 0;
}

int
main(void)
{
	int nerr = 0;

	nerr += test_populate_unwinds();
	nerr += test_populate_first_in_use();
	nerr += test_populate_second_in_use();
	nerr += test_attach_unwinds();
	nerr += test_failed_init_leaves_no_fd();

	return nerr ? 1 : 0;
}
