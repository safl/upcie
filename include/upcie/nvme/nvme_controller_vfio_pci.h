// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller bring-up helpers on a mapped BAR0
 * =================================================
 *
 * The NVMe controller reset, enable and shutdown sequences, as
 * nvme_controller_open_dmamem() and nvme_controller_close_dmamem() drive them
 * once BAR0 is mapped, whatever the backend.
 *
 * @file nvme_controller_vfio_pci.h
 * @version 0.13.0
 */

/**
 * Read CAP, derive the controller's timeouts, disable the controller, wait
 * for CSTS.RDY=0.
 *
 * The caller uses *cap_out when programming CC on enable.
 *
 * @return 0 on success; the error of the wait when CSTS.RDY does not drop;
 * -ENOTSUP when CAP.MPSMIN is above 0, as the queues and the PRPs are laid out
 * in 4 KiB pages and nvme_controller_enable_via_bar0() writes CC.MPS=0. The
 * controller is left disabled.
 */
static inline int
nvme_controller_reset_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0, uint64_t *cap_out)
{
	uint64_t cap = nvme_mmio_cap_read(bar0);
	int err;

	ctrlr->base.cap = cap;
	ctrlr->base.timeout_ms = nvme_reg_cap_get_to(cap) * 500;
	ctrlr->base.admin_timeout_ms = NVME_ADMIN_TIMEOUT_MS;
	ctrlr->shutdown_timeout_ms = NVME_SHUTDOWN_TIMEOUT_MS;

	nvme_mmio_cc_disable(bar0);

	err = nvme_mmio_csts_wait_until_not_ready(bar0, ctrlr->base.timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_not_ready(); err(%d)", err);
		return err;
	}

	// After the wait: a removed controller reads CAP as all ones, the wait reports it
	if (nvme_reg_cap_get_mpsmin(cap)) {
		UPCIE_DEBUG("FAILED: CAP.MPSMIN(%u); smallest page is %u bytes, above 4096",
			    nvme_reg_cap_get_mpsmin(cap), 4096U << nvme_reg_cap_get_mpsmin(cap));
		return -ENOTSUP;
	}

	*cap_out = cap;
	return 0;
}

/**
 * Program CC with the standard defaults and wait for CSTS.RDY=1.
 *
 * The AQA/ASQ/ACQ programming must have already happened (via
 * nvme_mmio_aq_setup) so the controller finds the admin queue on
 * enable.
 */
static inline int
nvme_controller_enable_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0, uint64_t cap)
{
	uint32_t css = (nvme_reg_cap_get_css(cap) & (1 << 6)) ? 0x6 : 0x0;
	uint32_t cc = 0;
	int err;

	cc = nvme_reg_cc_set_css(cc, css);
	cc = nvme_reg_cc_set_shn(cc, 0x0);
	cc = nvme_reg_cc_set_mps(cc, 0x0);
	cc = nvme_reg_cc_set_ams(cc, 0x0);
	cc = nvme_reg_cc_set_iosqes(cc, 6);
	cc = nvme_reg_cc_set_iocqes(cc, 4);
	cc = nvme_reg_cc_set_en(cc, 0x1);

	nvme_mmio_cc_write(bar0, cc);
	ctrlr->base.cc = cc;

	err = nvme_mmio_csts_wait_until_ready(bar0, ctrlr->base.timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_ready(); err(%d)", err);
		return err;
	}

	return 0;
}

/**
 * Notify an enabled controller of a normal shutdown and wait for CSTS.SHST to
 * report completion.
 *
 * CC.EN stays set; the caller disables the controller afterwards with the
 * CC.EN=0 sequence. A controller with CC.EN=0, CSTS.CFS=1 or CSTS.RDY=0, or
 * one whose shutdown already completed, is left as it is. A removed controller
 * reads all ones and takes the CSTS.CFS path.
 *
 * @return 0 on success, and on a controller left as it is: CC.EN=0, CSTS.CFS=1,
 * CSTS.RDY=0 or CSTS.SHST=complete; -EINVAL when ctrlr->shutdown_timeout_ms is
 * 0, as on a controller that did not come through
 * nvme_controller_reset_via_bar0(); the error of the wait otherwise: -ETIMEDOUT
 * when CSTS.SHST does not report completion in time, -EIO when CSTS.CFS comes
 * up during it, -ENODEV when CSTS turns to all ones.
 */
static inline int
nvme_controller_shutdown_via_bar0(struct nvme_controller *ctrlr, uint8_t *bar0)
{
	uint32_t cc, csts;
	int err;

	if (!ctrlr->shutdown_timeout_ms) {
		return -EINVAL;
	}

	cc = nvme_mmio_cc_read(bar0);
	if (!nvme_reg_cc_get_en(cc)) {
		return 0;
	}

	csts = nvme_mmio_csts_read(bar0);
	if (nvme_reg_csts_get_cfs(csts) || !nvme_reg_csts_get_rdy(csts)) {
		return 0;
	}

	if (nvme_reg_csts_get_shst(csts) == NVME_CSTS_SHST_COMPLETE) {
		return 0;
	}

	nvme_mmio_cc_shutdown(bar0, NVME_CC_SHN_NORMAL);

	err = nvme_mmio_csts_wait_until_shutdown_complete(bar0, ctrlr->shutdown_timeout_ms);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_mmio_csts_wait_until_shutdown_complete(); err(%d) "
			    "csts(0x%" PRIx32 ")",
			    err, nvme_mmio_csts_read(bar0));
		return err;
	}

	return 0;
}
