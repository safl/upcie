// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Exercise the registry's bookkeeping
 * ===================================
 *
 * Pure bookkeeping: adoption takes addresses from a caller-supplied table, so
 * nothing here allocates device memory or touches a device. What is checked is
 * that a registered range resolves, an unregistered one does not, and that both
 * survive removal and failure.
 */
// The checks are assert()s, which NDEBUG removes, so the test undefines NDEBUG
#undef NDEBUG
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#define GRAN (2UL * 1024 * 1024)
#define GRAN_SHIFT 21
#define BASE 0x40000000UL ///< Granule aligned, well inside the default span

/**
 * A caller's finer-grained table, contiguous unless a break is asked for.
 *
 * `break_at` names a fine index whose address jumps, which is what adoption
 * must refuse: base + offset would otherwise resolve inside that granule to
 * an address the caller never gave us.
 */
static void
fill(uint64_t *lut, size_t n, size_t step, uint64_t phys, size_t break_at)
{
	for (size_t i = 0; i < n; ++i) {
		lut[i] = phys + (uint64_t)i * step;
		if (i >= break_at) {
			lut[i] += 0x100000000ULL;
		}
	}
}

static uint64_t
reg_addr(size_t granule)
{
	return 0xDDDD000000ULL + (uint64_t)granule * GRAN;
}

static int
test_adopt_resolves_and_remove_clears(void)
{
	struct dmamem_registry reg;
	uint64_t lut[GRAN / 4096 * 2];
	void *va = (void *)BASE;

	assert(!dmamem_registry_init(&reg, GRAN, 0, NULL, NULL, NULL, NULL));
	fill(lut, sizeof(lut) / sizeof(lut[0]), 4096, 0xAAAA000000ULL, (size_t)-1);

	if (dmamem_registry_adopt(&reg, va, GRAN * 2, lut, 12, NULL)) {
		printf("FAILED: adopting a contiguous range was refused\n");
		return 1;
	}

	if (reg.lut_phys[BASE >> GRAN_SHIFT] != 0xAAAA000000ULL) {
		printf("FAILED: the first granule did not take the caller's address\n");
		return 1;
	}
	if (!dmamem_registry_contains(&reg, va, GRAN * 2)) {
		printf("FAILED: the adopted range is not reported as contained\n");
		return 1;
	}

	if (dmamem_registry_remove(&reg, va)) {
		printf("FAILED: removing the registration was refused\n");
		return 1;
	}
	if (reg.lut_phys[BASE >> GRAN_SHIFT]) {
		printf("FAILED: removal left the granule resolving to an address\n");
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: adoption resolves, removal clears\n");
	return 0;
}

/**
 * A refused adoption must leave nothing behind.
 *
 * Adoption writes the table as it walks and can stop part-way, and a slot left
 * holding an address that no registration owns resolves to a plausible wrong
 * target rather than to the zero a caller reads as an error.
 */
static int
test_failed_adoption_leaves_no_addresses(void)
{
	struct dmamem_registry reg;
	uint64_t lut[GRAN / 4096 * 3];
	const size_t nfine = sizeof(lut) / sizeof(lut[0]);
	void *va = (void *)BASE;

	assert(!dmamem_registry_init(&reg, GRAN, 0, NULL, NULL, NULL, NULL));

	/* Break inside the third granule, so the first two are written before
	 * the walk refuses. */
	fill(lut, nfine, 4096, 0xBBBB000000ULL, (GRAN / 4096) * 2 + 4);

	if (!dmamem_registry_adopt(&reg, va, GRAN * 3, lut, 12, NULL)) {
		printf("FAILED: a discontiguous granule was accepted\n");
		return 1;
	}

	for (size_t k = 0; k < 3; ++k) {
		if (reg.lut_phys[(BASE >> GRAN_SHIFT) + k]) {
			printf("FAILED: granule %zu still resolves after a refused adoption\n", k);
			return 1;
		}
	}

	if (dmamem_registry_contains(&reg, va, GRAN)) {
		printf("FAILED: a refused adoption was recorded as contained\n");
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: a refused adoption leaves no addresses\n");
	return 0;
}

/**
 * Two backings must never share a granule.
 *
 * The table is indexed per granule, so an overlapping pair would each claim the
 * shared one, the second overwriting the first's address, and releasing either
 * would clear a granule the other still owns.
 */
static int
test_partial_overlap_is_refused(void)
{
	struct dmamem_registry reg;
	uint64_t lut[GRAN / 4096 * 3];
	const uint64_t first = reg_addr(0);

	assert(!dmamem_registry_init(&reg, GRAN, 0, NULL, NULL, NULL, NULL));
	fill(lut, sizeof(lut) / sizeof(lut[0]), 4096, 0xDDDD000000ULL, (size_t)-1);

	assert(!dmamem_registry_adopt(&reg, (void *)BASE, GRAN * 2, lut, 12, NULL));

	if (!dmamem_registry_adopt(&reg, (void *)(BASE + GRAN), GRAN * 2, lut, 12, NULL)) {
		printf("FAILED: a partially overlapping allocation was accepted\n");
		return 1;
	}

	if (reg.lut_phys[(BASE >> GRAN_SHIFT) + 1] != first + GRAN) {
		printf("FAILED: the refusal disturbed the granule it shares\n");
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: a partial overlap is refused\n");
	return 0;
}

/**
 * A range enclosing a live backing must be refused too.
 *
 * The lookup can only reuse a backing that encloses the range, so a range
 * enclosing a backing cannot share it. Accepting it would build a second
 * backing over granules the first still owns, which is the state the overlap
 * guard exists to prevent.
 */
static int
test_enclosing_range_is_refused(void)
{
	struct dmamem_registry reg;
	uint64_t lut[GRAN / 4096 * 3];
	const uint64_t first = reg_addr(0);

	assert(!dmamem_registry_init(&reg, GRAN, 0, NULL, NULL, NULL, NULL));
	fill(lut, sizeof(lut) / sizeof(lut[0]), 4096, 0xDDDD000000ULL, (size_t)-1);

	assert(!dmamem_registry_adopt(&reg, (void *)(BASE + GRAN), GRAN, lut, 12, NULL));

	if (!dmamem_registry_adopt(&reg, (void *)BASE, GRAN * 3, lut, 12, NULL)) {
		printf("FAILED: a range enclosing a live backing was accepted\n");
		return 1;
	}

	if (reg.lut_phys[(BASE >> GRAN_SHIFT) + 1] != first) {
		printf("FAILED: the refusal disturbed the backing it encloses\n");
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: a range enclosing a live backing is refused\n");
	return 0;
}

static int
test_unaligned_base_and_capacity_are_refused(void)
{
	struct dmamem_registry reg;
	uint64_t lut[GRAN / 4096];

	assert(!dmamem_registry_init(&reg, GRAN, 0, NULL, NULL, NULL, NULL));
	fill(lut, sizeof(lut) / sizeof(lut[0]), 4096, 0xCCCC000000ULL, (size_t)-1);

	if (!dmamem_registry_adopt(&reg, (void *)(BASE + 4096), GRAN, lut, 12, NULL)) {
		printf("FAILED: an unaligned allocation base was accepted\n");
		return 1;
	}

	/* Past the span the table was sized for. */
	if (!dmamem_registry_adopt(&reg, (void *)(1ULL << 62), GRAN, lut, 12, NULL)) {
		printf("FAILED: an allocation beyond the table span was accepted\n");
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: unaligned and out-of-span registrations are refused\n");
	return 0;
}

static uint64_t g_populate_va;
static uint64_t g_populate_base;

/// The allocation of any address is the two granules from BASE
static int
range_two_granules(void *ctx, uint64_t va, uint64_t *base_out, size_t *size_out)
{
	(void)ctx;
	(void)va;

	*base_out = BASE;
	*size_out = GRAN * 2;

	return 0;
}

static int
populate_record(void *ctx, uint64_t va, uint64_t base, size_t size, uint64_t granularity,
		uint64_t *lut_out, size_t nlut, struct dmabuf *attach_out)
{
	(void)ctx;
	(void)size;
	(void)attach_out;

	g_populate_va = va;
	g_populate_base = base;
	for (size_t i = 0; i < nlut; ++i) {
		lut_out[i] = 0xEEEE000000ULL + (uint64_t)i * granularity;
	}

	return 0;
}

/**
 * Populate is given the address being registered as well as the allocation range resolved it to.
 *
 * An exporter that has to export through an allocated address cannot use the base of the
 * allocation, which need not be allocated.
 */
static int
test_populate_is_given_the_registered_address(void)
{
	struct dmamem_registry reg;
	void *va = (void *)(BASE + GRAN + 4096);

	assert(!dmamem_registry_init(&reg, GRAN, 0, range_two_granules, populate_record, NULL,
				     NULL));

	if (dmamem_registry_add(&reg, va, 4096, NULL)) {
		printf("FAILED: a registration inside a two-granule allocation was refused\n");
		return 1;
	}

	if ((g_populate_va != (uint64_t)va) || (g_populate_base != BASE)) {
		printf("FAILED: populate was given va(0x%" PRIx64 ") base(0x%" PRIx64
		       "); expected va(%p) base(0x%lx)\n",
		       g_populate_va, g_populate_base, va, BASE);
		return 1;
	}

	dmamem_registry_term(&reg);
	printf("PASSED: populate is given the registered address\n");
	return 0;
}

/**
 * A failed dmamem_from_hostmem_registry() sets dmem.fd to -1, not to a value
 * that dmamem_destroy() or a caller would close as an open descriptor.
 */
static int
test_failed_hostmem_registry_leaves_no_fd(void)
{
	struct hostmem_config config = {.hugepgsz = GRAN};
	uint64_t lut[1] = {0xCCCC000000ULL};
	struct hostmem_hugepage hp = {
		.virt = (void *)BASE,
		.size = GRAN,
		.config = &config,
		.phys_lut = lut,
	};
	struct dmamem dmem;

	if (!dmamem_from_hostmem_registry(&dmem, &hp, 65)) {
		printf("FAILED: dmamem_from_hostmem_registry() with va_bits 65 succeeded\n");
		return 1;
	}
	if (dmem.fd != -1) {
		printf("FAILED: a failed registry init left fd(%d)\n", dmem.fd);
		return 1;
	}

	hp.virt = (void *)(BASE + 4096);
	if (!dmamem_from_hostmem_registry(&dmem, &hp, 0)) {
		printf("FAILED: dmamem_from_hostmem_registry() of an unaligned hugepage "
		       "succeeded\n");
		return 1;
	}
	if (dmem.fd != -1) {
		printf("FAILED: a failed dmamem_registry_adopt() left fd(%d)\n", dmem.fd);
		return 1;
	}

	printf("PASSED: a failed dmamem_from_hostmem_registry() leaves fd -1\n");
	return 0;
}

/**
 * A failed dmamem_from_shared_hostmem() also sets dmem.fd to -1.
 */
static int
test_failed_shared_lut_leaves_no_fd(void)
{
	uint64_t buf[(sizeof(struct hostmem_shared_desc) / sizeof(uint64_t)) + 1] = {0};
	struct hostmem_shared_desc *desc = (struct hostmem_shared_desc *)buf;
	struct dmamem dmem;

	desc->version = HOSTMEM_SHARED_DESC_VERSION;
	desc->kind = HOSTMEM_SHARED_LUT;
	desc->nbytes = GRAN;
	desc->nphys = 1;
	desc->gran_shift = GRAN_SHIFT;
	desc->phys[0] = 0xCCCC000000ULL;

	if (!dmamem_from_shared_hostmem(&dmem, (void *)BASE, desc, 65)) {
		printf("FAILED: dmamem_from_shared_hostmem() with va_bits 65 succeeded\n");
		return 1;
	}
	if (dmem.fd != -1) {
		printf("FAILED: a failed registry init left fd(%d)\n", dmem.fd);
		return 1;
	}

	if (!dmamem_from_shared_hostmem(&dmem, (void *)(BASE + 4096), desc, 0)) {
		printf("FAILED: dmamem_from_shared_hostmem() of an unaligned base succeeded\n");
		return 1;
	}
	if (dmem.fd != -1) {
		printf("FAILED: a failed dmamem_registry_adopt() left fd(%d)\n", dmem.fd);
		return 1;
	}

	printf("PASSED: a failed dmamem_from_shared_hostmem() leaves fd -1\n");
	return 0;
}

/**
 * A dmamem wrapping a hugepage allocation has the allocation's file descriptor
 * as its fd, so that the memory can be shared through the descriptor, and
 * dmamem_destroy() leaves the descriptor open.
 */
static int
test_hostmem_wrapper_keeps_the_fd(void)
{
	struct hostmem_config config = {.hugepgsz = GRAN};
	struct hostmem_hugepage hp = {0};
	struct dmamem dmem;
	uint64_t lut[1] = {0xAAAA000000ULL};
	int err;

	hp.fd = memfd_create("test_dmamem_registry", 0);
	assert(hp.fd >= 0);
	hp.virt = (void *)BASE;
	hp.size = GRAN;
	hp.config = &config;
	hp.nphys = 1;
	hp.phys_lut = lut;

	err = dmamem_from_hostmem_registry(&dmem, &hp, 0);
	if (err) {
		printf("FAILED: dmamem_from_hostmem_registry(); err(%d)\n", err);
		close(hp.fd);
		return 1;
	}
	if (dmem.fd != hp.fd) {
		printf("FAILED: the dmamem's fd(%d) is not the hugepages' fd(%d)\n", dmem.fd,
		       hp.fd);
		close(hp.fd);
		return 1;
	}

	dmamem_destroy(&dmem);
	if (fcntl(hp.fd, F_GETFD) == -1) {
		printf("FAILED: dmamem_destroy() closed the hugepages' fd\n");
		return 1;
	}
	close(hp.fd);

	return 0;
}

int
main(void)
{
	if (test_adopt_resolves_and_remove_clears()) {
		return 1;
	}
	if (test_failed_adoption_leaves_no_addresses()) {
		return 1;
	}
	if (test_partial_overlap_is_refused()) {
		return 1;
	}
	if (test_enclosing_range_is_refused()) {
		return 1;
	}
	if (test_unaligned_base_and_capacity_are_refused()) {
		return 1;
	}
	if (test_populate_is_given_the_registered_address()) {
		return 1;
	}
	if (test_failed_hostmem_registry_leaves_no_fd()) {
		return 1;
	}
	if (test_failed_shared_lut_leaves_no_fd()) {
		return 1;
	}
	if (test_hostmem_wrapper_keeps_the_fd()) {
		return 1;
	}

	return 0;
}
