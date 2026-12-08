// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The messages of upcie_ipc
 *
 * The specification is docs/src/upcie_ipc.md, which includes the structures
 * from this file. The layout of every message is asserted here, offset by
 * offset, so a change to it fails the build.
 *
 * @file upcie_ipc_msg.h
 */

#ifndef __UPCIE_IPC_MSG_H
#define __UPCIE_IPC_MSG_H

// clang-format off

/**
 * Operations of the protocol
 */
enum upcie_ipc_op {
	/** Settle version and limits; first on a connection */
	UPCIE_IPC_OP_VERSION = 1,
	/** The vfio_device_info of a device */
	UPCIE_IPC_OP_DEVICE_GET_INFO = 2,
	/** The vfio_region_info of a region, and its descriptor */
	UPCIE_IPC_OP_DEVICE_GET_REGION_INFO = 3,
	/** Reset the device */
	UPCIE_IPC_OP_DEVICE_RESET = 4,
	/** Make client memory reachable by the device */
	UPCIE_IPC_OP_DMA_MAP = 5,
	/** Make it unreachable again */
	UPCIE_IPC_OP_DMA_UNMAP = 6,
	/** The address space and the heap of a device */
	UPCIE_IPC_OP_ATTACH = 7,
	/** DMA memory from the server's heap */
	UPCIE_IPC_OP_HEAP_ALLOC = 8,
	/** Hand that memory back */
	UPCIE_IPC_OP_HEAP_FREE = 9,
	/** Report a mapping the client made itself, or have the server remove it */
	UPCIE_IPC_OP_MAP_REPORT = 10,
	/** What the server holds */
	UPCIE_IPC_OP_STATUS = 11,
	/** A message of the server's domain */
	UPCIE_IPC_OP_DOMAIN = 12,
	/** Rings in shared memory for a domain's requests */
	UPCIE_IPC_OP_CHANNEL_CREATE = 13,
	/** Remove them again */
	UPCIE_IPC_OP_CHANNEL_DESTROY = 14,
	/** A dma-buf of a range of a region */
	UPCIE_IPC_OP_DEVICE_REGION_EXPORT = 15,
	/** End the client's attachment to a device */
	UPCIE_IPC_OP_DETACH = 16,
	/** A notice of the server's: a device was added or removed */
	UPCIE_IPC_OP_DEVICE_EVENT = 17,
};

/** The longest message before VERSION */
#define UPCIE_IPC_MSG_NBYTES_BASE 4096
/** The longest message this side accepts */
#define UPCIE_IPC_MSG_NBYTES_MAX 65536
/** The most descriptors per message before VERSION */
#define UPCIE_IPC_FDS_BASE 1
/** The most descriptors this side accepts */
#define UPCIE_IPC_FDS_MAX 8
/** A domain's name and version, terminated */
#define UPCIE_IPC_DOMAIN_NAME_NBYTES 64
/** The longest reason text a failed reply carries, with its NUL */
#define UPCIE_IPC_ERROR_TEXT_NBYTES 256

/** Bits 0 to 3 of flags: the message's type */
#define UPCIE_IPC_HDR_TYPE_MASK 0xFU
/** A command, from either end */
#define UPCIE_IPC_HDR_TYPE_COMMAND 0x0U
/** The reply to the command of the same msg_id */
#define UPCIE_IPC_HDR_TYPE_REPLY 0x1U
/** No reply: a notice, or a command a client posts */
#define UPCIE_IPC_HDR_FLAG_NO_REPLY 0x10U
/** The reply reports a failure in error */
#define UPCIE_IPC_HDR_FLAG_ERROR 0x20U

/**
 * The start of every message: command, reply and notice
 */
struct upcie_ipc_hdr {
	/** Chosen by the sender of a command, and returned in its reply */
	uint16_t msg_id;
	/** One of enum upcie_ipc_op */
	uint16_t op;
	/** Length of the message, this header included */
	uint32_t nbytes;
	/** UPCIE_IPC_HDR_TYPE_* and UPCIE_IPC_HDR_FLAG_* */
	uint32_t flags;
	/** With UPCIE_IPC_HDR_FLAG_ERROR: a positive errno */
	uint32_t error;
	/** Which of the server's devices, from zero; ENODEV for another */
	uint32_t dev_index;
	/** Descriptors accompanying the message */
	uint32_t nfds;
	/** Reserved, zero */
	uint64_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_hdr) == 32, "upcie_ipc_hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, msg_id) == 0, "upcie_ipc_hdr.msg_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, op) == 2, "upcie_ipc_hdr.op")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, nbytes) == 4, "upcie_ipc_hdr.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, flags) == 8, "upcie_ipc_hdr.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, error) == 12, "upcie_ipc_hdr.error")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, dev_index) == 16, "upcie_ipc_hdr.dev_index")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, nfds) == 20, "upcie_ipc_hdr.nfds")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_hdr, _rsvd) == 24, "upcie_ipc_hdr._rsvd")

/** Command: the client asks to be an observer; reply: the connection is one */
#define UPCIE_IPC_VERSION_FLAG_OBSERVER 0x1U

/**
 * UPCIE_IPC_OP_VERSION: the version and the limits each end accepts
 */
struct upcie_ipc_version {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command and reply: UPCIE_IPC_VERSION_MAJOR */
	uint16_t major;
	/** Command: the sender's; reply: the one both use */
	uint16_t minor;
	/** Command and reply: the longest message the sender accepts */
	uint32_t msg_nbytes_max;
	/** Command and reply: the most descriptors the sender accepts */
	uint32_t fds_max;
	/** Command and reply: UPCIE_IPC_VERSION_FLAG_* */
	uint32_t flags;
	/** Reply: the IOMMU page sizes, a bit per size; 0 lists none */
	uint64_t pgsizes;
	/** Reply: the domain and its version, as in "nvme 1" */
	char domain_name[UPCIE_IPC_DOMAIN_NAME_NBYTES];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_version) == 120, "upcie_ipc_version")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, hdr) == 0, "upcie_ipc_version.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, major) == 32, "upcie_ipc_version.major")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, minor) == 34, "upcie_ipc_version.minor")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, msg_nbytes_max) == 36, "upcie_ipc_version.msg_nbytes_max")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, fds_max) == 40, "upcie_ipc_version.fds_max")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, flags) == 44, "upcie_ipc_version.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, pgsizes) == 48, "upcie_ipc_version.pgsizes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_version, domain_name) == 56, "upcie_ipc_version.domain_name")

/**
 * The layout of struct vfio_device_info of <linux/vfio.h>
 *
 * A client in any language reads it without the Linux headers; upcie_ipc.h
 * asserts that the two layouts are the same.
 */
struct upcie_ipc_vfio_device_info {
	/**
	 * Command: the room the requester has; reply: the room the information
	 * needs
	 */
	uint32_t argsz;
	/** Reply: VFIO_DEVICE_FLAGS_*, the kernel's bits only */
	uint32_t flags;
	/** Reply: regions of the device */
	uint32_t num_regions;
	/** Reply: interrupt indexes of the device */
	uint32_t num_irqs;
	/**
	 * Reply: offset of the first capability from the start of this, 0
	 * without one
	 */
	uint32_t cap_offset;
	/** Reserved, zero */
	uint32_t pad;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_vfio_device_info) == 24, "upcie_ipc_vfio_device_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, argsz) == 0, "upcie_ipc_vfio_device_info.argsz")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, flags) == 4, "upcie_ipc_vfio_device_info.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, num_regions) == 8, "upcie_ipc_vfio_device_info.num_regions")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, num_irqs) == 12, "upcie_ipc_vfio_device_info.num_irqs")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, cap_offset) == 16, "upcie_ipc_vfio_device_info.cap_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_device_info, pad) == 20, "upcie_ipc_vfio_device_info.pad")

/**
 * UPCIE_IPC_OP_DEVICE_GET_INFO: as VFIO_DEVICE_GET_INFO
 */
struct upcie_ipc_device_info {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: argsz; reply: all of it */
	struct upcie_ipc_vfio_device_info info;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_device_info) == 56, "upcie_ipc_device_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_info, hdr) == 0, "upcie_ipc_device_info.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_info, info) == 32, "upcie_ipc_device_info.info")

/**
 * The layout of struct vfio_info_cap_header of <linux/vfio.h>, which starts
 * each capability of a device's or a region's information
 */
struct upcie_ipc_info_cap_hdr {
	/** What the capability is; from UPCIE_IPC_INFO_CAP_ID_BASE, the protocol's */
	uint16_t id;
	/** The version of its layout */
	uint16_t version;
	/** Offset of the next capability from the start of the information, 0 for none */
	uint32_t next;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_info_cap_hdr) == 8, "upcie_ipc_info_cap_hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_info_cap_hdr, version) == 2, "upcie_ipc_info_cap_hdr.version")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_info_cap_hdr, next) == 4, "upcie_ipc_info_cap_hdr.next")

/** The first capability ID of the protocol's; those below are the kernel's */
#define UPCIE_IPC_INFO_CAP_ID_BASE 0x8000
/** A device's properties: struct upcie_ipc_device_props */
#define UPCIE_IPC_DEVICE_INFO_CAP_PROPS 0x8000
/** The domain's properties of a device; its version is the domain's major version */
#define UPCIE_IPC_DEVICE_INFO_CAP_DOMAIN 0x8001
/** The version of struct upcie_ipc_device_props */
#define UPCIE_IPC_DEVICE_PROPS_VERSION 1

/**
 * UPCIE_IPC_DEVICE_INFO_CAP_PROPS: what a device is, whatever its domain
 *
 * A field the server does not know is zero, a string empty.
 */
struct upcie_ipc_device_props {
	/** id UPCIE_IPC_DEVICE_INFO_CAP_PROPS, version UPCIE_IPC_DEVICE_PROPS_VERSION */
	struct upcie_ipc_info_cap_hdr hdr;
	/** PCI Vendor ID */
	uint16_t vendor_id;
	/** PCI Device ID */
	uint16_t device_id;
	/** PCI Subsystem Vendor ID */
	uint16_t subsystem_vendor_id;
	/** PCI Subsystem ID */
	uint16_t subsystem_id;
	/** PCI Class Code: base class, sub-class and programming interface, in bits 23:0 */
	uint32_t class_code;
	/** PCI Revision ID */
	uint8_t revision;
	/** Reserved, zero */
	uint8_t _rsvd[3];
	/** The NUMA node the device is attached to, -1 when not known */
	int32_t numa_node;
	/** Reserved, zero */
	uint32_t _rsvd2;
	/** The device, as the server's driver names it */
	char name[64];
	/** The driver the server runs the device with */
	char driver[32];
	/** The firmware the device runs, by the version the driver read */
	char firmware[128];
	/** Bytes of memory on the device that clients may be given */
	uint64_t mem_nbytes;
	/** Of those, the bytes free when the server replied */
	uint64_t mem_free_nbytes;
	/** Device memory is given in multiples of this */
	uint64_t mem_granule_nbytes;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_device_props) == 280, "upcie_ipc_device_props")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, vendor_id) == 8, "upcie_ipc_device_props.vendor_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, subsystem_id) == 14, "upcie_ipc_device_props.subsystem_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, class_code) == 16, "upcie_ipc_device_props.class_code")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, revision) == 20, "upcie_ipc_device_props.revision")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, numa_node) == 24, "upcie_ipc_device_props.numa_node")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, name) == 32, "upcie_ipc_device_props.name")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, driver) == 96, "upcie_ipc_device_props.driver")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, firmware) == 128, "upcie_ipc_device_props.firmware")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, mem_nbytes) == 256, "upcie_ipc_device_props.mem_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, mem_free_nbytes) == 264, "upcie_ipc_device_props.mem_free_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_props, mem_granule_nbytes) == 272, "upcie_ipc_device_props.mem_granule_nbytes")

/**
 * The layout of struct vfio_region_info of <linux/vfio.h>
 *
 * A client in any language reads it without the Linux headers; upcie_ipc.h
 * asserts that the two layouts are the same.
 */
struct upcie_ipc_vfio_region_info {
	/**
	 * Command: the room the requester has; reply: the room the information
	 * needs
	 */
	uint32_t argsz;
	/** Reply: VFIO_REGION_INFO_FLAG_*, the kernel's bits only */
	uint32_t flags;
	/** Command: the region, as VFIO_PCI_BAR0_REGION_INDEX */
	uint32_t index;
	/**
	 * Reply: offset of the first capability from the start of this, 0
	 * without one
	 */
	uint32_t cap_offset;
	/** Reply: size of the region */
	uint64_t size;
	/**
	 * Reply: where the region starts in the descriptor the reply carries
	 */
	uint64_t offset;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_vfio_region_info) == 32, "upcie_ipc_vfio_region_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, argsz) == 0, "upcie_ipc_vfio_region_info.argsz")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, flags) == 4, "upcie_ipc_vfio_region_info.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, index) == 8, "upcie_ipc_vfio_region_info.index")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, cap_offset) == 12, "upcie_ipc_vfio_region_info.cap_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, size) == 16, "upcie_ipc_vfio_region_info.size")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_vfio_region_info, offset) == 24, "upcie_ipc_vfio_region_info.offset")

/**
 * UPCIE_IPC_OP_DEVICE_GET_REGION_INFO: as VFIO_DEVICE_GET_REGION_INFO
 */
struct upcie_ipc_region_info {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: argsz and index; reply: all of it */
	struct upcie_ipc_vfio_region_info info;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_region_info) == 64, "upcie_ipc_region_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_info, hdr) == 0, "upcie_ipc_region_info.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_info, info) == 32, "upcie_ipc_region_info.info")

/**
 * UPCIE_IPC_OP_DEVICE_REGION_EXPORT: a range of a region of the device, as a dma-buf
 *
 * The reply carries the dma-buf as its one descriptor.
 */
struct upcie_ipc_region_export {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** The region, by its vfio region index */
	uint32_t index;
	/** None defined; zero */
	uint32_t flags;
	/** The range's offset in the region */
	uint64_t offset;
	/** The range's length in bytes */
	uint64_t nbytes;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_region_export) == 56, "upcie_ipc_region_export")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_export, index) == 32, "upcie_ipc_region_export.index")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_export, flags) == 36, "upcie_ipc_region_export.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_export, offset) == 40, "upcie_ipc_region_export.offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_region_export, nbytes) == 48, "upcie_ipc_region_export.nbytes")

/**
 * What an address space is
 */
enum upcie_ipc_aspace_kind {
	/** No IOMMU; devices take physical addresses */
	UPCIE_IPC_ASPACE_KIND_NONE = 1,
	/** An IOAS of an iommufd */
	UPCIE_IPC_ASPACE_KIND_IOMMUFD = 2,
	/** A vfio type1 container */
	UPCIE_IPC_ASPACE_KIND_TYPE1 = 3,
	/**
	 * A device's own addresses, as a GPU's virtual addresses of a context
	 * or those of a device emulated in software; the server's domain enters
	 * memory in it
	 */
	UPCIE_IPC_ASPACE_KIND_DEVICE = 4,
};

/**
 * How IOVAs are chosen in an address space
 */
enum upcie_ipc_iova_policy {
	/** The physical address; no IOMMU */
	UPCIE_IPC_IOVA_POLICY_PHYS = 1,
	/** Equal to the address in the process that maps it */
	UPCIE_IPC_IOVA_POLICY_VA = 2,
	/** Chosen by the server */
	UPCIE_IPC_IOVA_POLICY_ALLOC = 3,
};

/** The device may read it */
#define UPCIE_IPC_DMA_MAP_FLAG_READ 0x1U
/** The device may write it */
#define UPCIE_IPC_DMA_MAP_FLAG_WRITE 0x2U
/** The descriptor is a dma-buf, not a memfd */
#define UPCIE_IPC_DMA_MAP_FLAG_DMABUF 0x4U
/** The server chooses the IOVA, under any policy */
#define UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA 0x8U
/** In desc_offset: the IOVA is all a client needs */
#define UPCIE_IPC_DMA_MAP_NO_DESC 0xFFFFFFFFFFFFFFFFULL

/**
 * UPCIE_IPC_OP_DMA_MAP: make memory passed as a descriptor reachable
 */
struct upcie_ipc_dma_map {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: sizeof(struct upcie_ipc_dma_map) - sizeof(hdr) */
	uint32_t argsz;
	/** Command: UPCIE_IPC_DMA_MAP_FLAG_* */
	uint32_t flags;
	/** Command: where in the descriptor the memory starts */
	uint64_t offset;
	/** Command or reply: the IOVA, as above */
	uint64_t address;
	/** Command: how much */
	uint64_t size;
	/** Reply: its description in the heap, or UPCIE_IPC_DMA_MAP_NO_DESC */
	uint64_t desc_offset;
	/** Command: the granule, a power of two, which a dma-buf does not say; zero for none */
	uint32_t page_size;
	/** Reserved, zero */
	uint32_t _rsvd;
	/** Reply: the mapping's region handle */
	uint64_t region;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_dma_map) == 88, "upcie_ipc_dma_map")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, hdr) == 0, "upcie_ipc_dma_map.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, argsz) == 32, "upcie_ipc_dma_map.argsz")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, flags) == 36, "upcie_ipc_dma_map.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, offset) == 40, "upcie_ipc_dma_map.offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, address) == 48, "upcie_ipc_dma_map.address")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, size) == 56, "upcie_ipc_dma_map.size")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, desc_offset) == 64, "upcie_ipc_dma_map.desc_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, page_size) == 72, "upcie_ipc_dma_map.page_size")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, _rsvd) == 76, "upcie_ipc_dma_map._rsvd")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_map, region) == 80, "upcie_ipc_dma_map.region")

/**
 * UPCIE_IPC_OP_DMA_UNMAP: remove a mapping made by UPCIE_IPC_OP_DMA_MAP
 */
struct upcie_ipc_dma_unmap {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: sizeof(struct upcie_ipc_dma_unmap) - sizeof(hdr) */
	uint32_t argsz;
	/** Command: none defined */
	uint32_t flags;
	/** Command: the mapping's region handle */
	uint64_t region;
	/** Reserved, zero */
	uint64_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_dma_unmap) == 56, "upcie_ipc_dma_unmap")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_unmap, hdr) == 0, "upcie_ipc_dma_unmap.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_unmap, argsz) == 32, "upcie_ipc_dma_unmap.argsz")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_unmap, flags) == 36, "upcie_ipc_dma_unmap.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_unmap, region) == 40, "upcie_ipc_dma_unmap.region")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_dma_unmap, _rsvd) == 48, "upcie_ipc_dma_unmap._rsvd")

/**
 * How a client uses a device it attached to
 */
enum upcie_ipc_arrangement {
	/**
	 * The server delegates the device's data path: it may pass the device's
	 * regions, the address space and the heap, and the client submits to
	 * the device itself
	 */
	UPCIE_IPC_ARRANGEMENT_DELEGATED = 1,
	/** The client reaches the device only through channels and domain messages */
	UPCIE_IPC_ARRANGEMENT_MEDIATED = 2,
};

/**
 * UPCIE_IPC_OP_ATTACH: the address space and the heap a client uses with a
 * device
 */
struct upcie_ipc_attach {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Reply: size of the heap, 0 when none is passed */
	uint64_t heap_nbytes;
	/** Reply: offset of the heap's description in the heap */
	uint64_t heap_desc_offset;
	/** Reply: the IOAS, with UPCIE_IPC_ASPACE_KIND_IOMMUFD */
	uint32_t ioas_id;
	/** Reply: an enum upcie_ipc_aspace_kind */
	uint8_t aspace_kind;
	/** Reply: an enum upcie_ipc_iova_policy */
	uint8_t iova_policy;
	/** Reply: 1 when the address space's descriptor is passed */
	uint8_t aspace_fd;
	/**
	 * Command: the enum upcie_ipc_arrangement the client asks for, or 0 for
	 * the server's choice; reply: the one it has
	 */
	uint8_t arrangement;
	/** Reply: the device, for the client to check */
	char bdf[16];
	/** Reply: the address space, an index as in the status */
	uint8_t aspace;
	/** Reserved, zero */
	uint8_t _rsvd[7];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_attach) == 80, "upcie_ipc_attach")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, hdr) == 0, "upcie_ipc_attach.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, heap_nbytes) == 32, "upcie_ipc_attach.heap_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, heap_desc_offset) == 40, "upcie_ipc_attach.heap_desc_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, ioas_id) == 48, "upcie_ipc_attach.ioas_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, aspace_kind) == 52, "upcie_ipc_attach.aspace_kind")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, iova_policy) == 53, "upcie_ipc_attach.iova_policy")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, aspace_fd) == 54, "upcie_ipc_attach.aspace_fd")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, arrangement) == 55, "upcie_ipc_attach.arrangement")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, bdf) == 56, "upcie_ipc_attach.bdf")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, aspace) == 72, "upcie_ipc_attach.aspace")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_attach, _rsvd) == 73, "upcie_ipc_attach._rsvd")

/** In a UPCIE_IPC_OP_DEVICE_EVENT: a device was added at hdr.dev_index */
#define UPCIE_IPC_DEVICE_EVENT_ADDED 1U
/** In a UPCIE_IPC_OP_DEVICE_EVENT: the device at hdr.dev_index was removed */
#define UPCIE_IPC_DEVICE_EVENT_REMOVED 2U
/** In a UPCIE_IPC_OP_DEVICE_EVENT: the device at hdr.dev_index failed */
#define UPCIE_IPC_DEVICE_EVENT_FAILED 3U

/**
 * UPCIE_IPC_OP_DEVICE_EVENT: a notice that the device hdr.dev_index names was
 * added, removed or failed
 */
struct upcie_ipc_device_event {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** UPCIE_IPC_DEVICE_EVENT_* */
	uint32_t event;
	/** Reserved, zero */
	uint32_t _rsvd;
	/** The device, as the status lists it */
	char bdf[16];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_device_event) == 56, "upcie_ipc_device_event")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_event, event) == 32, "upcie_ipc_device_event.event")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_event, _rsvd) == 36, "upcie_ipc_device_event._rsvd")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_device_event, bdf) == 40, "upcie_ipc_device_event.bdf")

/**
 * UPCIE_IPC_OP_HEAP_ALLOC and UPCIE_IPC_OP_HEAP_FREE: memory from the server's
 * heap
 */
struct upcie_ipc_heap_alloc {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: how much is wanted */
	uint64_t nbytes;
	/** Command: alignment of the start, 0 for the heap's default */
	uint64_t align;
	/** Reply, and the command when freeing: offset in the heap */
	uint64_t offset;
	/** Reply: the allocation's region handle */
	uint64_t region;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_heap_alloc) == 64, "upcie_ipc_heap_alloc")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_heap_alloc, hdr) == 0, "upcie_ipc_heap_alloc.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_heap_alloc, nbytes) == 32, "upcie_ipc_heap_alloc.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_heap_alloc, align) == 40, "upcie_ipc_heap_alloc.align")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_heap_alloc, offset) == 48, "upcie_ipc_heap_alloc.offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_heap_alloc, region) == 56, "upcie_ipc_heap_alloc.region")

/**
 * What a mapping maps, in a UPCIE_IPC_OP_MAP_REPORT and in the status
 */
enum upcie_ipc_map_kind {
	/** The server's heap */
	UPCIE_IPC_MAP_KIND_HEAP = 1,
	/** Host memory a client mapped itself */
	UPCIE_IPC_MAP_KIND_HOST = 2,
	/** Host memory mapped by UPCIE_IPC_OP_DMA_MAP */
	UPCIE_IPC_MAP_KIND_HOST_FD = 3,
	/** A dma-buf mapped by UPCIE_IPC_OP_DMA_MAP */
	UPCIE_IPC_MAP_KIND_DMABUF = 4,
	/** An exported range of a BAR */
	UPCIE_IPC_MAP_KIND_BAR = 5,
	/** Memory of the server's, which its domain entered for the client */
	UPCIE_IPC_MAP_KIND_DOMAIN = 6,
	/** Entries in the per-kind counts of a client */
	UPCIE_IPC_MAP_KIND_COUNT = 7,
};

/**
 * UPCIE_IPC_OP_MAP_REPORT: a mapping a client made itself, or its removal
 */
struct upcie_ipc_map_report {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: where the device reaches it */
	uint64_t iova;
	/** Command: how much */
	uint64_t nbytes;
	/** Command: for a dma-buf, st_dev of its descriptor; 0 otherwise */
	uint64_t st_dev;
	/** Command: for a dma-buf, st_ino of its descriptor; 0 otherwise */
	uint64_t st_ino;
	/** Command: an enum upcie_ipc_map_kind */
	uint32_t kind;
	/** Command: 0 when made, 1 for the server to unmap and forget it */
	uint32_t removed;
	/**
	 * Command: UPCIE_IPC_DMA_MAP_FLAG_READ and _WRITE, the access the region
	 * allows; 0 for both
	 */
	uint32_t flags;
	/**
	 * Command: the physical addresses after the structure, one per page of
	 * page_nbytes, for memory in an address space without an IOMMU; 0 for a
	 * mapping at iova
	 */
	uint32_t npages;
	/** Command: with npages, the bytes each address covers, a power of two */
	uint64_t page_nbytes;
	/** Reply: the mapping's region handle; 0 for a removal */
	uint64_t region;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_map_report) == 96, "upcie_ipc_map_report")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, hdr) == 0, "upcie_ipc_map_report.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, iova) == 32, "upcie_ipc_map_report.iova")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, nbytes) == 40, "upcie_ipc_map_report.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, st_dev) == 48, "upcie_ipc_map_report.st_dev")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, st_ino) == 56, "upcie_ipc_map_report.st_ino")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, kind) == 64, "upcie_ipc_map_report.kind")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, removed) == 68, "upcie_ipc_map_report.removed")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, flags) == 72, "upcie_ipc_map_report.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, npages) == 76, "upcie_ipc_map_report.npages")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, page_nbytes) == 80, "upcie_ipc_map_report.page_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_map_report, region) == 88, "upcie_ipc_map_report.region")

/** The server holds more mappings than listed */
#define UPCIE_IPC_STATUS_FLAG_MAPS_CUT 0x1U

/** The server holds more clients than listed */
#define UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT 0x2U

/**
 * UPCIE_IPC_OP_STATUS: what the server holds, after the header of the reply
 *
 * The entries follow at hdr_nbytes: ndevs devices, naspaces address spaces,
 * nmaps mappings and nclients clients, in that order, each of the length given
 * here. A later version appends fields to an entry and to this structure, so a
 * reader steps by the lengths given rather than by the sizes it was built with.
 * The domain's blob follows the entries, at nbytes.
 */
struct upcie_ipc_status {
	/** This header and the entries */
	uint32_t nbytes;
	/** The domain's blob, after the entries */
	uint32_t domain_nbytes;
	/** This header */
	uint16_t hdr_nbytes;
	/** Each struct upcie_ipc_status_dev */
	uint16_t dev_nbytes;
	/** Each struct upcie_ipc_status_aspace */
	uint16_t aspace_nbytes;
	/** Each struct upcie_ipc_status_map */
	uint16_t map_nbytes;
	/** Each struct upcie_ipc_status_client */
	uint16_t client_nbytes;
	/** Device entries */
	uint16_t ndevs;
	/** Address-space entries */
	uint16_t naspaces;
	/** Mapping entries */
	uint16_t nmaps;
	/** Client entries */
	uint16_t nclients;
	/** UPCIE_IPC_STATUS_FLAG_* */
	uint16_t flags;
	/** The server's */
	int32_t pid;
	/** When the server started, in seconds since the epoch */
	uint64_t started_s;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status) == 40, "upcie_ipc_status")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, nbytes) == 0, "upcie_ipc_status.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, domain_nbytes) == 4, "upcie_ipc_status.domain_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, hdr_nbytes) == 8, "upcie_ipc_status.hdr_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, dev_nbytes) == 10, "upcie_ipc_status.dev_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, aspace_nbytes) == 12, "upcie_ipc_status.aspace_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, map_nbytes) == 14, "upcie_ipc_status.map_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, client_nbytes) == 16, "upcie_ipc_status.client_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, ndevs) == 18, "upcie_ipc_status.ndevs")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, naspaces) == 20, "upcie_ipc_status.naspaces")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, nmaps) == 22, "upcie_ipc_status.nmaps")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, nclients) == 24, "upcie_ipc_status.nclients")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, flags) == 26, "upcie_ipc_status.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, pid) == 28, "upcie_ipc_status.pid")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status, started_s) == 32, "upcie_ipc_status.started_s")

/**
 * How a device is bound
 */
enum upcie_ipc_backend {
	/** vfio-pci, through its device file and an iommufd */
	UPCIE_IPC_BACKEND_VFIO_CDEV = 1,
	/** vfio-pci, through its group and a type1 container */
	UPCIE_IPC_BACKEND_VFIO_TYPE1 = 2,
	/** uio_pci_generic, with sysfs for the BARs */
	UPCIE_IPC_BACKEND_UIO = 3,
};

/** BARs of a type 0 function */
#define UPCIE_IPC_STATUS_NBARS 6

/**
 * A BAR of a device the server holds
 */
struct upcie_ipc_status_bar {
	/** Its size, 0 when the BAR is not implemented */
	uint64_t nbytes;
	/** 1 when the server has it mapped */
	uint8_t mapped;
	/** Reserved, zero */
	uint8_t _rsvd[7];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_bar) == 16, "upcie_ipc_status_bar")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_bar, nbytes) == 0, "upcie_ipc_status_bar.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_bar, mapped) == 8, "upcie_ipc_status_bar.mapped")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_bar, _rsvd) == 9, "upcie_ipc_status_bar._rsvd")

/**
 * A device the server holds
 */
struct upcie_ipc_status_dev {
	/** As in "0000:01:00.0" */
	char bdf[16];
	/** From configuration space */
	uint16_t vendor_id;
	/** From configuration space */
	uint16_t device_id;
	/** The command register, as last read */
	uint16_t command;
	/** An enum upcie_ipc_backend */
	uint8_t backend;
	/** Its address space, an index into the status */
	uint8_t aspace;
	/** Its IOMMU group, or -1 without one */
	int32_t iommu_group;
	/** UPCIE_IPC_DEV_FLAG_* */
	uint32_t flags;
	/** BAR0 to BAR5 */
	struct upcie_ipc_status_bar bars[UPCIE_IPC_STATUS_NBARS];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_dev) == 128, "upcie_ipc_status_dev")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, bdf) == 0, "upcie_ipc_status_dev.bdf")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, vendor_id) == 16, "upcie_ipc_status_dev.vendor_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, device_id) == 18, "upcie_ipc_status_dev.device_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, command) == 20, "upcie_ipc_status_dev.command")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, backend) == 22, "upcie_ipc_status_dev.backend")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, aspace) == 23, "upcie_ipc_status_dev.aspace")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, iommu_group) == 24, "upcie_ipc_status_dev.iommu_group")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, flags) == 28, "upcie_ipc_status_dev.flags")

UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_dev, bars) == 32, "upcie_ipc_status_dev.bars")

/**
 * An address space the server holds
 */
struct upcie_ipc_status_aspace {
	/** An enum upcie_ipc_aspace_kind */
	uint8_t kind;
	/** An enum upcie_ipc_iova_policy */
	uint8_t iova_policy;
	/** Devices attached to it */
	uint16_t ndevs;
	/** The IOAS, with UPCIE_IPC_ASPACE_KIND_IOMMUFD */
	uint32_t ioas_id;
	/** The heap in it, 0 without one */
	uint64_t heap_nbytes;
	/** Of that, bytes allocated */
	uint64_t heap_used;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_aspace) == 24, "upcie_ipc_status_aspace")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, kind) == 0, "upcie_ipc_status_aspace.kind")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, iova_policy) == 1, "upcie_ipc_status_aspace.iova_policy")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, ndevs) == 2, "upcie_ipc_status_aspace.ndevs")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, ioas_id) == 4, "upcie_ipc_status_aspace.ioas_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, heap_nbytes) == 8, "upcie_ipc_status_aspace.heap_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_aspace, heap_used) == 16, "upcie_ipc_status_aspace.heap_used")

/**
 * A mapping in an address space
 */
struct upcie_ipc_status_map {
	/** Where the device reaches it */
	uint64_t iova;
	/** How much */
	uint64_t nbytes;
	/** For a dma-buf, st_dev of its descriptor; 0 otherwise */
	uint64_t st_dev;
	/** For a dma-buf, st_ino of its descriptor; 0 otherwise */
	uint64_t st_ino;
	/** The owning client's id, 0 for the server */
	uint32_t client;
	/** An enum upcie_ipc_map_kind */
	uint8_t kind;
	/** The address space, an index into the status */
	uint8_t aspace;
	/** Reserved, zero */
	uint16_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_map) == 40, "upcie_ipc_status_map")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, iova) == 0, "upcie_ipc_status_map.iova")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, nbytes) == 8, "upcie_ipc_status_map.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, st_dev) == 16, "upcie_ipc_status_map.st_dev")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, st_ino) == 24, "upcie_ipc_status_map.st_ino")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, client) == 32, "upcie_ipc_status_map.client")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, kind) == 36, "upcie_ipc_status_map.kind")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, aspace) == 37, "upcie_ipc_status_map.aspace")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_map, _rsvd) == 38, "upcie_ipc_status_map._rsvd")

/** In a device's flags: the server stopped its DMA, and it takes no attachment until a reset */
#define UPCIE_IPC_DEV_FLAG_FAILED 0x1U
/**
 * In a device's flags: no device is at this index; it was removed, and a
 * client attached to it still holds the index until it detaches
 */
#define UPCIE_IPC_DEV_FLAG_REMOVED 0x2U
/** In a client's flags: the client is an observer */
#define UPCIE_IPC_CLIENT_FLAG_OBSERVER 0x1U
/** The server withheld the client's pid, uid and comm, and its mappings' addresses */
#define UPCIE_IPC_CLIENT_FLAG_REDACTED 0x2U
/** The uid of a client whose entry the server redacted */
#define UPCIE_IPC_STATUS_UID_REDACTED 0xffffffffU

/**
 * A client connected to the server
 */
struct upcie_ipc_status_client {
	/** The server's name for it, from 1 */
	uint32_t id;
	/** From SO_PEERCRED */
	int32_t pid;
	/** From SO_PEERCRED */
	uint32_t uid;
	/** UPCIE_IPC_CLIENT_FLAG_* */
	uint32_t flags;
	/** Its command name, as the kernel reports it in comm */
	char comm[16];
	/** When it connected, in seconds since the epoch */
	uint64_t connected_s;
	/** The devices it attached to, a bit per device index */
	uint64_t devs;
	/** Its mappings, by enum upcie_ipc_map_kind */
	uint32_t nmaps[UPCIE_IPC_MAP_KIND_COUNT];
	/** Reserved, zero */
	uint32_t _rsvd;
	/** Their bytes, by enum upcie_ipc_map_kind */
	uint64_t map_nbytes[UPCIE_IPC_MAP_KIND_COUNT];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_client) == 136, "upcie_ipc_status_client")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, id) == 0, "upcie_ipc_status_client.id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, pid) == 4, "upcie_ipc_status_client.pid")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, uid) == 8, "upcie_ipc_status_client.uid")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, flags) == 12, "upcie_ipc_status_client.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, comm) == 16, "upcie_ipc_status_client.comm")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, connected_s) == 32, "upcie_ipc_status_client.connected_s")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, devs) == 40, "upcie_ipc_status_client.devs")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, nmaps) == 48, "upcie_ipc_status_client.nmaps")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, _rsvd) == 76, "upcie_ipc_status_client._rsvd")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_status_client, map_nbytes) == 80, "upcie_ipc_status_client.map_nbytes")

/**
 * UPCIE_IPC_OP_CHANNEL_CREATE and UPCIE_IPC_OP_CHANNEL_DESTROY: a channel's rings
 */
struct upcie_ipc_channel_info {
	/** The header */
	struct upcie_ipc_hdr hdr;
	/** Command: slots wanted in the submission ring, 0 for the server's choice; reply: slots it has */
	uint32_t sq_nslots;
	/** Command and reply: likewise for the completion ring */
	uint32_t cq_nslots;
	/** Reply: the length of a slot of the submission ring */
	uint32_t sq_slot_nbytes;
	/** Reply: the length of a slot of the completion ring, which a completion takes */
	uint32_t cq_slot_nbytes;
	/** Reply, and the command of DESTROY: the server's name for the channel, from 1 */
	uint32_t channel_id;
	/** Reply: UPCIE_IPC_CHANNEL_FLAG_*; zero in a command */
	uint32_t flags;
	/** Reply: the most slots a request may take, from 1 to sq_nslots; zero in a command */
	uint32_t sq_entry_slots_max;
	/** Reserved, zero */
	uint32_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_channel_info) == 64, "upcie_ipc_channel_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, hdr) == 0, "upcie_ipc_channel_info.hdr")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, sq_nslots) == 32, "upcie_ipc_channel_info.sq_nslots")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, cq_nslots) == 36, "upcie_ipc_channel_info.cq_nslots")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, sq_slot_nbytes) == 40, "upcie_ipc_channel_info.sq_slot_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, cq_slot_nbytes) == 44, "upcie_ipc_channel_info.cq_slot_nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, channel_id) == 48, "upcie_ipc_channel_info.channel_id")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, flags) == 52, "upcie_ipc_channel_info.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, sq_entry_slots_max) == 56, "upcie_ipc_channel_info.sq_entry_slots_max")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_channel_info, _rsvd) == 60, "upcie_ipc_channel_info._rsvd")

/** In the reply's flags: the server places the channel's completions in the order of their requests */
#define UPCIE_IPC_CHANNEL_FLAG_IN_ORDER 0x1U

/** The shortest slot of either ring of a channel: a request's header, or a completion */
#define UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN 16

/**
 * Memory a request names: a range of a region
 */
struct upcie_ipc_ring_buf {
	/** The region handle, as section 11 of the specification describes */
	uint64_t region;
	/** Where in the region the range starts */
	uint64_t offset;
	/** How long it is */
	uint64_t nbytes;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_ring_buf) == 24, "upcie_ipc_ring_buf")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_ring_buf, region) == 0, "upcie_ipc_ring_buf.region")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_ring_buf, offset) == 8, "upcie_ipc_ring_buf.offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ipc_ring_buf, nbytes) == 16, "upcie_ipc_ring_buf.nbytes")

/**
 * Where a channel's completion ring starts in the channel's memory
 *
 * The submission ring starts at 0, its entries after it, and the completion
 * ring at the next multiple of 64 bytes after them, its entries after it.
 */
static inline uint64_t
upcie_ipc_channel_cq_offset(const struct upcie_ipc_channel_info *info)
{
	return (sizeof(struct upcie_ring) +
		(uint64_t)info->sq_nslots * info->sq_slot_nbytes + 63) & ~63ULL;
}

/**
 * The bytes of a channel's memory that its rings take
 *
 * Only for counts and slot lengths that are powers of two, as a client checks
 * them in a reply to UPCIE_IPC_OP_CHANNEL_CREATE: each is then at most 2^31,
 * and the sum stays below 2^64.
 */
static inline uint64_t
upcie_ipc_channel_nbytes(const struct upcie_ipc_channel_info *info)
{
	return upcie_ipc_channel_cq_offset(info) + sizeof(struct upcie_ring) +
	       (uint64_t)info->cq_nslots * info->cq_slot_nbytes;
}

/** The shortest each length in struct upcie_ipc_status may be, its size in version 0.1 */
#define UPCIE_IPC_STATUS_HDR_NBYTES_MIN 40
#define UPCIE_IPC_STATUS_DEV_NBYTES_MIN 128
#define UPCIE_IPC_STATUS_ASPACE_NBYTES_MIN 24
#define UPCIE_IPC_STATUS_MAP_NBYTES_MIN 40
#define UPCIE_IPC_STATUS_CLIENT_NBYTES_MIN 136

/**
 * The parts of a status, for upcie_ipc_status_entry()
 */
enum upcie_ipc_status_part {
	/** The devices */
	UPCIE_IPC_STATUS_PART_DEV = 0,
	/** The address spaces */
	UPCIE_IPC_STATUS_PART_ASPACE = 1,
	/** The mappings */
	UPCIE_IPC_STATUS_PART_MAP = 2,
	/** The clients */
	UPCIE_IPC_STATUS_PART_CLIENT = 3,
};

/**
 * Whether an observer may send an operation
 *
 * The switch names every operation and has no default, so -Wswitch warns
 * when an operation is added without a case here, and the compiler rejects
 * a duplicate case when two operations share a value.
 */
static inline int
upcie_ipc_op_observable(uint32_t op)
{
	switch ((enum upcie_ipc_op)op) {
	case UPCIE_IPC_OP_VERSION:
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
	case UPCIE_IPC_OP_STATUS:
		return 1;
	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO:
	case UPCIE_IPC_OP_DEVICE_RESET:
	case UPCIE_IPC_OP_DMA_MAP:
	case UPCIE_IPC_OP_DMA_UNMAP:
	case UPCIE_IPC_OP_ATTACH:
	case UPCIE_IPC_OP_HEAP_ALLOC:
	case UPCIE_IPC_OP_HEAP_FREE:
	case UPCIE_IPC_OP_MAP_REPORT:
	case UPCIE_IPC_OP_DOMAIN:
	case UPCIE_IPC_OP_CHANNEL_CREATE:
	case UPCIE_IPC_OP_CHANNEL_DESTROY:
	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT:
	case UPCIE_IPC_OP_DETACH:
	case UPCIE_IPC_OP_DEVICE_EVENT:
		return 0;
	}
	return 0;
}

/**
 * The length of an operation's command, its header included
 *
 * The switch names every operation and has no default, as in
 * upcie_ipc_op_observable().
 *
 * @return The length, or 0 for an operation the protocol does not define
 */
static inline uint32_t
upcie_ipc_op_cmd_nbytes(uint32_t op)
{
	switch ((enum upcie_ipc_op)op) {
	case UPCIE_IPC_OP_VERSION:
		return sizeof(struct upcie_ipc_version);
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
		return sizeof(struct upcie_ipc_device_info);
	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO:
		return sizeof(struct upcie_ipc_region_info);
	case UPCIE_IPC_OP_DEVICE_RESET:
		return sizeof(struct upcie_ipc_hdr);
	case UPCIE_IPC_OP_DMA_MAP:
		return sizeof(struct upcie_ipc_dma_map);
	case UPCIE_IPC_OP_DMA_UNMAP:
		return sizeof(struct upcie_ipc_dma_unmap);
	case UPCIE_IPC_OP_ATTACH:
		return sizeof(struct upcie_ipc_attach);
	case UPCIE_IPC_OP_HEAP_ALLOC:
		return sizeof(struct upcie_ipc_heap_alloc);
	case UPCIE_IPC_OP_HEAP_FREE:
		return sizeof(struct upcie_ipc_heap_alloc);
	case UPCIE_IPC_OP_MAP_REPORT:
		return sizeof(struct upcie_ipc_map_report);
	case UPCIE_IPC_OP_STATUS:
		return sizeof(struct upcie_ipc_hdr);
	case UPCIE_IPC_OP_DOMAIN:
		return sizeof(struct upcie_ipc_hdr);
	case UPCIE_IPC_OP_CHANNEL_CREATE:
	case UPCIE_IPC_OP_CHANNEL_DESTROY:
		return sizeof(struct upcie_ipc_channel_info);
	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT:
		return sizeof(struct upcie_ipc_region_export);
	case UPCIE_IPC_OP_DETACH:
		return sizeof(struct upcie_ipc_hdr);
	case UPCIE_IPC_OP_DEVICE_EVENT:
		return sizeof(struct upcie_ipc_device_event);
	}
	return 0;
}

/**
 * The least length of an operation's successful reply, its header included
 *
 * A reply of the header alone carries no payload; the replies of
 * UPCIE_IPC_OP_STATUS and UPCIE_IPC_OP_DOMAIN are as long as their content.
 *
 * @return The length, or 0 for an operation the protocol does not define
 */
static inline uint32_t
upcie_ipc_op_reply_nbytes(uint32_t op)
{
	switch ((enum upcie_ipc_op)op) {
	case UPCIE_IPC_OP_VERSION:
		return sizeof(struct upcie_ipc_version);
	case UPCIE_IPC_OP_DEVICE_GET_INFO:
		return sizeof(struct upcie_ipc_device_info);
	case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO:
		return sizeof(struct upcie_ipc_region_info);
	case UPCIE_IPC_OP_DMA_MAP:
		return sizeof(struct upcie_ipc_dma_map);
	case UPCIE_IPC_OP_ATTACH:
		return sizeof(struct upcie_ipc_attach);
	case UPCIE_IPC_OP_HEAP_ALLOC:
		return sizeof(struct upcie_ipc_heap_alloc);
	case UPCIE_IPC_OP_CHANNEL_CREATE:
		return sizeof(struct upcie_ipc_channel_info);
	case UPCIE_IPC_OP_DEVICE_REGION_EXPORT:
		return sizeof(struct upcie_ipc_region_export);
	case UPCIE_IPC_OP_MAP_REPORT:
		return sizeof(struct upcie_ipc_map_report);
	case UPCIE_IPC_OP_DEVICE_RESET:
	case UPCIE_IPC_OP_DMA_UNMAP:
	case UPCIE_IPC_OP_HEAP_FREE:
	case UPCIE_IPC_OP_STATUS:
	case UPCIE_IPC_OP_DOMAIN:
	case UPCIE_IPC_OP_CHANNEL_DESTROY:
	case UPCIE_IPC_OP_DETACH:
		return sizeof(struct upcie_ipc_hdr);
	case UPCIE_IPC_OP_DEVICE_EVENT:
		return 0;
	}
	return 0;
}

// clang-format on

#endif /* __UPCIE_IPC_MSG_H */
