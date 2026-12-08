// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Helpers for Linux PCI interface via sysfs
 * =========================================
 *
 * - Scan system for PCI devices / functions
 *   - Callback invocation on each discovered function
 *
 * - Retrieve "handles" to PCI devices via pci_func_{open,close} using PCI BDF
 *  - Handles provide PCI addresses, identifiers, and a container for BAR regions
 *
 * - Does BAR region mapping via /sys/bus/pci/devices/<PCI_ADDR>/resourceX
 *
 * - Resizes a BAR via /sys/bus/pci/devices/\<PCI_ADDR\>/resourceX_resize, for functions with the
 *   Resizable BAR capability whose firmware assigned a BAR smaller than the device supports
 *
 * - Provides no MMIO accessors; mmio.h provides mmio_read32(), mmio_read64(), mmio_write32()
 *   and mmio_write64()
 *
 * - Sets and clears Bus Master via /sys/bus/pci/devices/<PCI_ADDR>/config
 *
 * @file pci.h
 * @version 0.13.1
 */

#include <string.h>
#include <linux/pci_regs.h>

#define PCI_BDF_LEN 12
#define PCI_NBARS 6

enum pci_scan_action { PCI_SCAN_ACTION_CLAIM_FUNC = 0x1, PCI_SCAN_ACTION_RELEASE_FUNC = 0x2 };

struct pci_addr {
	uint32_t value;
};

static inline uint8_t
pci_addr_get_function(uint32_t bdf)
{
	return bdf & 0x7;
}

static inline uint8_t
pci_addr_get_device(uint32_t bdf)
{
	return (bdf >> 3) & 0x1f;
}

static inline uint8_t
pci_addr_get_bus(uint32_t bdf)
{
	return (bdf >> 8) & 0xff;
}

static inline uint16_t
pci_addr_get_domain(uint32_t bdf)
{
	return (bdf >> 16) & 0xffff;
}

/**
 * Representation of PCI identifiers
 */
struct pci_idents {
	uint16_t vendor_id; ///< Device vendor; e.g. Samsung, QEMU
	uint16_t device_id; ///< Device identifier;
	uint32_t classcode; ///< Base, sub, and programming-interface
};

/**
 * Encapsulation of a PCI BAR region mapping
 */
struct pci_func_bar {
	uint64_t size; ///< The size of the BAR region
	void *region;  ///< Pointer to mmap'ed BAR region
	uint8_t id;    ///< One of the six BARs; [0-5]
	int fd;        ///< Handle to file-representation
};

struct pci_func {
	struct pci_addr addr;                ///< The address of the PCI device function
	char bdf[PCI_BDF_LEN + 1];           ///< PCI address as a null-terminated full BDF string
	struct pci_idents ident;             ///< Describes who made it and what it is
	struct pci_func_bar bars[PCI_NBARS]; ///< The six BARs associated with a PCI Function
};

/**
 * Callback function definition for pci_scan(); must return a 'pci_scan_action'
 *
 * Return PCI_SCAN_ACTION_CLAIM_FUNC to take ownership of the struct pci_func,
 * or PCI_SCAN_ACTION_RELEASE_FUNC to have pci_scan() clean it up.
 */
typedef int (*pci_func_callback)(struct pci_func *func, void *callback_arg);

static inline int
pci_bar_pr(struct pci_func_bar *bar)
{
	int wrtn = 0;

	printf("pci_bar:\n");
	printf("  id: %" PRIu8 "\n", bar->id);
	printf("  fd: %d\n", bar->fd);
	printf("  size: %" PRIu64 "\n", bar->size);
	printf("  region: %p\n", bar->region);

	return wrtn;
}

static inline int
pci_func_pr(struct pci_func *func)
{
	int wrtn = 0;

	printf("pci_func:\n");
	printf("  addr: '%04" PRIx16 ":%02" PRIx8 ":%02" PRIx8 ".%01" PRIx8
	       "' # numerical representation printed as string\n",
	       pci_addr_get_domain(func->addr.value), pci_addr_get_bus(func->addr.value),
	       pci_addr_get_device(func->addr.value), pci_addr_get_function(func->addr.value));

	printf("  bdf: '%.*s'  # string representation printed as is\n", PCI_BDF_LEN, func->bdf);
	printf("  ident:\n");
	printf("    vendor_id: 0x%" PRIx16 "\n", func->ident.vendor_id);
	printf("    device_id: 0x%" PRIx16 "\n", func->ident.device_id);
	printf("    classcode: 0x%" PRIx32 "\n", func->ident.classcode);

	return wrtn;
}

/**
 * Fills the given 'addr' with parts found when scanning a text repr. on the form '0000:05:00.0'
 */
static inline int
pci_addr_from_text(const char *text, struct pci_addr *addr)
{
	unsigned int domain, bus, device, function;
	int fields;

	fields = sscanf(text, "%4x:%2x:%2x.%1x", &domain, &bus, &device, &function);
	if (fields != 4) {
		return -EINVAL;
	}

	if ((domain > 0xFFFF) || (bus > 0xFF) || (device > 0x1F) || (function > 0x07)) {
		return -EINVAL;
	}

	addr->value = (domain << 16) | (bus << 8) | (device << 3) | function;

	return 0;
}

/**
 * Populates the given char-array with a textual representation of the given 'addr'
 *
 * @param addr The address to write as text
 * @param text At least PCI_BDF_LEN + 1 bytes, for the address and its terminating NUL
 *
 * @return On success, 0 is returned. On error, -EINVAL is returned when snprintf() fails or
 * truncates the text.
 */
static inline int
pci_addr_to_text(struct pci_addr *addr, char *text)
{
	int len;

	len = snprintf(text, PCI_BDF_LEN + 1, "%04" PRIx16 ":%02" PRIx8 ":%02" PRIx8 ".%01" PRIx8,
		       pci_addr_get_domain(addr->value), pci_addr_get_bus(addr->value),
		       pci_addr_get_device(addr->value), pci_addr_get_function(addr->value));
	if ((len < 0) || (len > PCI_BDF_LEN)) {
		return -EINVAL;
	}

	return 0;
}

/**
 * Write the name of the kernel driver bound to the function at bdf to name, from sysfs
 *
 * @return 0 on success, with name empty when no driver is bound; negative errno otherwise
 */
static inline int
pci_func_driver(const char *bdf, char *name, size_t nbytes)
{
	char path[256], target[256];
	const char *base;
	ssize_t len;

	name[0] = '\0';
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/driver", PCI_BDF_LEN, bdf);
	len = readlink(path, target, sizeof(target) - 1);
	if (len < 0) {
		return (errno == ENOENT) ? 0 : -errno;
	}
	target[len] = '\0';
	base = strrchr(target, '/');
	snprintf(name, nbytes, "%.31s", base ? base + 1 : target);

	return 0;
}

static inline int
pci_func_open(const char *bdf, struct pci_func *func)
{
	const char *sysfs_root = "/sys/bus/pci/devices";
	char path[256] = {0};
	char buf[16] = {0};
	ssize_t ret;
	int fd, err;

	err = pci_addr_from_text(bdf, &func->addr);
	if (err) {
		return err;
	}
	snprintf(func->bdf, sizeof(func->bdf), "%.*s", PCI_BDF_LEN, bdf);

	// vendor_id
	snprintf(path, sizeof(path), "%s/%s/vendor", sysfs_root, func->bdf);

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		return -errno;
	}

	ret = read(fd, buf, sizeof(buf) - 1);
	if (ret < 0) {
		err = errno;
		close(fd);
		return -err;
	}
	buf[ret] = 0;

	func->ident.vendor_id = strtoul(buf, NULL, 16);
	close(fd);

	// device_id
	snprintf(path, sizeof(path), "%s/%s/device", sysfs_root, func->bdf);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		return -errno;
	}

	ret = read(fd, buf, sizeof(buf) - 1);
	if (ret < 0) {
		err = errno;
		close(fd);
		return -err;
	}
	buf[ret] = 0;

	func->ident.device_id = strtoul(buf, NULL, 16);
	close(fd);

	// classcode
	snprintf(path, sizeof(path), "%s/%s/class", sysfs_root, func->bdf);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		return -errno;
	}

	ret = read(fd, buf, sizeof(buf) - 1);
	if (ret < 0) {
		err = errno;
		close(fd);
		return -err;
	}
	buf[ret] = 0;

	func->ident.classcode = strtoul(buf, NULL, 16);
	close(fd);

	for (int id = 0; id < PCI_NBARS; ++id) {
		func->bars[id].id = id;
		func->bars[id].fd = -1;
	}

	return 0;
}

static inline int
pci_bar_unmap(struct pci_func_bar *bar)
{
	if (!bar) {
		return -EINVAL;
	}

	if (bar->region) {
		munmap(bar->region, bar->size);
		close(bar->fd);
	}

	bar->fd = -1;
	bar->region = NULL;

	return 0;
}

/**
 * Read the size of PCI BAR `id` for the function at `bdf` from sysfs, without
 * mapping it. Useful for verifying BAR sizing before mapping or for callers
 * that only need the size (e.g. to check BAR1 vs device memory size).
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
pci_bar_size(const char *bdf, uint8_t id, size_t *size)
{
	struct stat barstat = {0};
	char path[256] = {0};
	int err;

	if (!bdf || !size) {
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/resource%" PRIu8, PCI_BDF_LEN, bdf,
		 id);

	err = stat(path, &barstat);
	if (err) {
		return -errno;
	}

	*size = (size_t)barstat.st_size;
	return 0;
}

/**
 * Read the size of the largest PCI memory BAR for the function at `bdf`.
 *
 * Scans all BARs and returns the largest. Non-existent resourceN entries
 * (unmapped BARs and the high half of a 64-bit BAR) are skipped.
 *
 * @return 0 on success with *size set, negative errno on failure.
 */
static inline int
pci_bar_largest_size(const char *bdf, size_t *size)
{
	size_t largest = 0;
	int found = 0;

	if (!bdf || !size) {
		return -EINVAL;
	}

	for (uint8_t id = 0; id < PCI_NBARS; ++id) {
		size_t bar = 0;
		int err = pci_bar_size(bdf, id, &bar);

		if (err == -ENOENT) {
			continue; // unmapped BAR, or high half of a 64-bit BAR
		}
		if (err) {
			return err;
		}
		found = 1;
		if (bar > largest) {
			largest = bar;
		}
	}

	if (!found) {
		return -ENOENT;
	}

	*size = largest;
	return 0;
}

/**
 * Read the sizes PCI BAR `id` of the function at `bdf` can be resized to, from sysfs
 * resourceN_resize, which the kernel provides for functions with the Resizable BAR capability.
 *
 * Bit n of *sizes set means a size of 2^n MiB is supported.
 *
 * @return 0 on success with *sizes set, -ENOENT when the BAR is not resizable, negative errno on
 * other failures.
 */
static inline int
pci_bar_resize_sizes(const char *bdf, uint8_t id, uint64_t *sizes)
{
	char path[256] = {0}, buf[32] = {0};
	ssize_t len;
	int fd, err;

	if (!bdf || !sizes) {
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/resource%" PRIu8 "_resize",
		 PCI_BDF_LEN, bdf, id);

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	len = read(fd, buf, sizeof(buf) - 1);
	if (len <= 0) {
		err = (len < 0) ? -errno : -EIO;
		close(fd);
		return err;
	}
	close(fd);

	*sizes = strtoull(buf, NULL, 16);
	return 0;
}

/**
 * Resize PCI BAR `id` of the function at `bdf` to `size` bytes, a power of two from 1 MiB that
 * pci_bar_resize_sizes() lists.
 *
 * The kernel resizes a BAR only while no driver is bound to the function, and reassigns the
 * bridge windows above it; pci_bar_resize() fails when the bridge windows cannot contain the BAR
 * at the new size, which can require "Above 4G Decoding" to be enabled in the firmware. The BAR
 * has the new size until the next reset of the system, also for a driver bound afterwards.
 *
 * @return 0 on success, -EINVAL for a size the BAR does not support, -EBUSY while a driver is
 * bound, negative errno on other failures.
 */
static inline int
pci_bar_resize(const char *bdf, uint8_t id, size_t size)
{
	char path[256] = {0}, buf[8] = {0};
	uint64_t sizes = 0;
	int bit, fd, len, err;
	ssize_t ret;

	if (!bdf || size < (1ULL << 20) || (size & (size - 1))) {
		return -EINVAL;
	}
	bit = __builtin_ctzll(size) - 20;

	err = pci_bar_resize_sizes(bdf, id, &sizes);
	if (err) {
		return err;
	}
	if (!(sizes & (1ULL << bit))) {
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/resource%" PRIu8 "_resize",
		 PCI_BDF_LEN, bdf, id);
	len = snprintf(buf, sizeof(buf), "%d", bit);

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	ret = write(fd, buf, len);
	if (ret != len) {
		err = (ret < 0) ? -errno : -EIO;
		close(fd);
		return err;
	}
	close(fd);

	return 0;
}

/**
 * Resize PCI BAR `id` of the function at `bdf` to the largest size it supports, unless it already
 * has that size; see pci_bar_resize() for the conditions under which the kernel resizes a BAR.
 *
 * @return 0 on success with *size, when not NULL, set to the BAR's size afterwards, -ENOENT when
 * the BAR is not resizable, negative errno on other failures.
 */
static inline int
pci_bar_resize_largest(const char *bdf, uint8_t id, size_t *size)
{
	uint64_t sizes = 0;
	size_t now = 0, largest;
	int err;

	err = pci_bar_resize_sizes(bdf, id, &sizes);
	if (err) {
		return err;
	}
	if (!sizes) {
		return -ENOENT;
	}
	largest = (size_t)1 << (63 - __builtin_clzll(sizes) + 20);

	err = pci_bar_size(bdf, id, &now);
	if (err) {
		return err;
	}
	if (now != largest) {
		err = pci_bar_resize(bdf, id, largest);
		if (err) {
			return err;
		}
		now = largest;
	}

	if (size) {
		*size = now;
	}
	return 0;
}

static inline int
pci_bar_map(const char *bdf, uint8_t id, struct pci_func_bar *bar)
{
	struct stat barstat = {0};
	char path[256] = {0};
	int err;

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/resource%" PRIu8, PCI_BDF_LEN, bdf,
		 id);

	err = stat(path, &barstat);
	if (err) {
		return -errno;
	}

	bar->fd = open(path, O_RDWR | O_CLOEXEC);
	if (bar->fd == -1) {
		return -errno;
	}

	bar->size = barstat.st_size;
	bar->id = id;
	bar->region = mmap(NULL, bar->size, PROT_READ | PROT_WRITE, MAP_SHARED, bar->fd, 0x0);
	if (MAP_FAILED == bar->region) {
		err = errno;
		close(bar->fd);
		bar->fd = -1;
		bar->region = NULL;
		return -err;
	}

	return 0;
}

static inline void
pci_func_close(struct pci_func *func)
{
	if (!func) {
		return;
	}

	for (int id = 0; id < PCI_NBARS; ++id) {
		pci_bar_unmap(&func->bars[id]);
	}
}

/**
 * Set or clear PCI_COMMAND_MASTER in a configuration space reached through a file descriptor
 *
 * The other bits of the command register are written back as read, and nothing is written when
 * the bit already has the wanted value.
 *
 * @param fd     Open for reading and writing on something holding the configuration space
 * @param offset Where the configuration space starts in fd; 0 for the sysfs config file
 * @param on     Non-zero to let the function master the bus, 0 to stop it
 *
 * @return 0 on success; negative errno when the read or the write fails, -EIO when either is short
 */
static inline int
pci_config_bus_master_set(int fd, off_t offset, int on)
{
	uint16_t cmd, want;
	ssize_t ret;

	ret = pread(fd, &cmd, sizeof(cmd), offset + PCI_COMMAND);
	if (ret != (ssize_t)sizeof(cmd)) {
		return ret < 0 ? -errno : -EIO;
	}

	want = on ? (cmd | PCI_COMMAND_MASTER) : (cmd & ~PCI_COMMAND_MASTER);
	if (want == cmd) {
		return 0;
	}

	ret = pwrite(fd, &want, sizeof(want), offset + PCI_COMMAND);
	if (ret != (ssize_t)sizeof(want)) {
		return ret < 0 ? -errno : -EIO;
	}

	return 0;
}

/**
 * Open the sysfs config file of the function at `bdf` for reading and writing
 *
 * @return A file descriptor the caller close()s, negative errno on failure.
 */
static inline int
pci_config_open(const char *bdf)
{
	char path[256] = {0};
	int fd;

	if (!bdf || !bdf[0]) {
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.*s/config", PCI_BDF_LEN, bdf);

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}

	return fd;
}

/**
 * Set or clear PCI_COMMAND_MASTER of the function at `bdf` through its sysfs config file
 *
 * For a function no kernel driver sets it for, as one bound to uio_pci_generic. A function
 * behind vfio-pci has its configuration space on the vfio device fd instead.
 *
 * @return 0 on success, negative errno on failure.
 */
static inline int
pci_func_bus_master_set(const char *bdf, int on)
{
	int fd, err;

	fd = pci_config_open(bdf);
	if (fd < 0) {
		return fd;
	}

	err = pci_config_bus_master_set(fd, 0, on);
	close(fd);

	return err;
}

/**
 * Scans /sys/bus/pci/devices for PCI functions and calls the provided callback for each one
 *
 * pci_scan() skips a function that pci_func_open() cannot open, without returning the error.
 *
 * @return 0 on success, -ENOMEM when a function cannot be allocated, -EIO when the callback
 * returns an unknown action, or the negative errno of opendir()
 */
static inline int
pci_scan(pci_func_callback callback, void *callback_arg)
{
	const char *sysfs_path = "/sys/bus/pci/devices";
	int err = 0;
	struct dirent *entry;
	DIR *dir;

	dir = opendir(sysfs_path);
	if (!dir) {
		return -errno;
	}

	while ((entry = readdir(dir))) {
		struct pci_func *func;
		int action;

		if (entry->d_name[0] == '.') {
			continue;
		}

		func = calloc(1, sizeof(*func));
		if (!func) {
			err = -ENOMEM;
			goto exit;
		}

		if (pci_func_open(entry->d_name, func)) {
			free(func);
			continue;
		}

		action = callback(func, callback_arg);
		switch (action) {
		case PCI_SCAN_ACTION_CLAIM_FUNC:
			break;
		case PCI_SCAN_ACTION_RELEASE_FUNC:
			pci_func_close(func);
			free(func);
			break;
		default:
			pci_func_close(func);
			free(func);
			err = -EIO;
			goto exit;
		}
	}

exit:
	closedir(dir);
	return err;
}
