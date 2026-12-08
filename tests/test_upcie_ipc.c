// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Run the protocol of upcie_ipc.h against a server in another process
 * ===================================================================
 *
 * The server is forked onto one end of a socketpair and serves the domain
 * "upcie-test 1", whose messages it echoes, descriptors included. It presents
 * one device, whose BAR0 is a memfd, and keeps the mappings of DMA_MAP. It
 * runs in one of three modes: as a server of this version, as one that admits
 * the client only as an observer, and as one of another major version. No
 * device is needed.
 */
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <sys/wait.h>

#define SERVER_MSG_NBYTES_MAX (16 * 1024)
#define SERVER_FDS_MAX 4
#define SERVER_PGSIZES 0x40201000ULL
#define SERVER_BAR0_NBYTES (1024 * 1024)
#define SERVER_DOMAIN "upcie-test 1"
#define SERVER_BLOB "upcie-test blob"
#define SERVER_MAPS_MAX 8
#define REGION_INFO_NBYTES                                                                   \
	(sizeof(struct vfio_region_info) + sizeof(struct vfio_region_info_cap_sparse_mmap) + \
	 sizeof(struct vfio_region_sparse_mmap_area))
#define DOMAIN_NOTICE_FIRST 'N'
#define NOTICE_NBYTES 96
#define DOMAIN_WRONG_MSG_ID 'W'
/** A DOMAIN command whose first byte is this gets a reply with two descriptors */
#define DOMAIN_TWO_FDS 'F'
/** A DOMAIN command whose first byte is this gets the defect its second byte selects */
#define DOMAIN_BAD_HEADER 'H'

enum bad_header {
	BAD_ERROR_WITHOUT_FLAG = 1, ///< A reply with an errno but without FLAG_ERROR
	BAD_FLAG_WITHOUT_ERROR = 2, ///< A reply with FLAG_ERROR but errno 0
	BAD_REPLY_NO_REPLY = 3,     ///< A reply with FLAG_NO_REPLY
	BAD_NOTICE_TYPE = 4,        ///< A notice of an undefined type, before the reply
	BAD_NOTICE_ERROR = 5,       ///< A notice with FLAG_ERROR, before the reply
	BAD_ERROR_WITH_FDS = 6,     ///< A failed reply with two descriptors
	BAD_OTHER_OP_WITH_FDS = 7,  ///< A reply of another operation, with two descriptors
	BAD_NOTICE_WITH_FDS = 8,    ///< A notice with two descriptors, before the reply
	BAD_ERROR_PAST_ERRNO = 9,   ///< A failed reply with error 4096
};

/** A DOMAIN command whose first byte is this spoils the next reply its second byte selects */
#define DOMAIN_SPOIL 'S'

enum spoil {
	SPOIL_NONE = 0,
	SPOIL_ENTRY_SLOTS_ZERO = 1,    ///< CHANNEL_CREATE: sq_entry_slots_max 0
	SPOIL_ENTRY_SLOTS_PAST = 2,    ///< CHANNEL_CREATE: sq_entry_slots_max above sq_nslots
	SPOIL_SLOTS_ZERO = 3,          ///< CHANNEL_CREATE: cq_nslots 0
	SPOIL_SLOTS_NOT_POW2 = 4,      ///< CHANNEL_CREATE: sq_nslots 6
	SPOIL_SQ_SLOT_SHORT = 5,       ///< CHANNEL_CREATE: sq_slot_nbytes below the minimum
	SPOIL_CQ_SLOT_SHORT = 6,       ///< CHANNEL_CREATE: cq_slot_nbytes below the minimum
	SPOIL_CQ_PAST_PROPOSAL = 7,    ///< CHANNEL_CREATE: twice the completion slots proposed
	SPOIL_WAKE_STREAM = 8,         ///< CHANNEL_CREATE: a SOCK_STREAM wake socket
	SPOIL_DESTROY_BUSY = 9,        ///< CHANNEL_DESTROY: EBUSY
	SPOIL_DESTROY_NOENT = 10,      ///< CHANNEL_DESTROY: ENOENT
	SPOIL_INFO_ARGSZ_PAST = 11,    ///< DEVICE_GET_INFO: an argsz past what the reply carries
	SPOIL_REGION_FD = 12,          ///< DEVICE_GET_REGION_INFO: BAR0's memfd, also without caps
	SPOIL_REGION_TWO_FDS = 13,     ///< DEVICE_GET_REGION_INFO: two descriptors
	SPOIL_ATTACH_UNANNOUNCED = 14, ///< ATTACH: a descriptor that no field announces
	SPOIL_ATTACH_BAD_WITH_FD = 15, ///< ATTACH: an unknown aspace_kind, with the heap's memfd
};
#define REFUSED_TEXT "admits only the users of group nvme"

enum serve_mode {
	SERVE_CURRENT = 0,
	SERVE_OBSERVER = 1,
	SERVE_OTHER_VERSION = 2,
	SERVE_LONG_DOMAIN = 3,
	SERVE_REFUSED = 4,
	SERVE_OTHER_MINOR = 5,
	SERVE_REFUSE_MINOR = 6,
	SERVE_SHORT_VERSION = 7,     ///< A successful VERSION reply of the header alone
	SERVE_SHORT_REGION_INFO = 8, ///< Region information whose argsz claims more than it sent
	SERVE_LOW_LIMITS = 9,        ///< A VERSION reply with limits below the base
	SERVE_OTHER_MAJOR_OK = 10,   ///< A successful VERSION reply of another major version
	SERVE_LOW_FDS = 11,          ///< A VERSION reply with fds_max below the base
	SERVE_SHORT_REFUSAL = 12,    ///< A VERSION refusal of the header alone
	SERVE_HANG_UP = 13,          ///< No VERSION reply; the server closes
};

static int
nfds_open(void)
{
	struct dirent *ent;
	DIR *dir;
	int count = 0;

	dir = opendir("/proc/self/fd");
	assert(dir);
	while ((ent = readdir(dir))) {
		if (ent->d_name[0] != '.') {
			count++;
		}
	}
	closedir(dir);

	return count;
}

static int
serve_status(uint8_t *buf, size_t buf_nbytes, const struct upcie_ipc_map_report *maps, int nmaps)
{
	struct upcie_ipc_status *status = (void *)(buf + sizeof(struct upcie_ipc_hdr));
	struct upcie_ipc_status_dev *dev;
	struct upcie_ipc_status_aspace *aspace;
	struct upcie_ipc_status_map *heap;
	struct upcie_ipc_status_client *client;
	size_t avail = buf_nbytes - sizeof(struct upcie_ipc_hdr);
	int err;

	err = upcie_ipc_status_init(status, avail, 1, 1, 1 + nmaps, 1);
	if (err) {
		return err;
	}
	status->pid = getpid();

	dev = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_DEV, 0);
	aspace = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_ASPACE, 0);
	heap = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 0);
	client = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, 0);
	if (!dev || !aspace || !heap || !client) {
		return -EPROTO;
	}

	snprintf(dev->bdf, sizeof(dev->bdf), "0000:00:00.0");
	dev->vendor_id = 0x1234;
	dev->device_id = 0x11e8;
	dev->backend = UPCIE_IPC_BACKEND_VFIO_CDEV;
	dev->iommu_group = -1;
	dev->bars[0].nbytes = 1024 * 1024;
	dev->bars[0].mapped = 1;

	aspace->kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	aspace->iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	aspace->ndevs = 1;
	aspace->heap_nbytes = 2 * 1024 * 1024;

	heap->kind = UPCIE_IPC_MAP_KIND_HEAP;

	client->id = 1;
	for (int i = 0; i < nmaps; ++i) {
		struct upcie_ipc_status_map *map =
			upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 1 + i);

		map->iova = maps[i].iova;
		map->nbytes = maps[i].nbytes;
		map->kind = maps[i].kind;
		map->client = client->id;
		client->nmaps[maps[i].kind] += 1;
		client->map_nbytes[maps[i].kind] += maps[i].nbytes;
	}

	if (status->nbytes + sizeof(SERVER_BLOB) > avail) {
		return -EMSGSIZE;
	}
	memcpy((uint8_t *)status + status->nbytes, SERVER_BLOB, sizeof(SERVER_BLOB));
	status->domain_nbytes = sizeof(SERVER_BLOB);

	return sizeof(struct upcie_ipc_hdr) + status->nbytes + status->domain_nbytes;
}

static int
serve_map_report(struct upcie_ipc_map_report *maps, int *nmaps,
		 const struct upcie_ipc_map_report *rep)
{
	if (!rep->removed) {
		if (*nmaps == SERVER_MAPS_MAX) {
			return -ENOSPC;
		}
		maps[(*nmaps)++] = *rep;
		return 0;
	}
	for (int i = 0; i < *nmaps; ++i) {
		if ((maps[i].iova == rep->iova) && (maps[i].nbytes == rep->nbytes)) {
			maps[i] = maps[--(*nmaps)];
			return 0;
		}
	}

	return -ENOENT;
}

static int
serve_dma_map(struct upcie_ipc_dma_map *dma, int *ndma, struct upcie_ipc_dma_map *cmd,
	      uint32_t nfds)
{
	if ((nfds != 1) || !cmd->size) {
		return -EINVAL;
	}
	for (int i = 0; i < *ndma; ++i) {
		if ((cmd->address < dma[i].address + dma[i].size) &&
		    (dma[i].address < cmd->address + cmd->size)) {
			return -EEXIST;
		}
	}
	if (*ndma == SERVER_MAPS_MAX) {
		return -ENOSPC;
	}
	static uint64_t region;

	cmd->desc_offset = 4096 * (uint64_t)(*ndma);
	cmd->region = ++region;
	dma[(*ndma)++] = *cmd;

	return 0;
}

static int
serve_dma_unmap(struct upcie_ipc_dma_map *dma, int *ndma, const struct upcie_ipc_dma_unmap *cmd)
{
	for (int i = 0; i < *ndma; ++i) {
		if (dma[i].region == cmd->region) {
			dma[i] = dma[--(*ndma)];
			return 0;
		}
	}

	return -ENOENT;
}

/**
 * Fill the reply to DEVICE_GET_REGION_INFO for BAR0, with a sparse mmap
 * capability of one area, and return its length
 */
static size_t
serve_region_info(struct upcie_ipc_region_info *msg)
{
	struct vfio_region_info_cap_sparse_mmap *sparse = (void *)((uint8_t *)msg + sizeof(*msg));
	uint32_t argsz = msg->info.argsz;

	memset(&msg->info, 0, sizeof(msg->info));
	msg->info.argsz = REGION_INFO_NBYTES;
	msg->info.flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
			  VFIO_REGION_INFO_FLAG_MMAP | VFIO_REGION_INFO_FLAG_CAPS;
	msg->info.index = VFIO_PCI_BAR0_REGION_INDEX;
	msg->info.size = SERVER_BAR0_NBYTES;
	if (argsz < REGION_INFO_NBYTES) {
		return sizeof(*msg);
	}

	msg->info.cap_offset = sizeof(msg->info);
	memset(sparse, 0, REGION_INFO_NBYTES - sizeof(msg->info));
	sparse->header.id = VFIO_REGION_INFO_CAP_SPARSE_MMAP;
	sparse->header.version = 1;
	sparse->nr_areas = 1;
	sparse->areas[0].offset = 0x2000;
	sparse->areas[0].size = SERVER_BAR0_NBYTES - 0x2000;

	return sizeof(msg->hdr) + REGION_INFO_NBYTES;
}

/**
 * Replace the descriptors in fds with two of /dev/null
 */
static void
serve_two_fds(int *fds, uint32_t *nfds)
{
	upcie_ipc_fds_close(fds, nfds);
	fds[0] = open("/dev/null", O_RDONLY);
	fds[1] = open("/dev/null", O_RDONLY);
	*nfds = 2;
}

/**
 * Spoil the reply in msg, or send a spoiled notice ahead of it, as which says;
 * fds are the reply's descriptors
 */
static int
serve_bad_header(int sock, struct upcie_ipc_hdr *msg, uint8_t which, int *fds, uint32_t *nfds)
{
	struct upcie_ipc_hdr notice = {.op = UPCIE_IPC_OP_DOMAIN, .nbytes = sizeof(notice)};
	int two[2];
	uint32_t ntwo = 0;
	int err;

	switch (which) {
	case BAD_ERROR_WITH_FDS:
		msg->flags |= UPCIE_IPC_HDR_FLAG_ERROR;
		msg->error = EIO;
		serve_two_fds(fds, nfds);
		return 0;
	case BAD_OTHER_OP_WITH_FDS:
		msg->op = UPCIE_IPC_OP_STATUS;
		serve_two_fds(fds, nfds);
		return 0;
	case BAD_NOTICE_WITH_FDS:
		notice.flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY;
		notice.nfds = 2;
		serve_two_fds(two, &ntwo);
		err = upcie_ipc_send(sock, &notice, two, 0);
		upcie_ipc_fds_close(two, &ntwo);
		return err;
	case BAD_ERROR_PAST_ERRNO:
		msg->flags |= UPCIE_IPC_HDR_FLAG_ERROR;
		msg->error = 4096;
		return 0;
	case BAD_ERROR_WITHOUT_FLAG:
		msg->error = EIO;
		return 0;
	case BAD_FLAG_WITHOUT_ERROR:
		msg->flags |= UPCIE_IPC_HDR_FLAG_ERROR;
		return 0;
	case BAD_REPLY_NO_REPLY:
		msg->flags |= UPCIE_IPC_HDR_FLAG_NO_REPLY;
		return 0;
	case BAD_NOTICE_TYPE:
		notice.flags = (UPCIE_IPC_HDR_TYPE_REPLY + 1) | UPCIE_IPC_HDR_FLAG_NO_REPLY;
		return upcie_ipc_send(sock, &notice, NULL, 0);
	case BAD_NOTICE_ERROR:
		notice.flags = UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY |
			       UPCIE_IPC_HDR_FLAG_ERROR;
		notice.error = EIO;
		return upcie_ipc_send(sock, &notice, NULL, 0);
	default:
		return -EINVAL;
	}
}

/**
 * Answer CHANNEL_CREATE with twice the submission slots proposed, and with a
 * memfd and a wake socket that fit that answer, then spoil it as spoil says
 */
static int
serve_channel_create(struct upcie_ipc_channel_info *info, int *fds, uint32_t *nfds,
		     enum spoil spoil)
{
	int pair[2], type = SOCK_SEQPACKET;

	info->sq_nslots = info->sq_nslots ? 2 * info->sq_nslots : 8;
	info->cq_nslots = info->cq_nslots ? info->cq_nslots : 8;
	info->sq_slot_nbytes = UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN;
	info->cq_slot_nbytes = UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN;
	info->sq_entry_slots_max = 1;
	info->channel_id = 1;
	info->flags = 0;

	switch (spoil) {
	case SPOIL_ENTRY_SLOTS_ZERO:
		info->sq_entry_slots_max = 0;
		break;
	case SPOIL_ENTRY_SLOTS_PAST:
		info->sq_entry_slots_max = info->sq_nslots * 2;
		break;
	case SPOIL_SLOTS_ZERO:
		info->cq_nslots = 0;
		break;
	case SPOIL_SLOTS_NOT_POW2:
		info->sq_nslots = 6;
		break;
	case SPOIL_SQ_SLOT_SHORT:
		info->sq_slot_nbytes = UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN / 2;
		break;
	case SPOIL_CQ_SLOT_SHORT:
		info->cq_slot_nbytes = UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN / 2;
		break;
	case SPOIL_CQ_PAST_PROPOSAL:
		info->cq_nslots *= 2;
		break;
	case SPOIL_WAKE_STREAM:
		type = SOCK_STREAM;
		break;
	default:
		break;
	}

	fds[0] = memfd_create("upcie-test-channel", MFD_CLOEXEC);
	if ((fds[0] < 0) || ftruncate(fds[0], (off_t)upcie_ipc_channel_nbytes(info)) ||
	    socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair)) {
		return -1;
	}
	close(pair[0]);
	fds[1] = pair[1];
	*nfds = 2;

	return 0;
}

static void
serve_reply(struct upcie_ipc_hdr *msg, const struct upcie_ipc_hdr *cmd, uint32_t nbytes, int err)
{
	if (err) {
		upcie_server_reply_error(msg, cmd, err);
	} else {
		upcie_server_reply_init(msg, cmd, nbytes);
	}
}

/**
 * Answer commands until the client goes; never returns
 */
static void
serve(int sock, enum serve_mode mode)
{
	static uint8_t buf[SERVER_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report maps[SERVER_MAPS_MAX];
	struct upcie_ipc_dma_map dma[SERVER_MAPS_MAX];
	uint32_t agreed = UPCIE_IPC_MSG_NBYTES_BASE, agreed_fds = UPCIE_IPC_FDS_BASE;
	int version_done = 0, nmaps = 0, ndma = 0, nattach = 0;
	enum spoil spoil = SPOIL_NONE;
	int bar0;

	bar0 = memfd_create("upcie-test-bar0", MFD_CLOEXEC);
	if ((bar0 < 0) || ftruncate(bar0, SERVER_BAR0_NBYTES)) {
		_exit(1);
	}

	for (;;) {
		struct upcie_ipc_hdr *msg = (void *)buf;
		struct upcie_ipc_hdr req;
		int fds[UPCIE_IPC_FDS_MAX];
		uint32_t nfds = 0, reply_nfds = 0;
		int err, close_after = 0, reply_bar0 = 0;

		err = upcie_ipc_recv(sock, msg, agreed, fds, &nfds, 0);
		if (err) {
			_exit(err == -ENOTCONN ? 0 : 1);
		}
		req = *msg;

		if ((req.op == UPCIE_IPC_OP_VERSION) && (mode == SERVE_HANG_UP)) {
			_exit(0);
		}
		if ((req.op == UPCIE_IPC_OP_VERSION) && (mode == SERVE_REFUSED)) {
			upcie_server_version_refuse((void *)buf, SERVER_MSG_NBYTES_MAX,
						    SERVER_FDS_MAX, -EACCES, REFUSED_TEXT,
						    (void *)buf);
			close_after = 1;
		} else if ((req.op == UPCIE_IPC_OP_VERSION) && (mode == SERVE_SHORT_REFUSAL)) {
			upcie_server_reply_error(msg, &req, -EPROTONOSUPPORT);
			close_after = 1;
		} else if (req.op == UPCIE_IPC_OP_VERSION) {
			struct upcie_ipc_version *version = (void *)buf;

			if (mode == SERVE_OTHER_VERSION) {
				version->major = UPCIE_IPC_VERSION_MAJOR + 1;
			}
			if (mode == SERVE_REFUSE_MINOR) {
				version->minor = UPCIE_IPC_VERSION_MINOR + 1;
			}
			err = upcie_server_version_reply(
				version, SERVER_MSG_NBYTES_MAX, SERVER_FDS_MAX, SERVER_PGSIZES,
				SERVER_DOMAIN,
				(mode == SERVE_OBSERVER) ? UPCIE_IPC_VERSION_FLAG_OBSERVER : 0,
				version, &agreed, &agreed_fds);
			if (mode == SERVE_OTHER_VERSION) {
				version->major = UPCIE_IPC_VERSION_MAJOR + 1;
			}
			if (mode == SERVE_OTHER_MINOR) {
				version->minor = UPCIE_IPC_VERSION_MINOR - 1;
			}
			if (mode == SERVE_REFUSE_MINOR) {
				// As a server of the next minor version answers
				version->minor = UPCIE_IPC_VERSION_MINOR + 1;
			}
			if (mode == SERVE_LONG_DOMAIN) {
				memset(version->domain_name, 'd', sizeof(version->domain_name));
			}
			if (mode == SERVE_SHORT_VERSION) {
				version->hdr.nbytes = sizeof(version->hdr);
			}
			if (mode == SERVE_LOW_LIMITS) {
				version->msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE - 1;
			}
			if (mode == SERVE_OTHER_MAJOR_OK) {
				version->major = UPCIE_IPC_VERSION_MAJOR + 1;
			}
			if (mode == SERVE_LOW_FDS) {
				version->fds_max = UPCIE_IPC_FDS_BASE - 1;
			}
			version_done = !err;
			close_after = (err == -EPROTONOSUPPORT);
		} else if (!version_done) {
			upcie_server_reply_error(msg, &req, -EPROTO);
			close_after = 1;
		} else if ((mode == SERVE_OBSERVER) && !upcie_ipc_op_observable(req.op)) {
			upcie_server_reply_error(msg, &req, -EPERM);
		} else if ((req.op != UPCIE_IPC_OP_STATUS) && (req.op != UPCIE_IPC_OP_DOMAIN) &&
			   (req.op != UPCIE_IPC_OP_DMA_MAP) &&
			   (req.op != UPCIE_IPC_OP_DMA_UNMAP) &&
			   (req.op != UPCIE_IPC_OP_MAP_REPORT) && req.dev_index) {
			upcie_server_reply_error(msg, &req, -ENODEV);
		} else {
			switch (req.op) {
			case UPCIE_IPC_OP_DEVICE_GET_INFO: {
				struct upcie_ipc_device_info *info = (void *)buf;

				memset(&info->info, 0, sizeof(info->info));
				info->info.argsz = sizeof(info->info);
				info->info.flags = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET;
				info->info.num_regions = VFIO_PCI_NUM_REGIONS;
				info->info.num_irqs = VFIO_PCI_NUM_IRQS;
				if (spoil == SPOIL_INFO_ARGSZ_PAST) {
					info->info.argsz = sizeof(info->info) + 64;
				}
				upcie_server_reply_init(msg, &req, sizeof(*info));
				break;
			}

			case UPCIE_IPC_OP_DEVICE_GET_REGION_INFO: {
				struct upcie_ipc_region_info *ri = (void *)buf;
				size_t n;

				if (ri->info.index != VFIO_PCI_BAR0_REGION_INDEX) {
					upcie_server_reply_error(msg, &req, -EINVAL);
					break;
				}
				n = serve_region_info(ri);
				if (mode == SERVE_SHORT_REGION_INFO) {
					n = sizeof(*ri);
					ri->info.cap_offset = 0;
				}
				reply_bar0 =
					(ri->info.cap_offset != 0) || (spoil == SPOIL_REGION_FD);
				if (spoil == SPOIL_REGION_TWO_FDS) {
					reply_bar0 = 0;
					serve_two_fds(fds, &nfds);
					reply_nfds = nfds;
				}
				upcie_server_reply_init(msg, &req, n);
				break;
			}

			case UPCIE_IPC_OP_DEVICE_RESET:
				upcie_server_reply_init(msg, &req, sizeof(*msg));
				break;

			case UPCIE_IPC_OP_ATTACH: {
				// A good reply, then one malformed field after another
				struct upcie_ipc_attach *attach = (void *)buf;

				memset((uint8_t *)attach + sizeof(*msg), 0,
				       sizeof(*attach) - sizeof(*msg));
				attach->aspace_kind = UPCIE_IPC_ASPACE_KIND_NONE;
				attach->iova_policy = UPCIE_IPC_IOVA_POLICY_PHYS;
				attach->arrangement = UPCIE_IPC_ARRANGEMENT_DELEGATED;
				snprintf(attach->bdf, sizeof(attach->bdf), "0000:01:00.0");
				if (nattach == 1) {
					attach->aspace_kind = UPCIE_IPC_ASPACE_KIND_DEVICE + 1;
				} else if (nattach == 2) {
					attach->iova_policy = 0;
				} else if (nattach == 3) {
					memset(attach->bdf, 'b', sizeof(attach->bdf));
				} else if (nattach == 4) {
					attach->arrangement = UPCIE_IPC_ARRANGEMENT_MEDIATED + 1;
				} else if (nattach == 5) {
					attach->aspace_kind = UPCIE_IPC_ASPACE_KIND_NONE - 1;
				} else if (nattach == 6) {
					attach->iova_policy = UPCIE_IPC_IOVA_POLICY_ALLOC + 1;
				} else if (nattach == 7) {
					attach->arrangement = UPCIE_IPC_ARRANGEMENT_DELEGATED - 1;
				}
				if (spoil == SPOIL_ATTACH_UNANNOUNCED) {
					fds[nfds++] = open("/dev/null", O_RDONLY);
				}
				if (spoil == SPOIL_ATTACH_BAD_WITH_FD) {
					attach->aspace_kind = UPCIE_IPC_ASPACE_KIND_DEVICE + 1;
					attach->heap_nbytes = 4096;
					fds[nfds++] = open("/dev/null", O_RDONLY);
				}
				reply_nfds = nfds;
				nattach += 1;
				upcie_server_reply_init(msg, &req, sizeof(*attach));
				break;
			}

			case UPCIE_IPC_OP_DMA_MAP: {
				struct upcie_ipc_dma_map *cmd = (void *)buf;

				err = serve_dma_map(dma, &ndma, cmd, nfds);
				serve_reply(msg, &req, sizeof(*cmd), err);
				break;
			}

			case UPCIE_IPC_OP_DMA_UNMAP:
				err = serve_dma_unmap(dma, &ndma, (void *)buf);
				serve_reply(msg, &req, sizeof(*msg), err);
				break;

			case UPCIE_IPC_OP_MAP_REPORT:
				err = serve_map_report(maps, &nmaps, (void *)buf);
				serve_reply(msg, &req, sizeof(struct upcie_ipc_map_report), err);
				break;

			case UPCIE_IPC_OP_STATUS: {
				int n = serve_status(buf, agreed, maps, nmaps);

				serve_reply(msg, &req, (uint32_t)n, (n < 0) ? n : 0);
				break;
			}

			case UPCIE_IPC_OP_DOMAIN: {
				uint8_t first =
					(req.nbytes > sizeof(*msg)) ? buf[sizeof(*msg)] : 0;
				uint8_t second = (req.nbytes > sizeof(*msg) + 1)
							 ? buf[sizeof(*msg) + 1]
							 : 0;

				if (first == DOMAIN_NOTICE_FIRST) {
					// Longer than the reply the client makes room for
					uint8_t note[NOTICE_NBYTES] = {0};
					struct upcie_ipc_hdr *notice = (void *)note;

					notice->op = UPCIE_IPC_OP_DOMAIN;
					notice->nbytes = sizeof(note);
					if (upcie_server_notify(sock, notice)) {
						_exit(1);
					}
				}
				upcie_server_reply_init(msg, &req, req.nbytes);
				if (first == DOMAIN_WRONG_MSG_ID) {
					msg->msg_id += 1;
				}
				if ((first == DOMAIN_BAD_HEADER) &&
				    serve_bad_header(sock, msg, second, fds, &nfds)) {
					_exit(1);
				}
				if (first == DOMAIN_SPOIL) {
					spoil = (enum spoil)second;
				}
				if (first == DOMAIN_TWO_FDS) {
					upcie_ipc_fds_close(fds, &nfds);
					fds[0] = open("/dev/null", O_RDONLY);
					fds[1] = open("/dev/null", O_RDONLY);
					nfds = 2;
				}
				reply_nfds = nfds;
				break;
			}

			case UPCIE_IPC_OP_CHANNEL_CREATE:
				upcie_ipc_fds_close(fds, &nfds);
				if (serve_channel_create((void *)buf, fds, &nfds, spoil)) {
					_exit(1);
				}
				upcie_server_reply_init(msg, &req,
							sizeof(struct upcie_ipc_channel_info));
				reply_nfds = nfds;
				break;

			case UPCIE_IPC_OP_CHANNEL_DESTROY:
				err = (spoil == SPOIL_DESTROY_BUSY)    ? -EBUSY
				      : (spoil == SPOIL_DESTROY_NOENT) ? -ENOENT
								       : 0;
				serve_reply(msg, &req, sizeof(*msg), err);
				break;

			// An export at offset 0 comes with two descriptors, any other with none
			case UPCIE_IPC_OP_DEVICE_REGION_EXPORT:
				upcie_ipc_fds_close(fds, &nfds);
				if (!((struct upcie_ipc_region_export *)buf)->offset) {
					fds[0] = open("/dev/null", O_RDONLY);
					fds[1] = open("/dev/null", O_RDONLY);
					nfds = 2;
				}
				upcie_server_reply_init(msg, &req,
							sizeof(struct upcie_ipc_region_export));
				reply_nfds = nfds;
				break;

			default:
				upcie_server_reply_error(msg, &req, -ENOSYS);
				break;
			}
			if (req.op != UPCIE_IPC_OP_DOMAIN) {
				spoil = SPOIL_NONE;
			}
		}

		if (reply_bar0) {
			msg->nfds = 1;
			err = upcie_ipc_send(sock, msg, &bar0, 0);
		} else {
			msg->nfds = reply_nfds;
			err = upcie_ipc_send(sock, msg, reply_nfds ? fds : NULL, 0);
		}
		upcie_ipc_fds_close(fds, &nfds);
		// A client that failed on a spoiled notice may close before its reply
		if (err) {
			_exit(((err == -EPIPE) || (err == -ECONNRESET)) ? 0 : 1);
		}
		if (close_after) {
			_exit(0);
		}
	}
}

struct session {
	int sock;
	pid_t pid;
};

static void
session_start(struct session *s, enum serve_mode mode)
{
	int sv[2];

	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));

	s->pid = fork();
	assert(s->pid >= 0);
	if (!s->pid) {
		close(sv[0]);
		serve(sv[1], mode);
	}
	close(sv[1]);
	s->sock = sv[0];
}

static int
session_open(struct session *s, struct upcie_ipc_conn *conn, enum serve_mode mode)
{
	int err;

	session_start(s, mode);
	err = upcie_ipc_conn_open_sock(conn, s->sock);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_open_sock(); err(%d)\n", err);
	}

	return err;
}

static int
session_end(struct session *s)
{
	int status = 0;

	close(s->sock);
	assert(waitpid(s->pid, &status, 0) == s->pid);

	return (WIFEXITED(status) && !WEXITSTATUS(status)) ? 0 : -1;
}

/**
 * Have the server spoil its next reply other than to DOMAIN, as spoil says
 */
static int
spoil_next(struct upcie_ipc_conn *conn, enum spoil spoil)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + 2] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int err;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_SPOIL;
	buf[sizeof(*msg) + 1] = (uint8_t)spoil;
	err = upcie_ipc_conn_request(conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
	if (err) {
		printf("# FAILED: spoil(%d); err(%d)\n", spoil, err);
	}
	return err;
}

static int
test_version_agrees_on_the_smaller_limits(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	if ((conn.msg_nbytes_max != SERVER_MSG_NBYTES_MAX) || (conn.fds_max != SERVER_FDS_MAX) ||
	    (conn.major != UPCIE_IPC_VERSION_MAJOR) || (conn.minor != UPCIE_IPC_VERSION_MINOR) ||
	    (conn.pgsizes != SERVER_PGSIZES) || strcmp(conn.domain_name, SERVER_DOMAIN) ||
	    conn.flags) {
		printf("# FAILED: version gave max(%u) fds(%u) %u.%u pgsizes(0x%" PRIx64
		       ") domain(%s) flags(0x%x)\n",
		       conn.msg_nbytes_max, conn.fds_max, conn.major, conn.minor, conn.pgsizes,
		       conn.domain_name, conn.flags);
		return -1;
	}

	return session_end(&s);
}

/**
 * While the major version is 0 a server that answers with another minor
 * version speaks another protocol
 */
static int
test_another_minor_of_major_0_is_refused(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (UPCIE_IPC_VERSION_MAJOR) {
		return 0;
	}
	session_start(&s, SERVE_OTHER_MINOR);

	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if (err != -EPROTO) {
		printf("# FAILED: a server of another minor was accepted; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

/**
 * A refused client learns the minor version the server speaks
 */
static int
test_a_refused_client_learns_the_minor(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (UPCIE_IPC_VERSION_MAJOR) {
		return 0;
	}
	session_start(&s, SERVE_REFUSE_MINOR);

	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if ((err != -EPROTONOSUPPORT) || (conn.major != UPCIE_IPC_VERSION_MAJOR) ||
	    (conn.minor != UPCIE_IPC_VERSION_MINOR + 1)) {
		printf("# FAILED: refused by minor; err(%d) version(%u.%u)\n", err, conn.major,
		       conn.minor);
		return -1;
	}

	return session_end(&s);
}

/**
 * A successful reply shorter than its operation's structure, or region
 * information whose argsz claims more than arrived, is refused
 */
static int
test_short_replies_are_refused(void)
{
	uint8_t buf[REGION_INFO_NBYTES] = {0};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err, fd = -1;

	session_start(&s, SERVE_SHORT_VERSION);
	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if (err != -EPROTO) {
		printf("# FAILED: a VERSION reply of the header alone; err(%d)\n", err);
		return -1;
	}
	if (session_end(&s)) {
		return -1;
	}

	session_start(&s, SERVE_LOW_LIMITS);
	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if (err != -EPROTO) {
		printf("# FAILED: a VERSION reply with limits below the base; err(%d)\n", err);
		return -1;
	}
	if (session_end(&s)) {
		return -1;
	}

	if (session_open(&s, &conn, SERVE_SHORT_REGION_INFO)) {
		return -1;
	}
	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, (void *)buf,
					 sizeof(buf), &fd);
	if ((err != -EPROTO) || (fd != -1)) {
		printf("# FAILED: region info with argsz past what arrived; err(%d) fd(%d)\n", err,
		       fd);
		return -1;
	}

	return session_end(&s);
}

static int
test_another_major_version_is_refused(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	session_start(&s, SERVE_OTHER_VERSION);

	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if ((err != -EPROTONOSUPPORT) || (conn.major != UPCIE_IPC_VERSION_MAJOR + 1)) {
		printf("# FAILED: version to another major; err(%d) major(%u)\n", err, conn.major);
		return -1;
	}

	return session_end(&s);
}

/**
 * A peer the server does not admit learns why at VERSION, from the text after
 * the version, also though the reply is longer than the version
 */
static int
test_a_refused_peer_learns_why(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	session_start(&s, SERVE_REFUSED);

	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if ((err != -EACCES) || strcmp(conn.error_text, REFUSED_TEXT)) {
		printf("# FAILED: a refused peer; err(%d) text(%s)\n", err, conn.error_text);
		return -1;
	}

	return session_end(&s);
}

/**
 * A client that asks to be an observer refuses a server that does not make it
 * one, since it would otherwise become a client unawares
 */
static int
test_an_observer_must_be_made_one(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	session_start(&s, SERVE_CURRENT);

	err = upcie_ipc_conn_open_sock_as(&conn, s.sock, UPCIE_IPC_VERSION_FLAG_OBSERVER);
	if (err != -EPROTO) {
		printf("# FAILED: an observer made a client; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

static int
test_command_before_version_is_refused(void)
{
	struct upcie_ipc_hdr msg = {.op = UPCIE_IPC_OP_STATUS, .nbytes = sizeof(msg)};
	struct upcie_ipc_conn conn = {.msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_BASE,
				      .fds_max = UPCIE_IPC_FDS_BASE,
				      .msg_id_next = 1};
	struct session s;
	int err;

	session_start(&s, SERVE_CURRENT);
	conn.sock = s.sock;

	err = upcie_ipc_conn_request(&conn, &msg, sizeof(msg), NULL, 0, NULL, NULL);
	if (err != -EPROTO) {
		printf("# FAILED: a command before version; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

static int
test_status_lists_reported_mappings(void)
{
	static uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
	struct upcie_ipc_map_report rep = {.kind = UPCIE_IPC_MAP_KIND_HOST};
	struct upcie_ipc_status *status = NULL;
	struct upcie_ipc_status_dev *dev;
	struct upcie_ipc_status_client *client;
	struct upcie_ipc_status_map *map;
	struct upcie_ipc_conn conn = {0};
	size_t status_nbytes = 0;
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}

	for (int i = 0; i < 2; ++i) {
		rep.iova = 0x100000000ULL + i * 0x200000ULL;
		rep.nbytes = 0x200000ULL;
		err = upcie_ipc_conn_map_report(&conn, &rep);
		if (err) {
			printf("# FAILED: upcie_ipc_conn_map_report(); err(%d)\n", err);
			return -1;
		}
	}
	rep.iova = 0x100000000ULL;
	rep.removed = 1;
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_map_report(removed); err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_map_report(&conn, &rep);
	if (err != -ENOENT) {
		printf("# FAILED: removing a mapping twice; err(%d)\n", err);
		return -1;
	}

	err = upcie_ipc_conn_status(&conn, buf, sizeof(buf), &status, &status_nbytes);
	if (err) {
		printf("# FAILED: upcie_ipc_conn_status(); err(%d)\n", err);
		return -1;
	}
	if ((status->ndevs != 1) || (status->naspaces != 1) || (status->nmaps != 2) ||
	    (status->nclients != 1) || (status->pid != s.pid)) {
		printf("# FAILED: status has ndevs(%u) naspaces(%u) nmaps(%u) nclients(%u) "
		       "pid(%d)\n",
		       status->ndevs, status->naspaces, status->nmaps, status->nclients,
		       status->pid);
		return -1;
	}

	dev = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_DEV, 0);
	map = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 1);
	client = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_CLIENT, 0);
	if (strcmp(dev->bdf, "0000:00:00.0") || (dev->device_id != 0x11e8) ||
	    (map->kind != UPCIE_IPC_MAP_KIND_HOST) || (map->iova != 0x100200000ULL) ||
	    (map->client != client->id) || (client->nmaps[UPCIE_IPC_MAP_KIND_HOST] != 1) ||
	    (client->map_nbytes[UPCIE_IPC_MAP_KIND_HOST] != 0x200000ULL)) {
		printf("# FAILED: status entries do not match what was reported\n");
		return -1;
	}
	if (upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 2)) {
		printf("# FAILED: an entry past nmaps\n");
		return -1;
	}
	if ((status->domain_nbytes != sizeof(SERVER_BLOB)) ||
	    memcmp((uint8_t *)status + status->nbytes, SERVER_BLOB, sizeof(SERVER_BLOB))) {
		printf("# FAILED: the domain blob did not follow the entries\n");
		return -1;
	}

	upcie_ipc_conn_close(&conn);
	s.sock = -1;
	return session_end(&s);
}

static int
test_domain_echoes_long_messages_and_fds(void)
{
	static uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
	const size_t nbytes = 8000;
	struct upcie_ipc_hdr *msg = (void *)buf;
	int pipefd[2], fds[UPCIE_IPC_FDS_MAX];
	struct upcie_ipc_conn conn = {0};
	uint32_t nfds = 0;
	struct session s;
	char c = 0;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	assert(!pipe(pipefd));

	memset(buf, 0, sizeof(buf));
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = nbytes;
	for (size_t i = sizeof(*msg); i < nbytes; ++i) {
		buf[i] = (uint8_t)(i * 7);
	}

	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), &pipefd[1], 1, fds, &nfds);
	if (err || (msg->nbytes != nbytes) || (nfds != 1)) {
		printf("# FAILED: domain echo; err(%d) nbytes(%u) nfds(%u)\n", err, msg->nbytes,
		       nfds);
		return -1;
	}
	for (size_t i = sizeof(*msg); i < nbytes; ++i) {
		if (buf[i] != (uint8_t)(i * 7)) {
			printf("# FAILED: domain echo differs at byte %zu\n", i);
			return -1;
		}
	}
	if ((write(fds[0], "x", 1) != 1) || (read(pipefd[0], &c, 1) != 1) || (c != 'x')) {
		printf("# FAILED: the echoed descriptor is not the pipe that was sent\n");
		return -1;
	}
	upcie_ipc_fds_close(fds, &nfds);
	close(pipefd[0]);
	close(pipefd[1]);

	memset(msg, 0, sizeof(*msg));
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = conn.msg_nbytes_max + 1;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
	if (err != -EMSGSIZE) {
		printf("# FAILED: a command longer than agreed; err(%d)\n", err);
		return -1;
	}
	msg->nbytes = sizeof(*msg);
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), fds, SERVER_FDS_MAX + 1, NULL, NULL);
	if (err != -EMSGSIZE) {
		printf("# FAILED: more descriptors than agreed; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

static int
test_reply_to_another_command_is_refused(void)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_WRONG_MSG_ID;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
	if (err != -EPROTO) {
		printf("# FAILED: a reply with another msg_id; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

/**
 * A reply whose errno and FLAG_ERROR disagree, a reply with FLAG_NO_REPLY,
 * and a notice of an undefined type or with FLAG_ERROR fail the request
 */
static int
test_malformed_headers_are_refused(void)
{
	for (uint8_t which = BAD_ERROR_WITHOUT_FLAG; which <= BAD_NOTICE_ERROR; ++which) {
		uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
		struct upcie_ipc_hdr *msg = (void *)buf;
		struct upcie_ipc_conn conn = {0};
		struct session s;
		int err;

		if (session_open(&s, &conn, SERVE_CURRENT)) {
			return -1;
		}
		msg->op = UPCIE_IPC_OP_DOMAIN;
		msg->nbytes = sizeof(buf);
		buf[sizeof(*msg)] = DOMAIN_BAD_HEADER;
		buf[sizeof(*msg) + 1] = which;
		err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
		if (session_end(&s) || (err != -EPROTO)) {
			printf("# FAILED: bad header(%u); err(%d)\n", which, err);
			return -1;
		}
	}

	return 0;
}

/**
 * The descriptors of a failed reply, of a reply to another command, and of a
 * notice are closed, and an errno past 4095 is no errno
 */
static int
test_descriptors_of_refused_messages_are_closed(void)
{
	const struct {
		uint8_t which;
		int expect;
	} cases[] = {{BAD_ERROR_WITH_FDS, -EIO},
		     {BAD_OTHER_OP_WITH_FDS, -EPROTO},
		     {BAD_NOTICE_WITH_FDS, 0},
		     {BAD_ERROR_PAST_ERRNO, -EPROTO}};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
		struct upcie_ipc_hdr *msg = (void *)buf;
		struct upcie_ipc_conn conn = {0};
		int fds[UPCIE_IPC_FDS_MAX];
		uint32_t nfds = 0;
		struct session s;
		int err, before;

		if (session_open(&s, &conn, SERVE_CURRENT)) {
			return -1;
		}
		before = nfds_open();
		msg->op = UPCIE_IPC_OP_DOMAIN;
		msg->nbytes = sizeof(buf);
		buf[sizeof(*msg)] = DOMAIN_BAD_HEADER;
		buf[sizeof(*msg) + 1] = cases[i].which;
		err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, fds, &nfds);
		if ((err != cases[i].expect) || nfds || (nfds_open() != before)) {
			printf("# FAILED: bad header(%u); err(%d) nfds(%u) open(%d of %d)\n",
			       cases[i].which, err, nfds, nfds_open(), before);
			session_end(&s);
			return -1;
		}
		if (session_end(&s)) {
			return -1;
		}
	}

	return 0;
}

/**
 * A request that would receive descriptors without their count is refused
 * before it is sent
 */
static int
test_descriptors_need_their_count(void)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct upcie_ipc_conn conn = {0};
	int fds[UPCIE_IPC_FDS_MAX];
	struct session s;
	int err, before;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	before = nfds_open();
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_TWO_FDS;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, fds, NULL);
	if ((err != -EINVAL) || (nfds_open() != before)) {
		printf("# FAILED: descriptors without a count; err(%d) open(%d of %d)\n", err,
		       nfds_open(), before);
		session_end(&s);
		return -1;
	}

	return session_end(&s);
}

/**
 * A successful VERSION reply of another major version, or with fewer
 * descriptors than the base, is refused; a refusal of the header alone, a
 * reply of the header alone, or no reply tells no version
 */
static int
test_version_replies_outside_the_rules_are_refused(void)
{
	const struct {
		enum serve_mode mode;
		int expect;
	} cases[] = {{SERVE_OTHER_MAJOR_OK, -EPROTO},
		     {SERVE_LOW_FDS, -EPROTO},
		     {SERVE_SHORT_REFUSAL, -EPROTONOSUPPORT},
		     {SERVE_SHORT_VERSION, -EPROTO},
		     {SERVE_HANG_UP, -ENOTCONN}};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		struct upcie_ipc_conn conn = {0};
		struct session s;
		int err;

		session_start(&s, cases[i].mode);
		err = upcie_ipc_conn_open_sock(&conn, s.sock);
		if (session_end(&s) || (err != cases[i].expect)) {
			printf("# FAILED: mode(%d); err(%d)\n", cases[i].mode, err);
			return -1;
		}
		// Only a reply of the other modes carries a version
		if ((cases[i].mode != SERVE_OTHER_MAJOR_OK) && (cases[i].mode != SERVE_LOW_FDS) &&
		    (conn.major || conn.minor)) {
			printf("# FAILED: mode(%d) gave version(%u.%u)\n", cases[i].mode,
			       conn.major, conn.minor);
			return -1;
		}
	}

	return 0;
}

/**
 * A reply to CHANNEL_CREATE with a geometry outside the rules, more
 * completion slots than proposed, or a wake socket of another type is refused
 */
static int
test_channel_replies_outside_the_rules_are_refused(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	for (int spoil = SPOIL_ENTRY_SLOTS_ZERO; spoil <= SPOIL_WAKE_STREAM; ++spoil) {
		struct upcie_ipc_channel chan = {0};
		int err;

		if (spoil_next(&conn, (enum spoil)spoil)) {
			return -1;
		}
		err = upcie_ipc_conn_channel_create(&conn, 0, 0, 8, &chan);
		if ((err != -EPROTO) || chan.mem || (chan.wake_fd != -1)) {
			printf("# FAILED: spoil(%d); err(%d)\n", spoil, err);
			if (!err) {
				upcie_ipc_conn_channel_destroy(&conn, &chan);
			}
			session_end(&s);
			return -1;
		}
	}

	return session_end(&s);
}

/**
 * A channel the server did not destroy stays mapped; one the server does not
 * know is unmapped
 */
static int
test_a_channel_the_server_did_not_destroy_stays_mapped(void)
{
	struct upcie_ipc_channel chan = {0};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	if (upcie_ipc_conn_channel_create(&conn, 0, 0, 8, &chan) ||
	    spoil_next(&conn, SPOIL_DESTROY_BUSY)) {
		session_end(&s);
		return -1;
	}
	err = upcie_ipc_conn_channel_destroy(&conn, &chan);
	if ((err != -EBUSY) || !chan.mem || (chan.wake_fd < 0)) {
		printf("# FAILED: a refused destroy; err(%d) mem(%p) wake_fd(%d)\n", err, chan.mem,
		       chan.wake_fd);
		upcie_ipc_channel_unmap(&chan);
		session_end(&s);
		return -1;
	}
	if (spoil_next(&conn, SPOIL_DESTROY_NOENT)) {
		upcie_ipc_channel_unmap(&chan);
		session_end(&s);
		return -1;
	}
	err = upcie_ipc_conn_channel_destroy(&conn, &chan);
	if ((err != -ENOENT) || chan.mem || (chan.wake_fd != -1)) {
		printf("# FAILED: a destroy of an unknown channel; err(%d)\n", err);
		upcie_ipc_channel_unmap(&chan);
		session_end(&s);
		return -1;
	}

	return session_end(&s);
}

/**
 * Device information whose argsz claims more than arrived, and region
 * information with two descriptors, are refused; one too long for the room
 * closes the descriptor that came with it
 */
static int
test_info_replies_outside_the_rules_are_refused(void)
{
	uint8_t buf[REGION_INFO_NBYTES + 64] = {0};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err, fd = -1;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	if (spoil_next(&conn, SPOIL_INFO_ARGSZ_PAST)) {
		goto fail;
	}
	err = upcie_ipc_conn_device_info(&conn, 0, (void *)buf,
					 sizeof(struct vfio_device_info) + 64);
	if (err != -EPROTO) {
		printf("# FAILED: device info with argsz past the reply; err(%d)\n", err);
		goto fail;
	}
	if (spoil_next(&conn, SPOIL_REGION_TWO_FDS)) {
		goto fail;
	}
	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, (void *)buf,
					 REGION_INFO_NBYTES, &fd);
	if ((err != -EPROTO) || (fd != -1)) {
		printf("# FAILED: region info with two descriptors; err(%d) fd(%d)\n", err, fd);
		goto fail;
	}
	if (spoil_next(&conn, SPOIL_REGION_FD)) {
		goto fail;
	}
	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, (void *)buf,
					 sizeof(struct vfio_region_info), &fd);
	if ((err != -ENOSPC) || (fd != -1)) {
		printf("# FAILED: region info past the room; err(%d) fd(%d)\n", err, fd);
		goto fail;
	}

	return session_end(&s);
fail:
	if (fd >= 0) {
		close(fd);
	}
	session_end(&s);
	return -1;
}

/**
 * A reply to CHANNEL_CREATE with more slots than proposed is refused, and
 * the channel is destroyed
 */
static int
test_more_slots_than_proposed_are_refused(void)
{
	struct upcie_ipc_channel chan = {0};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	err = upcie_ipc_conn_channel_create(&conn, 0, 8, 8, &chan);
	if (err != -EPROTO) {
		printf("# FAILED: a submission ring of 16 slots for 8 proposed; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_channel_create(&conn, 0, 0, 8, &chan);
	if (err) {
		printf("# FAILED: the server's choice of slots; err(%d)\n", err);
		return -1;
	}
	upcie_ipc_conn_channel_destroy(&conn, &chan);

	return session_end(&s);
}

/**
 * A reply with more descriptors than agreed is refused, and none of them
 * stays open
 */
static int
test_more_descriptors_than_agreed_are_refused(void)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int fds[UPCIE_IPC_FDS_MAX];
	struct upcie_ipc_conn conn = {0};
	uint32_t nfds = 0;
	struct session s;
	int err, before;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_TWO_FDS;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, fds, &nfds);
	if (err || (nfds != 2)) {
		printf("# FAILED: two descriptors where eight are agreed; err(%d) nfds(%u)\n", err,
		       nfds);
		return -1;
	}
	upcie_ipc_fds_close(fds, &nfds);

	before = nfds_open();
	conn.fds_max = 1;
	memset(buf, 0, sizeof(buf));
	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_TWO_FDS;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, fds, &nfds);
	if ((err != -EPROTO) || nfds || (nfds_open() != before)) {
		printf("# FAILED: two descriptors where one is agreed; err(%d) nfds(%u) open(%d "
		       "of "
		       "%d)\n",
		       err, nfds, nfds_open(), before);
		return -1;
	}

	if (session_end(&s)) {
		return -1;
	}

	// A notice taken by itself is held to the same agreement
	{
		struct upcie_ipc_hdr notice = {.op = UPCIE_IPC_OP_DOMAIN,
					       .flags = UPCIE_IPC_HDR_FLAG_NO_REPLY,
					       .nbytes = sizeof(notice),
					       .nfds = 2};
		struct upcie_ipc_conn nc = {.fds_max = 1,
					    .msg_nbytes_max = UPCIE_IPC_MSG_NBYTES_MAX};
		int sv[2], two[2];

		if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) || pipe(two)) {
			return -1;
		}
		before = nfds_open();
		err = upcie_ipc_send(sv[0], &notice, two, 0);
		nc.sock = sv[1];
		if (!err) {
			err = upcie_ipc_conn_notice_take(&nc);
		}
		close(two[0]);
		close(two[1]);
		if ((err != -EPROTO) || (nfds_open() != before - 2)) {
			printf("# FAILED: a notice with two descriptors where one is agreed; "
			       "err(%d) "
			       "open(%d of %d)\n",
			       err, nfds_open(), before - 2);
			return -1;
		}
		close(sv[0]);
		close(sv[1]);
	}

	return 0;
}

struct notices {
	int count;
	uint32_t flags;
	uint32_t msg_id;
	uint32_t nbytes;
};

static void
notice_count(void *arg, const struct upcie_ipc_hdr *msg)
{
	struct notices *n = arg;

	n->count += 1;
	n->flags = msg->flags;
	n->msg_id = msg->msg_id;
	n->nbytes = msg->nbytes;
}

static int
test_notice_arrives_before_the_reply(void)
{
	uint8_t buf[sizeof(struct upcie_ipc_hdr) + 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct upcie_ipc_conn conn = {0};
	struct notices n = {0};
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	conn.notice = notice_count;
	conn.notice_arg = &n;

	msg->op = UPCIE_IPC_OP_DOMAIN;
	msg->nbytes = sizeof(buf);
	buf[sizeof(*msg)] = DOMAIN_NOTICE_FIRST;
	err = upcie_ipc_conn_request(&conn, msg, sizeof(buf), NULL, 0, NULL, NULL);
	if (err || (n.count != 1) ||
	    (n.flags != (UPCIE_IPC_HDR_TYPE_COMMAND | UPCIE_IPC_HDR_FLAG_NO_REPLY)) || n.msg_id ||
	    (n.nbytes != NOTICE_NBYTES) || (msg->flags != UPCIE_IPC_HDR_TYPE_REPLY)) {
		printf("# FAILED: notice; err(%d) count(%d) flags(0x%x) msg_id(%u) nbytes(%u)\n",
		       err, n.count, n.flags, n.msg_id, n.nbytes);
		return -1;
	}

	return session_end(&s);
}

static int
test_observer_reads_and_changes_nothing(void)
{
	static uint8_t buf[UPCIE_IPC_MSG_NBYTES_MAX];
	struct upcie_ipc_heap_alloc alloc = {
		.hdr = {.op = UPCIE_IPC_OP_HEAP_ALLOC, .nbytes = sizeof(alloc)},
		.nbytes = 4096,
	};
	struct upcie_ipc_status *status = NULL;
	struct upcie_ipc_conn conn = {0};
	size_t status_nbytes = 0;
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_OBSERVER)) {
		return -1;
	}
	if (!(conn.flags & UPCIE_IPC_VERSION_FLAG_OBSERVER)) {
		printf("# FAILED: version did not say observer; flags(0x%x)\n", conn.flags);
		return -1;
	}

	err = upcie_ipc_conn_request(&conn, &alloc.hdr, sizeof(alloc), NULL, 0, NULL, NULL);
	if (err != -EPERM) {
		printf("# FAILED: an observer allocated; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_status(&conn, buf, sizeof(buf), &status, &status_nbytes);
	if (err) {
		printf("# FAILED: an observer read no status; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

static int
test_device_info_and_unknown_device(void)
{
	struct vfio_device_info info = {0};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}

	err = upcie_ipc_conn_device_info(&conn, 0, &info, sizeof(info));
	if (err || (info.num_regions != VFIO_PCI_NUM_REGIONS) ||
	    (info.num_irqs != VFIO_PCI_NUM_IRQS) || !(info.flags & VFIO_DEVICE_FLAGS_PCI)) {
		printf("# FAILED: device info; err(%d) regions(%u) irqs(%u) flags(0x%x)\n", err,
		       info.num_regions, info.num_irqs, info.flags);
		return -1;
	}
	err = upcie_ipc_conn_device_info(&conn, 1, &info, sizeof(info));
	if (err != -ENODEV) {
		printf("# FAILED: info of a device the server lacks; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_device_reset(&conn, 0);
	if (err) {
		printf("# FAILED: reset; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

/**
 * An export answered with other than one descriptor is malformed, and the
 * descriptors that came are closed
 */
static int
test_an_export_takes_one_descriptor(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err, fd = 0;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	for (uint64_t offset = 0; offset < 2; ++offset) {
		int before = nfds_open();

		err = upcie_ipc_conn_region_export(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, offset,
						   4096, &fd);
		if ((err != -EPROTO) || (fd != -1)) {
			printf("# FAILED: offset(%" PRIu64 "); err(%d) fd(%d)\n", offset, err, fd);
			return -1;
		}
		if (nfds_open() != before) {
			printf("# FAILED: offset(%" PRIu64 "); descriptors left open\n", offset);
			return -1;
		}
	}

	return session_end(&s);
}

/**
 * Region information that does not fit says how much room it needs; asked
 * again with that room, it carries the sparse mmap capability and the BAR's
 * descriptor
 */
static int
test_region_info_grows_to_argsz(void)
{
	uint8_t buf[REGION_INFO_NBYTES] = {0};
	struct vfio_region_info *info = (void *)buf;
	struct vfio_region_info_cap_sparse_mmap *sparse;
	struct upcie_ipc_conn conn = {0};
	struct session s;
	struct stat st;
	int err, fd;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}

	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, info, sizeof(*info),
					 &fd);
	if ((err != -ENOSPC) || (info->argsz != REGION_INFO_NBYTES) || (fd != -1)) {
		printf("# FAILED: short region info; err(%d) argsz(%u) fd(%d)\n", err, info->argsz,
		       fd);
		return -1;
	}

	err = upcie_ipc_conn_region_info(&conn, 0, VFIO_PCI_BAR0_REGION_INDEX, info, info->argsz,
					 &fd);
	if (err || (fd < 0) || !(info->flags & VFIO_REGION_INFO_FLAG_MMAP) ||
	    (info->size != SERVER_BAR0_NBYTES) || (info->cap_offset != sizeof(*info))) {
		printf("# FAILED: region info; err(%d) fd(%d) flags(0x%x) cap_offset(%u)\n", err,
		       fd, info->flags, info->cap_offset);
		return -1;
	}
	sparse = (void *)(buf + info->cap_offset);
	if ((sparse->header.id != VFIO_REGION_INFO_CAP_SPARSE_MMAP) || (sparse->nr_areas != 1) ||
	    (sparse->areas[0].offset != 0x2000)) {
		printf("# FAILED: the sparse mmap capability did not arrive\n");
		return -1;
	}
	if (fstat(fd, &st) || (st.st_size != SERVER_BAR0_NBYTES)) {
		printf("# FAILED: the descriptor is not the BAR\n");
		return -1;
	}
	close(fd);

	return session_end(&s);
}

/**
 * DMA_MAP refuses a range that overlaps a mapping, and DMA_UNMAP removes only
 * the mapping its region handle names
 */
static int
test_dma_map_overlap_and_unmap_by_region(void)
{
	struct upcie_ipc_dma_map map = {
		.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
		.address = 0x200000,
		.size = 0x200000,
		.page_size = 4096,
	};
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err, memfd;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	memfd = memfd_create("upcie-test-dma", MFD_CLOEXEC);
	assert((memfd >= 0) && !ftruncate(memfd, 0x400000));

	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	if (err) {
		printf("# FAILED: dma map; err(%d)\n", err);
		return -1;
	}
	map.address = 0x300000;
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	if (err != -EEXIST) {
		printf("# FAILED: an overlapping dma map; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&conn, map.region + 1);
	if (err != -ENOENT) {
		printf("# FAILED: unmap of no mapping; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_unmap(&conn, map.region);
	if (err) {
		printf("# FAILED: unmap; err(%d)\n", err);
		return -1;
	}
	err = upcie_ipc_conn_dma_map(&conn, &map, memfd);
	if (err) {
		printf("# FAILED: dma map after the unmap; err(%d)\n", err);
		return -1;
	}
	close(memfd);

	return session_end(&s);
}

/**
 * A status from a later version, with every entry and the header 8 bytes
 * longer, reads by the lengths it gives; one with a shorter entry is refused
 */
static int
test_status_of_another_version(void)
{
	static uint8_t buf[4096];
	struct upcie_ipc_status *status = (void *)buf;
	struct upcie_ipc_status_map *map;
	size_t nbytes;

	memset(buf, 0, sizeof(buf));
	status->hdr_nbytes = sizeof(*status) + 8;
	status->dev_nbytes = sizeof(struct upcie_ipc_status_dev) + 8;
	status->aspace_nbytes = sizeof(struct upcie_ipc_status_aspace) + 8;
	status->map_nbytes = sizeof(struct upcie_ipc_status_map) + 8;
	status->client_nbytes = sizeof(struct upcie_ipc_status_client) + 8;
	status->ndevs = 1;
	status->naspaces = 1;
	status->nmaps = 2;
	status->nclients = 1;
	status->nbytes = status->hdr_nbytes + status->dev_nbytes + status->aspace_nbytes +
			 2 * status->map_nbytes + status->client_nbytes;
	nbytes = status->nbytes;

	map = (void *)(buf + status->hdr_nbytes + status->dev_nbytes + status->aspace_nbytes +
		       status->map_nbytes);
	map->iova = 0xfeed000;

	if (upcie_ipc_status_check(status, nbytes)) {
		printf("# FAILED: a status with longer entries was refused\n");
		return -1;
	}
	map = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 1);
	if (map->iova != 0xfeed000) {
		printf("# FAILED: the second mapping read 0x%" PRIx64 "\n", map->iova);
		return -1;
	}
	if (!upcie_ipc_status_check(status, nbytes - 1)) {
		printf("# FAILED: a status cut short was accepted\n");
		return -1;
	}
	status->map_nbytes = sizeof(struct upcie_ipc_status_map) - 8;
	if (!upcie_ipc_status_check(status, nbytes)) {
		printf("# FAILED: a status with shorter entries was accepted\n");
		return -1;
	}

	return 0;
}

static int
test_unterminated_domain_name_is_refused(void)
{
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int err;

	session_start(&s, SERVE_LONG_DOMAIN);
	err = upcie_ipc_conn_open_sock(&conn, s.sock);
	if (err != -EPROTO) {
		printf("# FAILED: a domain name with no NUL; err(%d)\n", err);
		return -1;
	}

	return session_end(&s);
}

static int
test_attach_with_unknown_values_is_refused(void)
{
	const char *cases[] = {"a good reply",
			       "an unknown aspace_kind",
			       "an unknown iova_policy",
			       "a bdf with no NUL",
			       "an unknown arrangement",
			       "an aspace_kind below the first",
			       "an iova_policy past the last",
			       "an arrangement below the first"};
	const char *spoiled[] = {"a descriptor no field announces",
				 "an unknown aspace_kind with the heap's descriptor"};
	const enum spoil spoils[] = {SPOIL_ATTACH_UNANNOUNCED, SPOIL_ATTACH_BAD_WITH_FD};
	struct upcie_ipc_attach attach;
	struct upcie_ipc_conn conn = {0};
	struct session s;
	int heap_fd, aspace_fd;

	if (session_open(&s, &conn, SERVE_CURRENT)) {
		return -1;
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int err = upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);

		if (err != (i ? -EPROTO : 0)) {
			printf("# FAILED: %s; err(%d)\n", cases[i], err);
			return -1;
		}
	}
	for (size_t i = 0; i < sizeof(spoils) / sizeof(spoils[0]); ++i) {
		int err = spoil_next(&conn, spoils[i]);

		err = err ? err : upcie_ipc_conn_attach(&conn, 0, &attach, &heap_fd, &aspace_fd);
		if ((err != -EPROTO) || (heap_fd != -1)) {
			printf("# FAILED: %s; err(%d)\n", spoiled[i], err);
			return -1;
		}
	}

	return session_end(&s);
}

static int
test_strings_end_within_their_array(void)
{
	char str[8];

	memset(str, 'x', sizeof(str));
	if (upcie_ipc_str_check(str, sizeof(str)) != -EPROTO) {
		printf("# FAILED: an array with no NUL passed\n");
		return -1;
	}
	upcie_ipc_str_pad(str, sizeof(str));
	if ((strnlen(str, sizeof(str)) != sizeof(str) - 1) ||
	    upcie_ipc_str_check(str, sizeof(str))) {
		printf("# FAILED: padding a full array\n");
		return -1;
	}

	memset(str, 'y', sizeof(str));
	str[2] = '\0';
	upcie_ipc_str_pad(str, sizeof(str));
	for (size_t i = 2; i < sizeof(str); ++i) {
		if (str[i]) {
			printf("# FAILED: byte %zu after the string is 0x%x\n", i, str[i]);
			return -1;
		}
	}

	return 0;
}

/**
 * A status of version 0.1 read by a side whose mapping entry has a field
 * appended: the field reads as zero, and the next entry is not read into it
 */
static int
test_short_status_entries_read_as_zero(void)
{
	struct map_later {
		struct upcie_ipc_status_map map;
		uint64_t appended;
	} out;
	static uint8_t buf[4096];
	struct upcie_ipc_status *status = (void *)buf;
	struct upcie_ipc_status_map *map;

	memset(buf, 0, sizeof(buf));
	if (upcie_ipc_status_init(status, sizeof(buf), 0, 1, 2, 0)) {
		return -1;
	}
	map = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 0);
	map->iova = 0xa000;
	map = upcie_ipc_status_entry(status, UPCIE_IPC_STATUS_PART_MAP, 1);
	map->iova = 0xb000;

	memset(&out, 0xff, sizeof(out));
	if (upcie_ipc_status_check(status, status->nbytes) ||
	    upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_MAP, 0, &out, sizeof(out)) ||
	    (out.map.iova != 0xa000) || out.appended) {
		printf("# FAILED: iova(0x%" PRIx64 ") appended(0x%" PRIx64 ")\n", out.map.iova,
		       out.appended);
		return -1;
	}
	if (upcie_ipc_status_entry_copy(status, UPCIE_IPC_STATUS_PART_MAP, 2, &out, sizeof(out)) !=
	    -ENOENT) {
		printf("# FAILED: an entry past the last\n");
		return -1;
	}
	status->map_nbytes = UPCIE_IPC_STATUS_MAP_NBYTES_MIN - 8;
	if (!upcie_ipc_status_check(status, status->nbytes)) {
		printf("# FAILED: an entry shorter than in 0.1 was accepted\n");
		return -1;
	}

	return 0;
}

/**
 * Send a message of nbytes whose header says hdr_nfds, with nfds copies of fd
 * attached, bypassing upcie_ipc_send()'s checks
 */
static int
send_raw(int sock, uint32_t nbytes, uint32_t hdr_nfds, int fd, uint32_t nfds)
{
	char control[CMSG_SPACE(sizeof(int) * 16)] = {0};
	uint8_t buf[256] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	struct iovec iov = {.iov_base = buf, .iov_len = nbytes};
	struct msghdr hdr = {.msg_iov = &iov, .msg_iovlen = 1};

	msg->nbytes = nbytes;
	msg->nfds = hdr_nfds;
	if (nfds) {
		struct cmsghdr *cmsg;

		hdr.msg_control = control;
		hdr.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
		cmsg = CMSG_FIRSTHDR(&hdr);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
		for (uint32_t i = 0; i < nfds; ++i) {
			memcpy(CMSG_DATA(cmsg) + i * sizeof(int), &fd, sizeof(fd));
		}
	}

	return (sendmsg(sock, &hdr, 0) == (ssize_t)nbytes) ? 0 : -errno;
}

/**
 * A message cut short, with descriptors its header does not count, or with
 * more descriptors than the receiver takes is refused with -EPROTO, and
 * nothing that came with it stays open; descriptors received are
 * close-on-exec
 */
static int
test_cut_messages_are_refused(void)
{
	const struct {
		const char *name;
		uint32_t nbytes, hdr_nfds, nfds;
		size_t buf_nbytes;
	} cases[] = {
		{"data longer than the buffer", 128, 0, 0, 64},
		{"a descriptor the header does not count", 64, 0, 1, 64},
		{"fewer descriptors than the header counts", 64, 2, 1, 64},
		{"more descriptors than the receiver takes", 64, 12, 12, 64},
	};
	uint64_t buf[256 / 8];
	int fds[UPCIE_IPC_FDS_MAX], sv[2], fd, before, err;
	uint32_t nfds = 0;

	assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
	fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	assert(fd >= 0);
	before = nfds_open();

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		err = send_raw(sv[0], cases[i].nbytes, cases[i].hdr_nfds, fd, cases[i].nfds);
		if (!err) {
			err = upcie_ipc_recv(sv[1], (void *)buf, cases[i].buf_nbytes, fds, &nfds,
					     0);
		}
		if ((err != -EPROTO) || nfds || (nfds_open() != before)) {
			printf("# FAILED: %s; err(%d) nfds(%u) open(%d of %d)\n", cases[i].name,
			       err, nfds, nfds_open(), before);
			return -1;
		}
	}

	err = send_raw(sv[0], 64, 1, fd, 1);
	if (!err) {
		err = upcie_ipc_recv(sv[1], (void *)buf, sizeof(buf), fds, &nfds, 0);
	}
	if (err || (nfds != 1) || !(fcntl(fds[0], F_GETFD) & FD_CLOEXEC)) {
		printf("# FAILED: a good message; err(%d) nfds(%u)\n", err, nfds);
		return -1;
	}
	upcie_ipc_fds_close(fds, &nfds);

	close(fd);
	close(sv[0]);
	close(sv[1]);
	return 0;
}

/**
 * A client trusts a server of root or of its own user, and no other
 */
static int
test_a_client_trusts_root_and_itself(void)
{
	uid_t other = geteuid() + 1;

	if (!upcie_ipc_server_trusted(0) || !upcie_ipc_server_trusted(geteuid()) ||
	    (other && upcie_ipc_server_trusted(other))) {
		printf("# FAILED: trust of uid 0, %u, %u\n", (unsigned)geteuid(), (unsigned)other);
		return -1;
	}

	return 0;
}

/**
 * The shortest length of each status entry is its size in version 0.1, so
 * while the version is 0.1 it is the size
 */
static int
test_status_minimums_are_the_sizes(void)
{
	if (UPCIE_IPC_VERSION_MAJOR || (UPCIE_IPC_VERSION_MINOR != 1)) {
		return 0;
	}
	if ((UPCIE_IPC_STATUS_HDR_NBYTES_MIN != sizeof(struct upcie_ipc_status)) ||
	    (UPCIE_IPC_STATUS_DEV_NBYTES_MIN != sizeof(struct upcie_ipc_status_dev)) ||
	    (UPCIE_IPC_STATUS_ASPACE_NBYTES_MIN != sizeof(struct upcie_ipc_status_aspace)) ||
	    (UPCIE_IPC_STATUS_MAP_NBYTES_MIN != sizeof(struct upcie_ipc_status_map)) ||
	    (UPCIE_IPC_STATUS_CLIENT_NBYTES_MIN != sizeof(struct upcie_ipc_status_client))) {
		printf("# FAILED: a status minimum differs from its size in 0.1\n");
		return -1;
	}

	return 0;
}

static int
test_info_cap_chain_is_checked(void)
{
	struct {
		const char *what;
		uint32_t first, next_a, next_b;
		size_t nbytes;
		int expect;
	} cases[] = {
		{"a chain of two", 24, 40, 0, 64, 0},
		{"no chain", 0, 0, 0, 64, ENOENT},
		{"a loop", 24, 24, 0, 64, EPROTO},
		{"a step back", 24, 40, 24, 64, EPROTO},
		{"an unaligned capability", 28, 0, 0, 64, EPROTO},
		{"a capability past the end", 64, 0, 0, 64, EPROTO},
		{"a header cut by the end", 24, 56, 0, 60, EPROTO},
		{"a next past the end of the wanted one", 24, 40, 72, 64, EPROTO},
	};
	uint64_t buf[64 / 8];

	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
		struct upcie_ipc_info_cap_hdr *a = (void *)((uint8_t *)buf + 24);
		struct upcie_ipc_info_cap_hdr *b = (void *)((uint8_t *)buf + 40);
		const struct upcie_ipc_info_cap_hdr *cap;
		size_t cap_nbytes = 0;

		memset(buf, 0, sizeof(buf));
		*a = (struct upcie_ipc_info_cap_hdr){.id = 0x8000, .next = cases[i].next_a};
		*b = (struct upcie_ipc_info_cap_hdr){.id = 0x8001, .next = cases[i].next_b};
		errno = 0;
		cap = upcie_ipc_info_cap(buf, cases[i].nbytes, cases[i].first, 0x8001,
					 &cap_nbytes);
		if (cases[i].expect ? (cap || (errno != cases[i].expect))
				    : ((cap != b) || (cap_nbytes != 24))) {
			printf("# FAILED: %s gave %p, errno(%d), nbytes(%zu)\n", cases[i].what,
			       (const void *)cap, errno, cap_nbytes);
			return -1;
		}
	}

	return 0;
}

int
main(void)
{
	struct {
		const char *name;
		int (*fn)(void);
	} tests[] = {
		{"version_agrees_on_the_smaller_limits",
		 test_version_agrees_on_the_smaller_limits},
		{"short_replies_are_refused", test_short_replies_are_refused},
		{"another_major_version_is_refused", test_another_major_version_is_refused},
		{"another_minor_of_major_0_is_refused", test_another_minor_of_major_0_is_refused},
		{"a_refused_client_learns_the_minor", test_a_refused_client_learns_the_minor},
		{"a_refused_peer_learns_why", test_a_refused_peer_learns_why},
		{"an_observer_must_be_made_one", test_an_observer_must_be_made_one},
		{"unterminated_domain_name_is_refused", test_unterminated_domain_name_is_refused},
		{"attach_with_unknown_values_is_refused",
		 test_attach_with_unknown_values_is_refused},
		{"strings_end_within_their_array", test_strings_end_within_their_array},
		{"cut_messages_are_refused", test_cut_messages_are_refused},
		{"short_status_entries_read_as_zero", test_short_status_entries_read_as_zero},
		{"command_before_version_is_refused", test_command_before_version_is_refused},
		{"status_lists_reported_mappings", test_status_lists_reported_mappings},
		{"domain_echoes_long_messages_and_fds", test_domain_echoes_long_messages_and_fds},
		{"more_descriptors_than_agreed_are_refused",
		 test_more_descriptors_than_agreed_are_refused},
		{"reply_to_another_command_is_refused", test_reply_to_another_command_is_refused},
		{"malformed_headers_are_refused", test_malformed_headers_are_refused},
		{"more_slots_than_proposed_are_refused",
		 test_more_slots_than_proposed_are_refused},
		{"descriptors_of_refused_messages_are_closed",
		 test_descriptors_of_refused_messages_are_closed},
		{"descriptors_need_their_count", test_descriptors_need_their_count},
		{"version_replies_outside_the_rules_are_refused",
		 test_version_replies_outside_the_rules_are_refused},
		{"channel_replies_outside_the_rules_are_refused",
		 test_channel_replies_outside_the_rules_are_refused},
		{"a_channel_the_server_did_not_destroy_stays_mapped",
		 test_a_channel_the_server_did_not_destroy_stays_mapped},
		{"info_replies_outside_the_rules_are_refused",
		 test_info_replies_outside_the_rules_are_refused},
		{"notice_arrives_before_the_reply", test_notice_arrives_before_the_reply},
		{"observer_reads_and_changes_nothing", test_observer_reads_and_changes_nothing},
		{"device_info_and_unknown_device", test_device_info_and_unknown_device},
		{"an_export_takes_one_descriptor", test_an_export_takes_one_descriptor},
		{"region_info_grows_to_argsz", test_region_info_grows_to_argsz},
		{"dma_map_overlap_and_unmap_by_region", test_dma_map_overlap_and_unmap_by_region},
		{"status_of_another_version", test_status_of_another_version},
		{"info_cap_chain_is_checked", test_info_cap_chain_is_checked},
		{"a_client_trusts_root_and_itself", test_a_client_trusts_root_and_itself},
		{"status_minimums_are_the_sizes", test_status_minimums_are_the_sizes},
	};
	int nfailed = 0;

	for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); ++i) {
		int before = nfds_open();
		int err = tests[i].fn();
		int after = nfds_open();

		if (!err && (after != before)) {
			printf("# FAILED: %d descriptors open before, %d after\n", before, after);
			err = -1;
		}
		printf("%s - %s\n", err ? "not ok" : "ok", tests[i].name);
		nfailed += err ? 1 : 0;
	}

	return nfailed ? 1 : 0;
}
