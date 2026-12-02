// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The protocol between a client and a device server
 *
 * Messages travel on a SOCK_SEQPACKET unix socket, one message per packet, so
 * a message and the descriptors it carries arrive together or not at all.
 * Every message starts with struct upcie_ipc_hdr, whose nbytes gives the
 * length of the whole message.
 *
 * The shape follows vfio-user, the protocol by which QEMU talks to a device
 * emulated in another process: the header's message id, type and error flag,
 * the version negotiation, the device and region messages with the
 * structures of <linux/vfio.h> as their payloads, and DMA_MAP and DMA_UNMAP.
 * It is not vfio-user. In vfio-user the server emulates a device for one
 * client, which owns the memory and the IOMMU. Here the server holds physical
 * devices and the IOMMU's address space, and serves several clients, so the
 * protocol adds a device index to the header, the heap, the reports of
 * mappings a client made itself, the status, and the domain's messages.
 *
 * A client sends UPCIE_IPC_OP_VERSION first. It settles the version, the
 * longest message and the most descriptors either end may send, and names the
 * server's domain. Until then a message is at most UPCIE_IPC_MSG_NBYTES_BASE
 * long, since a receiver sizes its buffer before recvmsg() and a longer
 * message arrives cut short.
 *
 * Fields are in the host's byte order, since both ends run on one host. An
 * operation number, once released, is never given to another operation.
 *
 * A reply has UPCIE_IPC_HDR_TYPE_REPLY and the msg_id of its command, and a
 * server answers a connection's commands in the order they came. A failed
 * command is answered with UPCIE_IPC_HDR_FLAG_ERROR and a positive errno in
 * error, and carries a payload only where its operation says so.
 *
 * A server sends a client a command of its own, a notice, only with
 * UPCIE_IPC_HDR_FLAG_NO_REPLY, so a client waiting for a reply can handle it
 * and wait on. A server never waits for a client's answer on the connection,
 * since both ends would then wait for each other. A client's commands always
 * want a reply, since one without a reply loses its error.
 *
 * A payload whose size can grow, such as region information with its
 * capabilities, starts with argsz. A requester sets argsz to the room it has;
 * when the payload does not fit, the reply carries the argsz it needs and no
 * capabilities, and the requester asks again, which only a command that
 * changes nothing may need. Both ends size such a payload by argsz, not by
 * sizeof, and take one longer than they know. The flags fields of the
 * structures of <linux/vfio.h> hold the kernel's bits only.
 *
 * The protocol defines no device domain. A server serves one domain, names it
 * in its reply to UPCIE_IPC_OP_VERSION, and receives the domain's messages in
 * UPCIE_IPC_OP_DOMAIN, whose payload only the domain reads.
 *
 * This protocol is separate from that of nvme_cplane.h, on a socket of its
 * own, so a server can serve both while clients move to this one.
 *
 * @file upcie_ipc.h
 * @version 0.13.0
 */

#ifndef __UPCIE_IPC_H
#define __UPCIE_IPC_H

/**
 * Operations of the protocol
 */
enum upcie_ipc_op {
	UPCIE_IPC_OP_VERSION = 1,         ///< Settle version and limits; first on a connection
	UPCIE_IPC_OP_DEVICE_GET_INFO = 2, ///< struct vfio_device_info of a device
	UPCIE_IPC_OP_DEVICE_GET_REGION_INFO = 3, ///< struct vfio_region_info, and its descriptor
	UPCIE_IPC_OP_DEVICE_RESET = 4,           ///< Reset the device
	UPCIE_IPC_OP_DMA_MAP = 5,                ///< Make client memory reachable by the device
	UPCIE_IPC_OP_DMA_UNMAP = 6,              ///< Make it unreachable again
	UPCIE_IPC_OP_ATTACH = 7,                 ///< The address space and the heap of a device
	UPCIE_IPC_OP_HEAP_ALLOC = 8,             ///< DMA memory from the server's heap
	UPCIE_IPC_OP_HEAP_FREE = 9,              ///< Hand that memory back
	UPCIE_IPC_OP_MAP_REPORT = 10, ///< Report a mapping the client made or removed itself
	UPCIE_IPC_OP_STATUS = 11,     ///< What the server holds
	UPCIE_IPC_OP_DOMAIN = 12,     ///< A message of the server's domain
};

#define UPCIE_IPC_MSG_NBYTES_BASE 4096       ///< The longest message before VERSION
#define UPCIE_IPC_MSG_NBYTES_MAX (64 * 1024) ///< The longest message this side accepts
#define UPCIE_IPC_FDS_BASE 1                 ///< The most descriptors per message before VERSION
#define UPCIE_IPC_FDS_MAX 8                  ///< The most descriptors this side accepts
#define UPCIE_IPC_DOMAIN_NAME_NBYTES 64      ///< A domain's name and version, terminated

#define UPCIE_IPC_HDR_TYPE_MASK 0xFU          ///< Bits 0 to 3 of flags: the message's type
#define UPCIE_IPC_HDR_TYPE_COMMAND 0x0U       ///< A command, from either end
#define UPCIE_IPC_HDR_TYPE_REPLY 0x1U         ///< The reply to the command of the same msg_id
#define UPCIE_IPC_HDR_FLAG_NO_REPLY (1U << 4) ///< A notice: the server's command, no reply
#define UPCIE_IPC_HDR_FLAG_ERROR (1U << 5)    ///< The reply reports a failure in error

/**
 * The start of every message: command, reply and notice
 */
struct upcie_ipc_hdr {
	uint16_t msg_id;    ///< Chosen by the sender of a command, and returned in its reply
	uint16_t op;        ///< One of enum upcie_ipc_op
	uint32_t nbytes;    ///< Length of the message, this header included
	uint32_t flags;     ///< UPCIE_IPC_HDR_TYPE_* and UPCIE_IPC_HDR_FLAG_*
	uint32_t error;     ///< With UPCIE_IPC_HDR_FLAG_ERROR: a positive errno
	uint32_t dev_index; ///< Which of the server's devices, from zero; ENODEV for another
	uint32_t nfds;      ///< Descriptors accompanying the message
	uint64_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_hdr) == 32, "upcie_ipc_hdr changed size")

#define UPCIE_IPC_VERSION_FLAG_OBSERVER \
	(1U << 0) ///< The server admitted the client as an observer

/**
 * UPCIE_IPC_OP_VERSION: the version and the limits each end accepts
 *
 * The layout is the same in every version. The client proposes its version
 * and limits. The server answers with the same major version, a minor version
 * no higher than the proposed one, and its own limits, and both ends then use
 * the smaller of each limit. A server that does not speak the proposed major
 * version answers EPROTONOSUPPORT, with a payload that carries the version
 * it speaks, and closes the connection. A minor version adds to the protocol and changes nothing
 * that a lower one defined, so an end that speaks minor N speaks every minor below N.
 */
struct upcie_ipc_version {
	struct upcie_ipc_hdr hdr;
	uint16_t major;          ///< Command and reply: UPCIE_IPC_VERSION_MAJOR
	uint16_t minor;          ///< Command: the sender's; reply: the one both use
	uint32_t msg_nbytes_max; ///< Command and reply: the longest message the sender accepts
	uint32_t fds_max;        ///< Command and reply: the most descriptors the sender accepts
	uint32_t flags;          ///< Reply: UPCIE_IPC_VERSION_FLAG_*
	uint64_t pgsizes;        ///< Reply: the IOMMU page sizes, a bit per size, 0 without one
	char domain_name[UPCIE_IPC_DOMAIN_NAME_NBYTES]; ///< Reply: as in "xnvme-homi 1"
};

/**
 * UPCIE_IPC_OP_DEVICE_GET_INFO: as VFIO_DEVICE_GET_INFO
 */
struct upcie_ipc_device_info {
	struct upcie_ipc_hdr hdr;
	struct vfio_device_info info; ///< Command: argsz; reply: all of it
};

/**
 * UPCIE_IPC_OP_DEVICE_GET_REGION_INFO: as VFIO_DEVICE_GET_REGION_INFO
 *
 * The capabilities follow info, at info.cap_offset from the start of info.
 * When info.flags has VFIO_REGION_INFO_FLAG_MMAP, the reply carries one
 * descriptor, and the region is at info.offset in it. Under vfio-pci that
 * descriptor is the vfio device's own, which also reaches the other regions,
 * the interrupts and reset, so a server passes it only to a client it trusts
 * with the whole device. A VFIO_REGION_INFO_CAP_SPARSE_MMAP capability names
 * the parts of the region a client may map, all in that one descriptor.
 */
struct upcie_ipc_region_info {
	struct upcie_ipc_hdr hdr;
	struct vfio_region_info info; ///< Command: argsz and index; reply: all of it
};

/**
 * What an address space is
 */
enum upcie_ipc_aspace_kind {
	UPCIE_IPC_ASPACE_KIND_NONE = 1,    ///< No IOMMU; devices take physical addresses
	UPCIE_IPC_ASPACE_KIND_IOMMUFD = 2, ///< An IOAS of an iommufd
	UPCIE_IPC_ASPACE_KIND_TYPE1 = 3,   ///< A vfio type1 container
};

/**
 * How IOVAs are chosen in an address space
 */
enum upcie_ipc_iova_policy {
	UPCIE_IPC_IOVA_POLICY_PHYS = 1,  ///< The physical address; no IOMMU
	UPCIE_IPC_IOVA_POLICY_VA = 2,    ///< Equal to the address in the process that maps it
	UPCIE_IPC_IOVA_POLICY_ALLOC = 3, ///< Chosen by the server
};

#define UPCIE_IPC_DMA_MAP_FLAG_READ (1U << 0)   ///< The device may read it
#define UPCIE_IPC_DMA_MAP_FLAG_WRITE (1U << 1)  ///< The device may write it
#define UPCIE_IPC_DMA_MAP_FLAG_DMABUF (1U << 2) ///< The descriptor is a dma-buf, not a memfd
#define UPCIE_IPC_DMA_MAP_NO_DESC UINT64_MAX    ///< In desc_offset: the IOVA is all a client needs

/**
 * UPCIE_IPC_OP_DMA_MAP: make memory passed as a descriptor reachable
 *
 * The command carries the memfd or the dma-buf. Under
 * UPCIE_IPC_IOVA_POLICY_VA the client gives the IOVA in address; under
 * UPCIE_IPC_IOVA_POLICY_ALLOC and UPCIE_IPC_IOVA_POLICY_PHYS the server
 * chooses it and returns it there. A range overlapping a mapping is refused
 * with EEXIST, and one the address space does not allow with ERANGE; a client
 * that chooses IOVAs learns the allowed ranges only from that refusal. The reply names the
 * mapping's description in the heap, which without an IOMMU is a table of physical addresses, one
 * per granule.
 */
struct upcie_ipc_dma_map {
	struct upcie_ipc_hdr hdr;
	uint32_t argsz;       ///< Command: sizeof(struct upcie_ipc_dma_map) - sizeof(hdr)
	uint32_t flags;       ///< Command: UPCIE_IPC_DMA_MAP_FLAG_*
	uint64_t offset;      ///< Command: where in the descriptor the memory starts
	uint64_t address;     ///< Command or reply: the IOVA, as above
	uint64_t size;        ///< Command: how much
	uint64_t desc_offset; ///< Reply: its description in the heap, or UPCIE_IPC_DMA_MAP_NO_DESC
	uint32_t page_size;   ///< Command: granule, which a dma-buf does not say
	uint32_t _rsvd;
};

/**
 * UPCIE_IPC_OP_DMA_UNMAP: remove a mapping made by UPCIE_IPC_OP_DMA_MAP
 *
 * address and size must be those of one mapping; anything else is refused
 * with ENOENT.
 */
struct upcie_ipc_dma_unmap {
	struct upcie_ipc_hdr hdr;
	uint32_t argsz;   ///< Command: sizeof(struct upcie_ipc_dma_unmap) - sizeof(hdr)
	uint32_t flags;   ///< Command: none defined
	uint64_t address; ///< Command: the IOVA of the mapping
	uint64_t size;    ///< Command: its size
};

/**
 * UPCIE_IPC_OP_ATTACH: the address space and the heap a client uses with a device
 *
 * The server records the client as a user of the device named by the
 * header's dev_index. The reply carries up to two descriptors, in this order:
 * the heap, when heap_nbytes is non-zero, and the iommufd or type1 container
 * of the address space, when aspace_fd is 1. The heap's description is at
 * heap_desc_offset in the heap. BARs are not part of it; a client asks for
 * those with UPCIE_IPC_OP_DEVICE_GET_REGION_INFO.
 */
struct upcie_ipc_attach {
	struct upcie_ipc_hdr hdr;
	uint64_t heap_nbytes;      ///< Reply: size of the heap, 0 when none is passed
	uint64_t heap_desc_offset; ///< Reply: offset of the heap's description in the heap
	uint32_t ioas_id;          ///< Reply: the IOAS, with UPCIE_IPC_ASPACE_KIND_IOMMUFD
	uint8_t aspace_kind;       ///< Reply: an enum upcie_ipc_aspace_kind
	uint8_t iova_policy;       ///< Reply: an enum upcie_ipc_iova_policy
	uint8_t aspace_fd;         ///< Reply: 1 when the address space's descriptor is passed
	uint8_t _rsvd;
	char bdf[16]; ///< Reply: the device, for the client to check
};

/**
 * UPCIE_IPC_OP_HEAP_ALLOC and UPCIE_IPC_OP_HEAP_FREE: memory from the server's heap
 */
struct upcie_ipc_heap_alloc {
	struct upcie_ipc_hdr hdr;
	uint64_t nbytes; ///< Command: how much is wanted
	uint64_t align;  ///< Command: alignment of the start, 0 for the heap's default
	uint64_t offset; ///< Reply, and the command when freeing: offset in the heap
};

/**
 * What a mapping maps, in a UPCIE_IPC_OP_MAP_REPORT and in the status
 */
enum upcie_ipc_map_kind {
	UPCIE_IPC_MAP_KIND_HEAP = 1,    ///< The server's heap
	UPCIE_IPC_MAP_KIND_HOST = 2,    ///< Host memory a client mapped itself
	UPCIE_IPC_MAP_KIND_HOST_FD = 3, ///< Host memory mapped by UPCIE_IPC_OP_DMA_MAP
	UPCIE_IPC_MAP_KIND_DMABUF = 4,  ///< A dma-buf mapped by UPCIE_IPC_OP_DMA_MAP
	UPCIE_IPC_MAP_KIND_BAR = 5,     ///< An exported range of a BAR
	UPCIE_IPC_MAP_KIND_COUNT = 6,   ///< Entries in the per-kind counts of a client
};

/**
 * UPCIE_IPC_OP_MAP_REPORT: a mapping a client made, or removed, itself
 *
 * A server does not see a mapping a client makes through a passed iommufd or
 * type1 container, so the client reports it, and the server lists it in the
 * status as the client's. The server forgets it when the client reports the
 * removal or disconnects. This is not UPCIE_IPC_OP_DMA_MAP without a
 * descriptor: the memory is mapped already, and the server maps nothing.
 */
struct upcie_ipc_map_report {
	struct upcie_ipc_hdr hdr;
	uint64_t iova;    ///< Command: where the device reaches it
	uint64_t nbytes;  ///< Command: how much
	uint64_t st_dev;  ///< Command: for a dma-buf, st_dev of its descriptor; 0 otherwise
	uint64_t st_ino;  ///< Command: for a dma-buf, st_ino of its descriptor; 0 otherwise
	uint32_t kind;    ///< Command: an enum upcie_ipc_map_kind
	uint32_t removed; ///< Command: 0 when made, 1 when removed
};

/**
 * UPCIE_IPC_OP_STATUS: what the server holds, after the header of the reply
 *
 * The entries follow at hdr_nbytes: ndevs devices, naspaces address spaces,
 * nmaps mappings and nclients clients, in that order, each of the length given
 * here. A later version appends fields to an entry and to this header, so a
 * reader steps by the lengths given rather than by the sizes it was built
 * with. The domain's blob follows the entries, at nbytes.
 */
struct upcie_ipc_status {
	uint32_t nbytes;        ///< This header and the entries
	uint32_t domain_nbytes; ///< The domain's blob, after the entries
	uint16_t hdr_nbytes;    ///< This header
	uint16_t dev_nbytes;    ///< Each struct upcie_ipc_status_dev
	uint16_t aspace_nbytes; ///< Each struct upcie_ipc_status_aspace
	uint16_t map_nbytes;    ///< Each struct upcie_ipc_status_map
	uint16_t client_nbytes; ///< Each struct upcie_ipc_status_client
	uint16_t ndevs;
	uint16_t naspaces;
	uint16_t nmaps;
	uint16_t nclients;
	uint16_t flags;     ///< UPCIE_IPC_STATUS_FLAG_*
	int32_t pid;        ///< The server's
	uint64_t started_s; ///< When the server started, in seconds since the epoch
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status) == 40, "upcie_ipc_status changed size")

#define UPCIE_IPC_STATUS_FLAG_MAPS_CUT (1U << 0) ///< The server holds more mappings than listed

/**
 * How a device is bound
 */
enum upcie_ipc_backend {
	UPCIE_IPC_BACKEND_VFIO_CDEV = 1,  ///< vfio-pci, through its device file and an iommufd
	UPCIE_IPC_BACKEND_VFIO_TYPE1 = 2, ///< vfio-pci, through its group and a type1 container
	UPCIE_IPC_BACKEND_UIO = 3,        ///< uio_pci_generic, with sysfs for the BARs
};

#define UPCIE_IPC_STATUS_NBARS 6 ///< BARs of a type 0 function

/**
 * A BAR of a device the server holds
 */
struct upcie_ipc_status_bar {
	uint64_t nbytes; ///< Its size, 0 when the BAR is not implemented
	uint8_t mapped;  ///< 1 when the server has it mapped
	uint8_t _rsvd[7];
};

/**
 * A device the server holds
 */
struct upcie_ipc_status_dev {
	char bdf[16];        ///< As in "0000:01:00.0"
	uint16_t vendor_id;  ///< From configuration space
	uint16_t device_id;  ///< From configuration space
	uint16_t command;    ///< The command register, as last read
	uint8_t backend;     ///< An enum upcie_ipc_backend
	uint8_t aspace;      ///< Its address space, an index into the status
	int32_t iommu_group; ///< Its IOMMU group, or -1 without one
	uint32_t _rsvd;
	struct upcie_ipc_status_bar bars[UPCIE_IPC_STATUS_NBARS]; ///< BAR0 to BAR5
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_dev) == 128,
		    "upcie_ipc_status_dev changed size")

/**
 * An address space the server holds
 */
struct upcie_ipc_status_aspace {
	uint8_t kind;         ///< An enum upcie_ipc_aspace_kind
	uint8_t iova_policy;  ///< An enum upcie_ipc_iova_policy
	uint16_t ndevs;       ///< Devices attached to it
	uint32_t ioas_id;     ///< The IOAS, with UPCIE_IPC_ASPACE_KIND_IOMMUFD
	uint64_t heap_nbytes; ///< The heap in it, 0 without one
	uint64_t heap_used;   ///< Of that, bytes allocated
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_aspace) == 24,
		    "upcie_ipc_status_aspace changed size")

/**
 * A mapping in an address space
 */
struct upcie_ipc_status_map {
	uint64_t iova;   ///< Where the device reaches it
	uint64_t nbytes; ///< How much
	uint64_t st_dev; ///< For a dma-buf, st_dev of its descriptor; 0 otherwise
	uint64_t st_ino; ///< For a dma-buf, st_ino of its descriptor; 0 otherwise
	uint32_t client; ///< The owning client's id, 0 for the server
	uint8_t kind;    ///< An enum upcie_ipc_map_kind
	uint8_t aspace;  ///< The address space, an index into the status
	uint16_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_map) == 40, "upcie_ipc_status_map changed size")

#define UPCIE_IPC_CLIENT_FLAG_OBSERVER (1U << 0) ///< The client is an observer

/**
 * A client connected to the server
 */
struct upcie_ipc_status_client {
	uint32_t id;          ///< The server's name for it, from 1
	int32_t pid;          ///< From SO_PEERCRED
	uint32_t uid;         ///< From SO_PEERCRED
	uint32_t flags;       ///< UPCIE_IPC_CLIENT_FLAG_*
	char comm[16];        ///< Its command name, as the kernel reports it in comm
	uint64_t connected_s; ///< When it connected, in seconds since the epoch
	uint64_t devs;        ///< The devices it attached to, a bit per device index
	uint32_t nmaps[UPCIE_IPC_MAP_KIND_COUNT]; ///< Its mappings, by enum upcie_ipc_map_kind
	uint64_t map_nbytes[UPCIE_IPC_MAP_KIND_COUNT]; ///< Their bytes, by enum upcie_ipc_map_kind
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ipc_status_client) == 120,
		    "upcie_ipc_status_client changed size")

/**
 * The parts of a status, for upcie_ipc_status_entry()
 */
enum upcie_ipc_status_part {
	UPCIE_IPC_STATUS_PART_DEV = 0,
	UPCIE_IPC_STATUS_PART_ASPACE = 1,
	UPCIE_IPC_STATUS_PART_MAP = 2,
	UPCIE_IPC_STATUS_PART_CLIENT = 3,
};

/**
 * Lay out a status of the given counts, with zeroed entries
 *
 * @param status Where the status goes, after the reply's header
 * @param nbytes Bytes available at status, for the entries and the domain's blob
 * @param ndevs Device entries
 * @param naspaces Address-space entries
 * @param nmaps Mapping entries
 * @param nclients Client entries
 *
 * @return 0 on success, -EMSGSIZE when the entries do not fit
 */
static inline int
upcie_ipc_status_init(struct upcie_ipc_status *status, size_t nbytes, uint16_t ndevs,
		      uint16_t naspaces, uint16_t nmaps, uint16_t nclients)
{
	size_t need = sizeof(*status) + ndevs * sizeof(struct upcie_ipc_status_dev) +
		      naspaces * sizeof(struct upcie_ipc_status_aspace) +
		      nmaps * sizeof(struct upcie_ipc_status_map) +
		      nclients * sizeof(struct upcie_ipc_status_client);

	if (need > nbytes) {
		return -EMSGSIZE;
	}

	memset(status, 0, need);
	status->nbytes = need;
	status->hdr_nbytes = sizeof(*status);
	status->dev_nbytes = sizeof(struct upcie_ipc_status_dev);
	status->aspace_nbytes = sizeof(struct upcie_ipc_status_aspace);
	status->map_nbytes = sizeof(struct upcie_ipc_status_map);
	status->client_nbytes = sizeof(struct upcie_ipc_status_client);
	status->ndevs = ndevs;
	status->naspaces = naspaces;
	status->nmaps = nmaps;
	status->nclients = nclients;

	return 0;
}

/**
 * Check that a received status is complete and readable by this side
 *
 * An entry shorter than this side's structure comes from a server whose
 * version this side does not read, and is refused.
 *
 * @param status The status, after the reply's header
 * @param nbytes Bytes received after the header
 *
 * @return 0 on success, -EPROTO when the status is not complete or not readable
 */
static inline int
upcie_ipc_status_check(const struct upcie_ipc_status *status, size_t nbytes)
{
	size_t need;

	if ((nbytes < sizeof(*status)) || (status->hdr_nbytes < sizeof(*status)) ||
	    (status->dev_nbytes < sizeof(struct upcie_ipc_status_dev)) ||
	    (status->aspace_nbytes < sizeof(struct upcie_ipc_status_aspace)) ||
	    (status->map_nbytes < sizeof(struct upcie_ipc_status_map)) ||
	    (status->client_nbytes < sizeof(struct upcie_ipc_status_client))) {
		return -EPROTO;
	}

	need = (size_t)status->hdr_nbytes + (size_t)status->ndevs * status->dev_nbytes +
	       (size_t)status->naspaces * status->aspace_nbytes +
	       (size_t)status->nmaps * status->map_nbytes +
	       (size_t)status->nclients * status->client_nbytes;
	if ((need > status->nbytes) || ((size_t)status->nbytes + status->domain_nbytes > nbytes)) {
		return -EPROTO;
	}

	return 0;
}

/**
 * The i'th entry of a part of a status
 *
 * @param status A status laid out by upcie_ipc_status_init(), or one that
 *               passed upcie_ipc_status_check()
 * @param part Which part
 * @param i Which entry of it
 *
 * @return The entry, or NULL when the part has no entry i
 */
static inline void *
upcie_ipc_status_entry(const struct upcie_ipc_status *status, enum upcie_ipc_status_part part,
		       uint32_t i)
{
	const uint16_t counts[] = {status->ndevs, status->naspaces, status->nmaps,
				   status->nclients};
	const uint16_t sizes[] = {status->dev_nbytes, status->aspace_nbytes, status->map_nbytes,
				  status->client_nbytes};
	size_t offset = status->hdr_nbytes;

	if (((unsigned)part > UPCIE_IPC_STATUS_PART_CLIENT) || (i >= counts[part])) {
		return NULL;
	}
	for (unsigned p = 0; p < (unsigned)part; ++p) {
		offset += (size_t)counts[p] * sizes[p];
	}

	return (uint8_t *)status + offset + (size_t)i * sizes[part];
}

/**
 * Whether an observer may send an operation
 *
 * An observer reads what the server holds and changes nothing, and the server
 * sends it no descriptor.
 */
static inline int
upcie_ipc_op_observable(uint32_t op)
{
	return (op == UPCIE_IPC_OP_VERSION) || (op == UPCIE_IPC_OP_STATUS) ||
	       (op == UPCIE_IPC_OP_DEVICE_GET_INFO);
}

/**
 * Send one message, optionally with descriptors attached
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param msg The message; its header's nbytes and nfds are what is sent
 * @param fds Descriptors to attach, msg->nfds of them, or NULL when there are none
 * @param flags Passed to sendmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -EAGAIN when MSG_DONTWAIT was given and the peer is
 *         not reading, -EPIPE when the peer is gone, -EMSGSIZE when the socket
 *         cannot take a message this long, negative errno on error
 */
static inline int
upcie_ipc_send(int sock, const struct upcie_ipc_hdr *msg, const int *fds, int flags)
{
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_FDS_MAX)] = {0};
	struct iovec iov = {.iov_base = (void *)msg};
	struct msghdr hdr = {0};
	ssize_t sent;

	if ((sock < 0) || !msg || (msg->nbytes < sizeof(*msg)) ||
	    (msg->nfds > UPCIE_IPC_FDS_MAX) || (msg->nfds && !fds)) {
		return -EINVAL;
	}

	iov.iov_len = msg->nbytes;
	hdr.msg_iov = &iov;
	hdr.msg_iovlen = 1;

	if (msg->nfds) {
		struct cmsghdr *cmsg;

		hdr.msg_control = control;
		hdr.msg_controllen = CMSG_SPACE(sizeof(int) * msg->nfds);

		cmsg = CMSG_FIRSTHDR(&hdr);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * msg->nfds);
		memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * msg->nfds);
	}

	do {
		sent = sendmsg(sock, &hdr, MSG_NOSIGNAL | flags);
	} while ((sent < 0) && (errno == EINTR));
	if (sent < 0) {
		return -errno;
	}
	if (sent != (ssize_t)msg->nbytes) {
		return -EPROTO;
	}

	return 0;
}

/**
 * Close descriptors a receive installed, and forget them
 *
 * @param fds Descriptors as filled by a receive, or NULL
 * @param nfds How many; set to zero
 */
static inline void
upcie_ipc_fds_close(int *fds, uint32_t *nfds)
{
	if (!fds || !nfds) {
		return;
	}
	for (uint32_t i = 0; i < *nfds; ++i) {
		close(fds[i]);
	}
	*nfds = 0;
}

/**
 * Receive one message and the descriptors that came with it
 *
 * Received descriptors are installed whether or not they were asked for, so
 * with fds or nfds NULL they are closed here rather than leaked. A message
 * whose length is not the nbytes of its header, one longer than buf_nbytes,
 * descriptors other than the nfds of its header, or MSG_CTRUNC, which leaves a
 * short list that looks complete, is refused with -EPROTO after closing
 * everything that arrived.
 *
 * @param sock A connected SOCK_SEQPACKET unix socket
 * @param buf Pre-allocated buffer for the message
 * @param buf_nbytes Its length; a longer message is refused
 * @param fds Pre-allocated array of UPCIE_IPC_FDS_MAX, or NULL to refuse any
 * @param nfds Set to how many descriptors arrived; NULL refuses any
 * @param flags Passed to recvmsg(2); MSG_DONTWAIT to avoid waiting
 *
 * @return 0 on success, -ENOTCONN when the peer is gone, whether it closed or
 *         went away with a reply unread, -EAGAIN when nothing has arrived and
 *         the socket would block or its receive timeout expired, negative errno
 *         on error; on error nfds is zero
 */
static inline int
upcie_ipc_recv(int sock, struct upcie_ipc_hdr *buf, size_t buf_nbytes, int *fds, uint32_t *nfds,
	       int flags)
{
	char control[CMSG_SPACE(sizeof(int) * UPCIE_IPC_FDS_MAX)] = {0};
	struct iovec iov = {.iov_base = buf, .iov_len = buf_nbytes};
	struct msghdr hdr = {0};
	struct cmsghdr *cmsg;
	int got[UPCIE_IPC_FDS_MAX];
	uint32_t ngot = 0;
	int bad, excess = 0;
	ssize_t nread;

	if ((sock < 0) || !buf || (buf_nbytes < sizeof(*buf))) {
		return -EINVAL;
	}
	if (nfds) {
		*nfds = 0;
	}

	hdr.msg_iov = &iov;
	hdr.msg_iovlen = 1;
	hdr.msg_control = control;
	hdr.msg_controllen = sizeof(control);

	do {
		nread = recvmsg(sock, &hdr, MSG_CMSG_CLOEXEC | flags);
	} while ((nread < 0) && (errno == EINTR));
	if (nread < 0) {
		return (errno == ECONNRESET) ? -ENOTCONN : -errno;
	}
	if (!nread && !CMSG_FIRSTHDR(&hdr) && !(hdr.msg_flags & MSG_CTRUNC)) {
		return -ENOTCONN;
	}

	for (cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
		size_t n;

		if ((cmsg->cmsg_level != SOL_SOCKET) || (cmsg->cmsg_type != SCM_RIGHTS)) {
			continue;
		}
		n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < n; ++i) {
			int fd;

			memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
			if (ngot < UPCIE_IPC_FDS_MAX) {
				got[ngot++] = fd;
			} else {
				close(fd);
				excess = 1;
			}
		}
	}

	bad = excess || (hdr.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ||
	      (nread < (ssize_t)sizeof(*buf)) || (buf->nbytes != (size_t)nread) ||
	      (buf->nfds != ngot);
	if (bad || !fds || !nfds) {
		for (uint32_t i = 0; i < ngot; ++i) {
			close(got[i]);
		}
		if (bad) {
			UPCIE_DEBUG("FAILED: not a message; nread(%zd) flags(0x%x) ngot(%u)",
				    nread, hdr.msg_flags, ngot);
			return -EPROTO;
		}
		return 0;
	}

	*nfds = ngot;
	memcpy(fds, got, sizeof(int) * ngot);

	return 0;
}

/**
 * A client's connection to a server
 */
struct upcie_ipc_conn {
	int sock;                ///< A connected SOCK_SEQPACKET unix socket
	uint32_t msg_nbytes_max; ///< The longest message either end may send
	uint32_t fds_max;        ///< The most descriptors either end may send
	uint16_t major;          ///< The server's major version, from VERSION
	uint16_t minor;          ///< The minor version both use, from VERSION
	uint32_t flags;          ///< UPCIE_IPC_VERSION_FLAG_*, from VERSION
	uint64_t pgsizes;        ///< The IOMMU page sizes, from VERSION
	uint16_t msg_id_next;    ///< The msg_id of the next command
	char domain_name[UPCIE_IPC_DOMAIN_NAME_NBYTES]; ///< The server's domain, from VERSION

	/**
	 * Called with each notice that arrives while waiting for a reply, or
	 * NULL to drop them; descriptors that came with it are closed after it
	 * returns
	 */
	void (*notice)(void *arg, const struct upcie_ipc_hdr *msg);
	void *notice_arg; ///< Passed to notice
};

/**
 * Send a command to the server and wait for its reply
 *
 * The header's msg_id, flags, error and nfds are set here, and nbytes is taken
 * from it. Notices that arrive first go to conn->notice.
 *
 * @param conn The connection
 * @param msg The command; replaced by the reply
 * @param buf_nbytes Length of the buffer at msg; a longer reply is refused
 * @param send_fds Descriptors to attach to the command, or NULL
 * @param send_nfds How many, at most conn->fds_max
 * @param recv_fds Pre-allocated array of UPCIE_IPC_FDS_MAX, or NULL
 * @param recv_nfds Set to how many descriptors arrived with the reply, or NULL
 *
 * @return 0 on success, the negated errno of a reply with
 *         UPCIE_IPC_HDR_FLAG_ERROR, -EMSGSIZE when the command is longer or
 *         carries more descriptors than agreed, -EPROTO when the reply does not
 *         answer the command, negative errno on error; unless it is 0, any
 *         descriptors that arrived are closed. After -EAGAIN from a receive
 *         timeout the reply may still arrive, so drop the connection
 */
static inline int
upcie_ipc_conn_request(struct upcie_ipc_conn *conn, struct upcie_ipc_hdr *msg, size_t buf_nbytes,
		       const int *send_fds, uint32_t send_nfds, int *recv_fds, uint32_t *recv_nfds)
{
	uint16_t op, msg_id;
	int err;

	if (recv_nfds) {
		*recv_nfds = 0;
	}
	if (!conn || !msg || (buf_nbytes < msg->nbytes)) {
		return -EINVAL;
	}
	if ((msg->nbytes < sizeof(*msg)) || (msg->nbytes > conn->msg_nbytes_max) ||
	    (send_nfds > conn->fds_max)) {
		return -EMSGSIZE;
	}

	op = msg->op;
	msg_id = conn->msg_id_next++;
	msg->msg_id = msg_id;
	msg->flags = UPCIE_IPC_HDR_TYPE_COMMAND;
	msg->error = 0;
	msg->nfds = send_nfds;

	err = upcie_ipc_send(conn->sock, msg, send_fds, 0);
	if (err) {
		return err;
	}

	for (;;) {
		struct upcie_ipc_hdr *into = msg, peek;
		size_t into_nbytes = buf_nbytes;
		uint32_t nfds = 0;
		ssize_t npeek;

		// A notice may be longer than the reply the caller made room for
		do {
			npeek = recv(conn->sock, &peek, sizeof(peek), MSG_PEEK);
		} while ((npeek < 0) && (errno == EINTR));
		if (npeek < 0) {
			return (errno == ECONNRESET) ? -ENOTCONN : -errno;
		}
		if ((npeek == (ssize_t)sizeof(peek)) &&
		    (peek.flags & UPCIE_IPC_HDR_FLAG_NO_REPLY) && (peek.nbytes > buf_nbytes) &&
		    (peek.nbytes <= conn->msg_nbytes_max)) {
			into = malloc(peek.nbytes);
			if (!into) {
				return -ENOMEM;
			}
			into_nbytes = peek.nbytes;
		}

		err = upcie_ipc_recv(conn->sock, into, into_nbytes, recv_fds, &nfds, 0);
		if (recv_nfds) {
			*recv_nfds = nfds;
		}
		if (!err && (into == msg) &&
		    ((msg->flags & UPCIE_IPC_HDR_TYPE_MASK) == UPCIE_IPC_HDR_TYPE_REPLY)) {
			break;
		}
		if (!err && !(into->flags & UPCIE_IPC_HDR_FLAG_NO_REPLY)) {
			UPCIE_DEBUG("FAILED: the server sent op(%u) wanting a reply", into->op);
			upcie_ipc_fds_close(recv_fds, &nfds);
			err = -EPROTO;
		}
		if (!err && conn->notice) {
			conn->notice(conn->notice_arg, into);
		}
		if (into != msg) {
			free(into);
		}
		if (err) {
			return err;
		}
		upcie_ipc_fds_close(recv_fds, &nfds);
		if (recv_nfds) {
			*recv_nfds = 0;
		}
	}

	if ((msg->msg_id != msg_id) || (msg->op != op)) {
		UPCIE_DEBUG("FAILED: not the reply; op(%u) msg_id(%u)", msg->op, msg->msg_id);
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return -EPROTO;
	}
	if (msg->flags & UPCIE_IPC_HDR_FLAG_ERROR) {
		upcie_ipc_fds_close(recv_fds, recv_nfds);
		return (msg->error && (msg->error < 4096)) ? -(int)msg->error : -EPROTO;
	}

	return 0;
}

/**
 * Settle the version and the limits on a connected socket
 *
 * @param conn The connection to set up; on success it owns sock
 * @param sock A connected SOCK_SEQPACKET unix socket
 *
 * @return 0 on success, -EPROTONOSUPPORT when the server speaks another major
 *         version, with conn->major set to it, -EPROTO when the reply breaks
 *         the rules of UPCIE_IPC_OP_VERSION, negative errno on error
 */
static inline int
upcie_ipc_conn_open_sock(struct upcie_ipc_conn *conn, int sock)
{
	struct upcie_ipc_version version = {
		.hdr = {.op = UPCIE_IPC_OP_VERSION, .nbytes = sizeof(version)},
		.major = UPCIE_IPC_VERSION_MAJOR,
		.minor = UPCIE_IPC_VERSION_MINOR,
		.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX,
		.fds_max = UPCIE_IPC_FDS_MAX,
	};
	int err;

	if (!conn || (sock < 0)) {
		return -EINVAL;
	}

	memset(conn, 0, sizeof(*conn));
	conn->sock = sock;
	conn->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE;
	conn->fds_max = UPCIE_IPC_FDS_BASE;

	err = upcie_ipc_conn_request(conn, &version.hdr, sizeof(version), NULL, 0, NULL, NULL);
	conn->major = version.major;
	if (err) {
		return err;
	}
	if ((version.major != UPCIE_IPC_VERSION_MAJOR) ||
	    (version.minor > UPCIE_IPC_VERSION_MINOR) ||
	    (version.msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_BASE) ||
	    (version.fds_max < UPCIE_IPC_FDS_BASE)) {
		return -EPROTO;
	}

	conn->minor = version.minor;
	conn->msg_nbytes_max = (version.msg_nbytes_max < UPCIE_IPC_MSG_NBYTES_MAX)
				       ? version.msg_nbytes_max
				       : UPCIE_IPC_MSG_NBYTES_MAX;
	conn->fds_max =
		(version.fds_max < UPCIE_IPC_FDS_MAX) ? version.fds_max : UPCIE_IPC_FDS_MAX;
	conn->flags = version.flags;
	conn->pgsizes = version.pgsizes;
	memcpy(conn->domain_name, version.domain_name, sizeof(conn->domain_name));
	conn->domain_name[sizeof(conn->domain_name) - 1] = '\0';

	return 0;
}

/**
 * Connect to a server at a path in the filesystem, and settle the version
 *
 * @param conn The connection to set up
 * @param path The server's socket
 *
 * @return As upcie_ipc_conn_open_sock(); on error nothing is left open
 */
static inline int
upcie_ipc_conn_open(struct upcie_ipc_conn *conn, const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock, err;

	if (!conn || !path || (strlen(path) >= sizeof(addr.sun_path))) {
		return -EINVAL;
	}

	sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (sock < 0) {
		return -errno;
	}

	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		err = -errno;
		close(sock);
		return err;
	}

	err = upcie_ipc_conn_open_sock(conn, sock);
	if (err) {
		close(sock);
		conn->sock = -1;
	}

	return err;
}

/**
 * Close the connection; the server releases what the client held
 */
static inline void
upcie_ipc_conn_close(struct upcie_ipc_conn *conn)
{
	if (conn && (conn->sock >= 0)) {
		close(conn->sock);
		conn->sock = -1;
	}
}

/**
 * Get a device's information, as VFIO_DEVICE_GET_INFO
 *
 * @param conn The connection
 * @param dev_index The device
 * @param info Filled from the reply
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_device_info(struct upcie_ipc_conn *conn, uint32_t dev_index,
			   struct vfio_device_info *info)
{
	struct upcie_ipc_device_info msg = {
		.hdr = {.op = UPCIE_IPC_OP_DEVICE_GET_INFO,
			.nbytes = sizeof(msg),
			.dev_index = dev_index},
		.info = {.argsz = sizeof(msg.info)},
	};
	int err;

	err = upcie_ipc_conn_request(conn, &msg.hdr, sizeof(msg), NULL, 0, NULL, NULL);
	if (!err) {
		*info = msg.info;
	}

	return err;
}

/**
 * Get a region's information and capabilities, and its descriptor
 *
 * @param conn The connection
 * @param dev_index The device
 * @param index The region, as VFIO_PCI_BAR0_REGION_INDEX
 * @param info Buffer for struct vfio_region_info and the capabilities after it
 * @param info_nbytes Its length; info->argsz is set from it
 * @param fd Set to the region's descriptor, or -1 when none came
 *
 * @return 0 on success, -ENOSPC when the capabilities do not fit, with
 *         info->argsz the length needed, negative errno as
 *         upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_region_info(struct upcie_ipc_conn *conn, uint32_t dev_index, uint32_t index,
			   struct vfio_region_info *info, size_t info_nbytes, int *fd)
{
	size_t nbytes = sizeof(struct upcie_ipc_hdr) + info_nbytes;
	struct upcie_ipc_region_info *msg;
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0;
	int err;

	*fd = -1;
	if ((info_nbytes < sizeof(*info)) || (nbytes > conn->msg_nbytes_max)) {
		return -EINVAL;
	}

	msg = calloc(1, nbytes);
	if (!msg) {
		return -ENOMEM;
	}
	msg->hdr.op = UPCIE_IPC_OP_DEVICE_GET_REGION_INFO;
	msg->hdr.nbytes = sizeof(msg->hdr) + sizeof(msg->info);
	msg->hdr.dev_index = dev_index;
	msg->info.argsz = info_nbytes;
	msg->info.index = index;

	err = upcie_ipc_conn_request(conn, &msg->hdr, nbytes, NULL, 0, fds, &nfds);
	if (!err && (nfds > 1)) {
		upcie_ipc_fds_close(fds, &nfds);
		err = -EPROTO;
	}
	if (!err && (msg->hdr.nbytes < sizeof(*msg))) {
		upcie_ipc_fds_close(fds, &nfds);
		err = -EPROTO;
	}
	if (!err) {
		size_t got = msg->hdr.nbytes - sizeof(msg->hdr);

		memcpy(info, &msg->info, got);
		if (msg->info.argsz > info_nbytes) {
			upcie_ipc_fds_close(fds, &nfds);
			err = -ENOSPC;
		} else if (nfds) {
			*fd = fds[0];
		}
	}
	free(msg);

	return err;
}

/**
 * Reset a device, as VFIO_DEVICE_RESET
 *
 * A server resets a device only for a client that is its only user.
 *
 * @return 0 on success, -EBUSY when another client uses the device, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_device_reset(struct upcie_ipc_conn *conn, uint32_t dev_index)
{
	struct upcie_ipc_hdr msg = {
		.op = UPCIE_IPC_OP_DEVICE_RESET, .nbytes = sizeof(msg), .dev_index = dev_index};

	return upcie_ipc_conn_request(conn, &msg, sizeof(msg), NULL, 0, NULL, NULL);
}

/**
 * Make memory passed as a descriptor reachable by the devices
 *
 * @param conn The connection
 * @param map The command; its header and argsz are set here, and address and
 *            desc_offset are taken from the reply
 * @param fd The memfd, or with UPCIE_IPC_DMA_MAP_FLAG_DMABUF the dma-buf
 *
 * @return 0 on success, -EEXIST when the range overlaps a mapping, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_dma_map(struct upcie_ipc_conn *conn, struct upcie_ipc_dma_map *map, int fd)
{
	map->hdr.op = UPCIE_IPC_OP_DMA_MAP;
	map->hdr.nbytes = sizeof(*map);
	map->argsz = sizeof(*map) - sizeof(map->hdr);

	return upcie_ipc_conn_request(conn, &map->hdr, sizeof(*map), &fd, 1, NULL, NULL);
}

/**
 * Remove a mapping made by upcie_ipc_conn_dma_map()
 *
 * @return 0 on success, -ENOENT when address and size are not those of one
 *         mapping, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_dma_unmap(struct upcie_ipc_conn *conn, uint64_t address, uint64_t size)
{
	struct upcie_ipc_dma_unmap unmap = {
		.hdr = {.op = UPCIE_IPC_OP_DMA_UNMAP, .nbytes = sizeof(unmap)},
		.argsz = sizeof(unmap) - sizeof(unmap.hdr),
		.address = address,
		.size = size,
	};

	return upcie_ipc_conn_request(conn, &unmap.hdr, sizeof(unmap), NULL, 0, NULL, NULL);
}

/**
 * Attach to a device, and receive the heap and the address space
 *
 * @param conn The connection
 * @param dev_index The device
 * @param attach Filled from the reply
 * @param heap_fd Set to the heap's memfd, or -1 when none came
 * @param aspace_fd Set to the address space's descriptor, or -1 when none came
 *
 * @return 0 on success, -ENODEV for a device the server does not hold,
 *         -EPROTO when the descriptors do not match the reply, negative errno
 *         as upcie_ipc_conn_request(); on error no descriptor is left open
 */
static inline int
upcie_ipc_conn_attach(struct upcie_ipc_conn *conn, uint32_t dev_index,
		      struct upcie_ipc_attach *attach, int *heap_fd, int *aspace_fd)
{
	int fds[UPCIE_IPC_FDS_MAX];
	uint32_t nfds = 0, want;
	int err;

	*heap_fd = -1;
	*aspace_fd = -1;
	memset(attach, 0, sizeof(*attach));
	attach->hdr.op = UPCIE_IPC_OP_ATTACH;
	attach->hdr.nbytes = sizeof(*attach);
	attach->hdr.dev_index = dev_index;

	err = upcie_ipc_conn_request(conn, &attach->hdr, sizeof(*attach), NULL, 0, fds, &nfds);
	if (err) {
		return err;
	}
	want = (attach->heap_nbytes ? 1 : 0) + (attach->aspace_fd ? 1 : 0);
	if ((attach->hdr.nbytes < sizeof(*attach)) || (nfds != want)) {
		upcie_ipc_fds_close(fds, &nfds);
		return -EPROTO;
	}
	if (attach->heap_nbytes) {
		*heap_fd = fds[0];
	}
	if (attach->aspace_fd) {
		*aspace_fd = fds[nfds - 1];
	}

	return 0;
}

/**
 * Allocate memory from the server's heap
 *
 * @param conn The connection
 * @param nbytes How much
 * @param align Alignment of the start, 0 for the heap's default
 * @param offset Set to the allocation's offset in the heap
 *
 * @return 0 on success, -EOPNOTSUPP when the server has no heap, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_heap_alloc(struct upcie_ipc_conn *conn, uint64_t nbytes, uint64_t align,
			  uint64_t *offset)
{
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = UPCIE_IPC_OP_HEAP_ALLOC, .nbytes = sizeof(alloc)},
		.nbytes = nbytes,
		.align = align,
	};
	int err;

	err = upcie_ipc_conn_request(conn, &alloc.hdr, sizeof(alloc), NULL, 0, NULL, NULL);
	if (!err) {
		*offset = alloc.offset;
	}

	return err;
}

/**
 * Hand memory from upcie_ipc_conn_heap_alloc() back
 *
 * @return 0 on success, -ENOENT when the client holds no allocation at
 *         offset, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_heap_free(struct upcie_ipc_conn *conn, uint64_t offset)
{
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = UPCIE_IPC_OP_HEAP_FREE, .nbytes = sizeof(alloc)},
		.offset = offset,
	};

	return upcie_ipc_conn_request(conn, &alloc.hdr, sizeof(alloc), NULL, 0, NULL, NULL);
}

/**
 * Read what the server holds
 *
 * @param conn The connection
 * @param buf Buffer for the reply, conn->msg_nbytes_max long to be sure it fits
 * @param buf_nbytes Its length
 * @param status Set to the status inside buf
 * @param status_nbytes Set to the bytes from status to the end of the reply
 *
 * @return 0 on success, -EPROTO when the status is not readable, negative
 *         errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_status(struct upcie_ipc_conn *conn, void *buf, size_t buf_nbytes,
		      struct upcie_ipc_status **status, size_t *status_nbytes)
{
	struct upcie_ipc_hdr *msg = buf;
	int err;

	if (!buf || !status || !status_nbytes || (buf_nbytes < sizeof(*msg))) {
		return -EINVAL;
	}

	memset(msg, 0, sizeof(*msg));
	msg->op = UPCIE_IPC_OP_STATUS;
	msg->nbytes = sizeof(*msg);

	err = upcie_ipc_conn_request(conn, msg, buf_nbytes, NULL, 0, NULL, NULL);
	if (err) {
		return err;
	}

	*status = (struct upcie_ipc_status *)((uint8_t *)buf + sizeof(*msg));
	*status_nbytes = msg->nbytes - sizeof(*msg);

	return upcie_ipc_status_check(*status, *status_nbytes);
}

/**
 * Report a mapping the client made, or removed, itself
 *
 * @param conn The connection
 * @param report What was mapped or removed; its header is filled here
 *
 * @return 0 on success, negative errno as upcie_ipc_conn_request()
 */
static inline int
upcie_ipc_conn_map_report(struct upcie_ipc_conn *conn, struct upcie_ipc_map_report *report)
{
	report->hdr.op = UPCIE_IPC_OP_MAP_REPORT;
	report->hdr.nbytes = sizeof(*report);

	return upcie_ipc_conn_request(conn, &report->hdr, sizeof(*report), NULL, 0, NULL, NULL);
}

#endif /* __UPCIE_IPC_H */
