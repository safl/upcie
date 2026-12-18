// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * NVMe controller bring-up helpers shared across the vfio-pci and uio backings
 * ============================================================================
 *
 * From a caller-supplied vfio device fd, acquire BAR0 and drive the
 * NVMe controller enable and shutdown sequence. nvme_controller_open_dmamem_vfio,
 * nvme_controller_open_dmamem_type1 and nvme_controller_open_dmamem_uio
 * share it once they have BAR0; how BAR0 was obtained and how DMA is
 * mapped stay with each caller.
 *
 * @file nvme_controller_vfio_pci.h
 * @version 0.13.1
 */

/**
 * Enable PCI bus master on a vfio device via config-space write.
 *
 * The controller needs BM=1 to DMA into any host- or peer-mapped
 * memory, regardless of which DMA API installed the mapping.
 */
static inline int
nvme_vfio_pci_bus_master_enable(int device_fd)
{
	struct vfio_region_info config = {0};
	uint16_t cmd;
	ssize_t ret;
	int err;

	config.index = VFIO_PCI_CONFIG_REGION_INDEX;
	err = vfio_device_get_region_info(device_fd, &config);
	if (err < 0) {
		return -errno;
	}

	ret = pread(device_fd, &cmd, sizeof(cmd), config.offset + PCI_COMMAND);
	if (ret != (ssize_t)sizeof(cmd)) {
		return ret < 0 ? -errno : -EIO;
	}

	if (!(cmd & PCI_COMMAND_MASTER)) {
		cmd |= PCI_COMMAND_MASTER;
		ret = pwrite(device_fd, &cmd, sizeof(cmd), config.offset + PCI_COMMAND);
		if (ret != (ssize_t)sizeof(cmd)) {
			return ret < 0 ? -errno : -EIO;
		}
	}

	return 0;
}

/**
 * Acquire BAR0 for the given vfio device.
 *
 * Enables bus master, mmap's BAR0 through the vfio fd, and populates
 * ctrlr->func.bars[0] so the submit/reap primitives can find the
 * doorbell region.
 *
 * @param device_fd      Open vfio device fd (obtained from a group or
 *                       from an iommufd cdev bind).
 * @param ctrlr          Controller descriptor; func.bars[0] is filled in.
 * @param bar0_out       On success, the mmap'd BAR0 base.
 * @param bar0_size_out  On success, the mapping length.
 *
 * @return 0 on success, negative errno on error.
 */
static inline int
nvme_vfio_pci_acquire_bar0(int device_fd, struct nvme_controller *ctrlr, void **bar0_out,
			   size_t *bar0_size_out)
{
	struct vfio_region_info region = {0};
	void *bar0;
	int err;

	err = nvme_vfio_pci_bus_master_enable(device_fd);
	if (err) {
		UPCIE_DEBUG("FAILED: nvme_vfio_pci_bus_master_enable(); err(%d)", err);
		return err;
	}

	region.index = VFIO_PCI_BAR0_REGION_INDEX;
	err = vfio_device_get_region_info(device_fd, &region);
	if (err < 0) {
		err = errno;
		UPCIE_DEBUG("FAILED: vfio_device_get_region_info(); errno(%d)", err);
		return -err;
	}

	bar0 = vfio_map_region(device_fd, region.size, region.offset);
	if (bar0 == MAP_FAILED) {
		err = errno;
		UPCIE_DEBUG("FAILED: vfio_map_region(); errno(%d)", err);
		return -err;
	}

	ctrlr->func.bars[0].region = bar0;
	ctrlr->func.bars[0].size = region.size;
	ctrlr->func.bars[0].id = 0;
	ctrlr->func.bars[0].fd = device_fd;

	*bar0_out = bar0;
	*bar0_size_out = region.size;

	return 0;
}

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
