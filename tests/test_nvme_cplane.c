// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Hand a controller to another process and have it do I/O
 * =======================================================
 *
 * A server opens a controller and serves it over a socket. A client maps the
 * heap and BAR0 it is handed, reads LBA 0 on an allocated queue, and has the
 * server submit an identify into its buffer. Fails when the controller base,
 * the heap description or the queue layout does not survive the process
 * boundary. The
 * client is a separate process, not a fork, so it holds nothing it was not
 * handed. client-badversion checks that the server refuses another version.
 * client-at registers memory of its own, a udmabuf, and reads LBA 0 on a queue
 * with its CQ there and then on one with both queues there; this server
 * describes a registration by pagemap, so it serves that only under uio.
 * client-own maps memory of its own, from malloc(), with the iommufd or type1
 * container a vfio or type1 server passes, at an IOVA equal to its address,
 * reads LBA 0 into it, and checks that ranges already taken are refused and
 * that unmapping a range with nothing mapped is refused.
 *
 * Usage:
 *   test_nvme_cplane server <bdf> <socket> [vfio|type1]
 *   test_nvme_cplane client <socket>
 *   test_nvme_cplane client-own <socket>
 *   test_nvme_cplane client-badversion <socket>
 *   test_nvme_cplane client-at <socket>
 */
#define _UPCIE_WITH_NVME
#include <upcie/upcie.h>

#include <linux/limits.h>
#include <linux/udmabuf.h>
#include <sys/un.h>

#define HEAP_NBYTES (64ULL * 1024 * 1024)
#define HUGEPGSZ (2ULL * 1024 * 1024)
#define QUEUE_DEPTH 64
#define PAYLOAD_NBYTES 4096
#define REG_NBYTES (64 * 1024)

/**
 * Status with the phase tag masked off, since bit zero is not a status code
 */
static inline uint16_t
cpl_status(const struct nvme_completion *cpl)
{
	return cpl->status & 0xFFFE;
}

static int
listen_at(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock;

	unlink(path);

	sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	if (sock < 0) {
		return -errno;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) || listen(sock, 1) ||
	    chmod(path, 0666)) {
		close(sock);
		return -errno;
	}

	return sock;
}

static int
connect_to(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);

	if (sock < 0) {
		return -errno;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	if (connect(sock, (struct sockaddr *)&addr, sizeof(addr))) {
		close(sock);
		return -errno;
	}

	return sock;
}

static int
resolve_vfio_cdev(const char *bdf, char *cdev_path, size_t cdev_path_len)
{
	char sysfs_path[PATH_MAX] = {0};
	DIR *dir;
	struct dirent *ent;
	int found = 0;

	snprintf(sysfs_path, sizeof(sysfs_path), "/sys/bus/pci/devices/%s/vfio-dev", bdf);
	dir = opendir(sysfs_path);
	if (!dir) {
		return -errno;
	}
	while ((ent = readdir(dir))) {
		if (strncmp(ent->d_name, "vfio", 4) != 0) {
			continue;
		}
		snprintf(cdev_path, cdev_path_len, "/dev/vfio/devices/%s", ent->d_name);
		found = 1;
		break;
	}
	closedir(dir);
	return found ? 0 : -ENOENT;
}

/**
 * What the server holds: the heap, the controller and what it exported
 */
enum runtime_mode {
	RUNTIME_UIO,
	RUNTIME_VFIO,
	RUNTIME_TYPE1,
};

struct runtime {
	enum runtime_mode mode;
	struct hostmem_config config;
	struct hostmem_hugepage hp;
	struct iommufd iommufd;
	struct vfio_container container;
	struct vfio_group group;
	struct dmamem dmem;
	struct dmamem_heap heap;
	struct nvme_controller ctrlr;
	union {
		struct nvme_dmamem_uio_ctx uio;
		struct nvme_dmamem_vfio_ctx vfio;
		struct nvme_dmamem_type1_ctx type1;
	} attach;
	size_t desc_off;
	int heap_fd;
	int hp_alive, iommufd_alive, ioas_alive, dmem_alive, heap_alive, ctrlr_alive;
	int container_alive, group_alive;
	int export_alive;
};

static void
runtime_term(struct runtime *rt)
{
	if (rt->export_alive) {
		dmamem_heap_free(&rt->heap, rt->desc_off);
	}
	if (rt->ctrlr_alive) {
		switch (rt->mode) {
		case RUNTIME_VFIO:
			nvme_controller_close_dmamem_vfio(&rt->ctrlr, &rt->attach.vfio, &rt->heap);
			break;
		case RUNTIME_TYPE1:
			nvme_controller_close_dmamem_type1(&rt->ctrlr, &rt->attach.type1,
							   &rt->heap);
			break;
		case RUNTIME_UIO:
			nvme_controller_close_dmamem_uio(&rt->ctrlr, &rt->attach.uio, &rt->heap);
			break;
		}
	}
	if (rt->heap_alive) {
		dmamem_heap_term(&rt->heap);
	}
	if (rt->dmem_alive) {
		dmamem_destroy(&rt->dmem);
	}
	if (rt->hp_alive) {
		hostmem_hugepage_free(&rt->hp);
	}
	if (rt->ioas_alive) {
		iommufd_destroy(&rt->iommufd, rt->iommufd.ioas_id);
	}
	if (rt->iommufd_alive) {
		iommufd_close(&rt->iommufd);
	}
	if (rt->group_alive) {
		vfio_group_close(&rt->group);
	}
	if (rt->container_alive) {
		vfio_container_close(&rt->container);
	}
}

/**
 * Open the controller and leave a description of the heap in the heap
 *
 * Under vfio the controller is opened by its device file and never learns its
 * bdf, so it is written in by hand for the init reply to carry. Behind an
 * IOMMU the heap sits at an IOVA equal to its address, so a client can map
 * memory of its own beside it by the same rule.
 */
static int
runtime_init(struct runtime *rt, const char *bdf, enum runtime_mode mode)
{
	struct hostmem_shared_desc *desc;
	size_t desc_nbytes;
	int err;

	rt->mode = mode;

	if (mode == RUNTIME_TYPE1) {
		int group_id = 0;

		if (vfio_container_open(&rt->container)) {
			printf("# FAILED: vfio_container_open(); errno(%d)\n", errno);
			return -errno;
		}
		rt->container_alive = 1;
		err = vfio_device_get_iommu_group_id(bdf, &group_id);
		if (err) {
			printf("# FAILED: vfio_device_get_iommu_group_id(%s); err(%d)\n", bdf, err);
			return err;
		}
		if (vfio_group_open(group_id, &rt->group)) {
			printf("# FAILED: vfio_group_open(%d); errno(%d)\n", group_id, errno);
			return -errno;
		}
		rt->group_alive = 1;
		if (vfio_group_set_container(&rt->group, &rt->container) ||
		    vfio_set_iommu(&rt->container, VFIO_TYPE1_IOMMU)) {
			printf("# FAILED: attaching group(%d) to a type1 container; errno(%d)\n",
			       group_id, errno);
			return -errno;
		}

		if (hostmem_config_init(&rt->config) ||
		    hostmem_hugepage_alloc(HEAP_NBYTES, &rt->hp, &rt->config)) {
			printf("# FAILED: hostmem_hugepage_alloc(); are hugepages reserved?\n");
			return -ENOMEM;
		}
		rt->hp_alive = 1;

		err = dmamem_from_hostmem_type1(&rt->dmem, &rt->container, (uint64_t)rt->hp.virt,
						&rt->hp);
		if (err) {
			printf("# FAILED: dmamem_from_hostmem_type1(); err(%d)\n", err);
			return err;
		}
		rt->dmem_alive = 1;
		if (rt->dmem.fd != rt->hp.fd) {
			printf("# FAILED: the dmamem holds fd(%d), not the hugepages' fd(%d)\n",
			       rt->dmem.fd, rt->hp.fd);
			return -EINVAL;
		}

		err = dmamem_heap_init(&rt->heap, &rt->dmem, 4096);
		if (err) {
			printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
			return err;
		}
		rt->heap_alive = 1;

		nvme_dmamem_type1_ctx_init(&rt->attach.type1);
		err = nvme_controller_open_dmamem_type1(&rt->ctrlr, &rt->attach.type1,
							&rt->container, &rt->group, &rt->heap, bdf);
		if (err) {
			printf("# FAILED: nvme_controller_open_dmamem_type1(%s); err(%d)\n", bdf,
			       err);
			return err;
		}
		rt->ctrlr_alive = 1;
		rt->heap_fd = rt->hp.fd;
		snprintf(rt->ctrlr.func.bdf, sizeof(rt->ctrlr.func.bdf), "%.12s", bdf);
	} else if (mode == RUNTIME_VFIO) {
		char cdev[PATH_MAX] = {0};

		err = resolve_vfio_cdev(bdf, cdev, sizeof(cdev));
		if (err) {
			printf("# FAILED: resolve_vfio_cdev(%s); err(%d)\n", bdf, err);
			return err;
		}
		if (iommufd_open(&rt->iommufd)) {
			printf("# FAILED: iommufd_open(); errno(%d)\n", errno);
			return -errno;
		}
		rt->iommufd_alive = 1;
		if (iommufd_ioas_alloc(&rt->iommufd)) {
			printf("# FAILED: iommufd_ioas_alloc(); errno(%d)\n", errno);
			return -errno;
		}
		rt->ioas_alive = 1;

		err = dmamem_from_memfd_at_va(&rt->dmem, &rt->iommufd, HEAP_NBYTES, HUGEPGSZ);
		if (err) {
			printf("# FAILED: dmamem_from_memfd_at_va(); err(%d)\n", err);
			return err;
		}
		rt->dmem_alive = 1;

		err = dmamem_heap_init(&rt->heap, &rt->dmem, 4096);
		if (err) {
			printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
			return err;
		}
		rt->heap_alive = 1;

		nvme_dmamem_vfio_ctx_init(&rt->attach.vfio);
		err = nvme_controller_open_dmamem_vfio(&rt->ctrlr, &rt->attach.vfio, &rt->iommufd,
						       &rt->heap, cdev);
		if (err) {
			printf("# FAILED: nvme_controller_open_dmamem_vfio(%s); err(%d)\n", cdev,
			       err);
			return err;
		}
		rt->ctrlr_alive = 1;
		rt->heap_fd = rt->dmem.fd;
		snprintf(rt->ctrlr.func.bdf, sizeof(rt->ctrlr.func.bdf), "%.12s", bdf);
	} else {
		if (hostmem_config_init(&rt->config) ||
		    hostmem_hugepage_alloc(HEAP_NBYTES, &rt->hp, &rt->config)) {
			printf("# FAILED: hostmem_hugepage_alloc(); are hugepages reserved?\n");
			return -ENOMEM;
		}
		rt->hp_alive = 1;

		err = dmamem_from_hostmem_registry(&rt->dmem, &rt->hp, 0);
		if (err) {
			printf("# FAILED: dmamem_from_hostmem_registry(); err(%d)\n", err);
			return err;
		}
		rt->dmem_alive = 1;

		err = dmamem_heap_init(&rt->heap, &rt->dmem, 4096);
		if (err) {
			printf("# FAILED: dmamem_heap_init(); err(%d)\n", err);
			return err;
		}
		rt->heap_alive = 1;

		nvme_dmamem_uio_ctx_init(&rt->attach.uio);
		err = nvme_controller_open_dmamem_uio(&rt->ctrlr, &rt->attach.uio, &rt->heap, bdf);
		if (err) {
			printf("# FAILED: nvme_controller_open_dmamem_uio(%s); err(%d)\n", bdf,
			       err);
			return err;
		}
		rt->ctrlr_alive = 1;
		rt->heap_fd = rt->hp.fd;
	}

	desc_nbytes = (mode != RUNTIME_UIO) ? sizeof(*desc)
					    : hostmem_shared_desc_nbytes(rt->hp.nphys);
	err = dmamem_heap_alloc(&rt->heap, desc_nbytes, &rt->desc_off);
	if (err) {
		printf("# FAILED: dmamem_heap_alloc(desc); err(%d)\n", err);
		return err;
	}
	rt->export_alive = 1;

	desc = dmamem_heap_at_va(&rt->heap, rt->desc_off);

	err = (mode != RUNTIME_UIO)
		      ? hostmem_shared_desc_fill_arithmetic(desc, rt->dmem.size, rt->dmem.base_iova)
		      : hostmem_shared_desc_fill(desc, &rt->hp);
	if (err) {
		printf("# FAILED: hostmem_shared_desc_fill%s(); err(%d)\n",
		       (mode != RUNTIME_UIO) ? "_arithmetic" : "", err);
		return err;
	}

	return 0;
}

/**
 * The server: opens the controller, then answers until the client leaves.
 */
/**
 * Memory a client registered: this server's mapping of it and its description
 */
struct registration {
	void *va;
	size_t nbytes;
	size_t desc_off;
	int alive;
};

/**
 * Describe a client's dma-buf by the physical address of each page
 *
 * Reading pagemap is enough under uio, where the controller is handed
 * physical addresses; behind an IOMMU the pages would have to be mapped into
 * its domain, which this server does not do. Pagemap does not walk a mapping
 * of the dma-buf itself, which is VM_PFNMAP, so this server takes the memfd
 * behind the udmabuf as a second descriptor and reads the pages there; the
 * udmabuf holds them, so their addresses do not change.
 */
static int
server_register(struct runtime *rt, int memfd, const struct nvme_cplane_mem *req,
		struct registration *reg)
{
	struct hostmem_shared_desc *desc;
	uint64_t pgsz = (uint64_t)getpagesize();
	uint32_t nphys;
	int err;

	if (rt->mode != RUNTIME_UIO) {
		return -EOPNOTSUPP;
	}
	if (reg->alive) {
		return -EBUSY;
	}
	if ((req->page_size != pgsz) || !req->nbytes || (req->nbytes % pgsz)) {
		return -EINVAL;
	}
	nphys = (uint32_t)(req->nbytes / pgsz);

	reg->va = mmap(NULL, req->nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	if (reg->va == MAP_FAILED) {
		reg->va = NULL;
		return -errno;
	}
	reg->nbytes = req->nbytes;

	err = dmamem_heap_alloc(&rt->heap, hostmem_shared_desc_nbytes(nphys), &reg->desc_off);
	if (err) {
		munmap(reg->va, reg->nbytes);
		return err;
	}
	desc = dmamem_heap_at_va(&rt->heap, reg->desc_off);
	memset(desc, 0, hostmem_shared_desc_nbytes(nphys));
	desc->version = HOSTMEM_SHARED_DESC_VERSION;
	desc->kind = HOSTMEM_SHARED_LUT;
	desc->nbytes = req->nbytes;
	desc->nphys = nphys;
	desc->gran_shift = (uint32_t)__builtin_ctzll(pgsz);

	for (uint32_t i = 0; i < nphys; ++i) {
		volatile char *page = (char *)reg->va + (size_t)i * pgsz;

		(void)*page;
		err = hostmem_pagemap_virt_to_phys((void *)page, &desc->phys[i]);
		if (err || !desc->phys[i]) {
			dmamem_heap_free(&rt->heap, reg->desc_off);
			munmap(reg->va, reg->nbytes);
			return err ? err : -EIO;
		}
	}
	reg->alive = 1;

	return 0;
}

static void
server_unregister(struct runtime *rt, struct registration *reg)
{
	if (!reg->alive) {
		return;
	}
	dmamem_heap_free(&rt->heap, reg->desc_off);
	munmap(reg->va, reg->nbytes);
	memset(reg, 0, sizeof(*reg));
}

/**
 * Where a queue placed in the registration lands for the controller; 0 for the heap
 */
static int
server_placement(struct runtime *rt, const struct registration *reg, uint64_t offset,
		 uint64_t nbytes, uint64_t *iova)
{
	const struct hostmem_shared_desc *desc;

	*iova = 0;
	if (offset == NVME_CPLANE_QUEUE_IN_HEAP) {
		return 0;
	}
	desc = dmamem_heap_at_va(&rt->heap, reg->desc_off);

	return hostmem_shared_desc_addr(desc, offset, nbytes, iova);
}

static int
server(const char *bdf, const char *path, enum runtime_mode mode)
{
	struct runtime rt = {0};
	struct registration reg = {0};
	struct nvme_qpair allocated = {0};
	struct nvme_cplane_msg msg;
	int in_fds[NVME_CPLANE_FDS_MAX];
	uint32_t in_nfds = 0;
	size_t sq_off = 0, cq_off = 0, prp_off = 0;
	int listener, sock;
	int granted_live = 0;
	int err;

	err = runtime_init(&rt, bdf, mode);
	if (err) {
		runtime_term(&rt);
		return err;
	}

	listener = listen_at(path);
	if (listener < 0) {
		printf("# FAILED: listen_at(); err(%d)\n", listener);
		runtime_term(&rt);
		return listener;
	}
	printf("server: serving %s on %s\n", bdf, path);

	sock = accept(listener, NULL, NULL);
	if (sock < 0) {
		printf("# FAILED: accept(); errno(%d)\n", errno);
		runtime_term(&rt);
		return -errno;
	}

	{
		struct ucred cred = {0};

		if (nvme_cplane_peer_cred(sock, &cred)) {
			printf("# FAILED: nvme_cplane_peer_cred(); errno(%d)\n", errno);
			runtime_term(&rt);
			return -errno;
		}
		printf("server: serving pid(%d) uid(%u) gid(%u)\n", cred.pid, (unsigned)cred.uid,
		       (unsigned)cred.gid);
	}

	while (!(err = nvme_cplane_msg_recv(sock, &msg, in_fds, &in_nfds))) {
		struct nvme_cplane_msg reply = {.op = msg.op, .version = NVME_CPLANE_VERSION};
		int fds[NVME_CPLANE_FDS_MAX];
		uint32_t nfds = 0;

		if (msg.version != NVME_CPLANE_VERSION) {
			nvme_cplane_fds_close(in_fds, &in_nfds);
			reply.result = -EPROTO;
			nvme_cplane_msg_send(sock, &reply, NULL, 0);
			continue;
		}

		switch (msg.op) {
		case NVME_CPLANE_OP_INIT_CONNECTION:
			reply.u.init_connection.ctrlr = rt.ctrlr.base;
			reply.u.init_connection.heap_nbytes = rt.dmem.size;
			reply.u.init_connection.desc_offset = rt.desc_off;
			reply.u.init_connection.bar0_nbytes = rt.ctrlr.func.bars[0].size;
			snprintf(reply.u.init_connection.bdf, sizeof(reply.u.init_connection.bdf),
				 "%s", rt.ctrlr.func.bdf);
			fds[nfds++] = rt.heap_fd;
			fds[nfds++] = rt.ctrlr.func.bars[0].fd;
			if (rt.mode == RUNTIME_VFIO) {
				reply.u.init_connection.iommu = NVME_CPLANE_IOMMU_IOMMUFD;
				reply.u.init_connection.ioas_id = rt.iommufd.ioas_id;
				fds[nfds++] = rt.iommufd.fd;
			} else if (rt.mode == RUNTIME_TYPE1) {
				reply.u.init_connection.iommu = NVME_CPLANE_IOMMU_TYPE1;
				fds[nfds++] = rt.container.fd;
			}
			printf("server: attach, heap fd and description at 0x%" PRIx64 "\n",
			       reply.u.init_connection.desc_offset);
			break;

		case NVME_CPLANE_OP_STATUS:
			reply.u.status.ndevs = 1;
			reply.u.status.nclients = 1;
			reply.u.status.nclients_ctrlr = 1;
			reply.u.status.nqueues = granted_live ? 1 : 0;
			snprintf(reply.u.status.bdf, sizeof(reply.u.status.bdf), "%s",
				 rt.ctrlr.func.bdf);
			break;

		case NVME_CPLANE_OP_ALLOC_IOQPAIR:
			if (granted_live) {
				reply.result = -EBUSY;
				break;
			}
			reply.result = nvme_controller_create_io_qpair_dmamem(
				&rt.ctrlr, &allocated, msg.u.alloc_ioqpair.depth, &rt.heap,
				&sq_off, &cq_off, &prp_off);
			if (!reply.result) {
				granted_live = 1;
				reply.u.alloc_ioqpair.allocation.sq_offset = sq_off;
				reply.u.alloc_ioqpair.allocation.cq_offset = cq_off;
				reply.u.alloc_ioqpair.allocation.prp_offset = prp_off;
				reply.u.alloc_ioqpair.allocation.qid = allocated.qid;
				reply.u.alloc_ioqpair.allocation.depth = allocated.depth;
			}
			printf("server: allocation qid(%u) result(%d)\n", allocated.qid,
			       reply.result);
			break;

		case NVME_CPLANE_OP_FREE_IOQPAIR:
			if (granted_live) {
				nvme_controller_delete_io_qpair_dmamem(
					&rt.ctrlr, &allocated, &rt.heap, sq_off, cq_off, prp_off);
				granted_live = 0;
			}
			printf("server: released\n");
			break;

		case NVME_CPLANE_OP_ALLOC_BUF: {
			size_t off = 0;

			reply.result =
				dmamem_heap_alloc_aligned(&rt.heap, msg.u.buf.nbytes, 4096, &off);
			reply.u.buf.offset = off;
			printf("server: buffer of %" PRIu64 " at 0x%zx result(%d)\n",
			       msg.u.buf.nbytes, off, reply.result);
			break;
		}

		case NVME_CPLANE_OP_FREE_BUF:
			dmamem_heap_free(&rt.heap, msg.u.buf.offset);
			break;

		case NVME_CPLANE_OP_ADMIN_CMD:
			reply.result = nvme_qpair_submit_sync(&rt.ctrlr.aq, &msg.u.admin_cmd.cmd,
							      rt.ctrlr.base.admin_timeout_ms,
							      &reply.u.admin_cmd.cpl);
			printf("server: admin opc(0x%x) result(%d)\n", msg.u.admin_cmd.cmd.opc,
			       reply.result);
			break;

		case NVME_CPLANE_OP_REGISTER_MEM:
			reply.result = (in_nfds == 2)
					       ? server_register(&rt, in_fds[1], &msg.u.mem, &reg)
					       : -EINVAL;
			reply.u.mem.desc_offset = reg.desc_off;
			printf("server: registration of %" PRIu64 " at 0x%zx result(%d)\n",
			       msg.u.mem.nbytes, reg.desc_off, reply.result);
			break;

		case NVME_CPLANE_OP_UNREGISTER_MEM:
			if (!reg.alive || (msg.u.mem.desc_offset != reg.desc_off)) {
				reply.result = -ENOENT;
				break;
			}
			server_unregister(&rt, &reg);
			break;

		case NVME_CPLANE_OP_ALLOC_IOQPAIR_AT: {
			uint16_t depth = msg.u.alloc_ioqpair_at.depth;
			uint64_t sq_iova = 0, cq_iova = 0;

			if (granted_live) {
				reply.result = -EBUSY;
				break;
			}
			if (!reg.alive || (msg.u.alloc_ioqpair_at.desc_offset != reg.desc_off)) {
				reply.result = -ENOENT;
				break;
			}
			reply.result = server_placement(
				&rt, &reg, msg.u.alloc_ioqpair_at.sq_offset,
				(uint64_t)depth * sizeof(struct nvme_command), &sq_iova);
			if (!reply.result) {
				reply.result = server_placement(
					&rt, &reg, msg.u.alloc_ioqpair_at.cq_offset,
					(uint64_t)depth * sizeof(struct nvme_completion),
					&cq_iova);
			}
			if (!reply.result) {
				reply.result = nvme_controller_create_io_qpair_dmamem_at(
					&rt.ctrlr, &allocated, depth, &rt.heap, &sq_off, &cq_off,
					&prp_off, sq_iova, cq_iova);
			}
			if (!reply.result) {
				granted_live = 1;
				reply.u.alloc_ioqpair_at.allocation.sq_offset = sq_off;
				reply.u.alloc_ioqpair_at.allocation.cq_offset = cq_off;
				reply.u.alloc_ioqpair_at.allocation.prp_offset = prp_off;
				reply.u.alloc_ioqpair_at.allocation.qid = allocated.qid;
				reply.u.alloc_ioqpair_at.allocation.depth = allocated.depth;
			}
			printf("server: placed allocation qid(%u) sq_iova(0x%" PRIx64
			       ") cq_iova(0x%" PRIx64 ") result(%d)\n",
			       allocated.qid, sq_iova, cq_iova, reply.result);
			break;
		}

		default:
			reply.result = -ENOSYS;
			break;
		}
		nvme_cplane_fds_close(in_fds, &in_nfds);

		reply.nfds = nfds;
		if (nvme_cplane_msg_send(sock, &reply, nfds ? fds : NULL, nfds)) {
			break;
		}
	}
	printf("server: client left (%d)\n", err);

	if (granted_live) {
		nvme_controller_delete_io_qpair_dmamem(&rt.ctrlr, &allocated, &rt.heap, sq_off,
						       cq_off, prp_off);
	}
	server_unregister(&rt, &reg);
	close(sock);
	close(listener);
	unlink(path);
	runtime_term(&rt);

	return 0;
}

/**
 * What a client holds: its own mappings and what it built from them
 */
struct view {
	void *heap_base;
	size_t heap_nbytes;
	void *bar0;
	size_t bar0_nbytes;
	struct dmamem dmem;
	struct nvme_controller ctrlr;
	int dmem_alive;
};

static void
view_term(struct view *v)
{
	if (v->dmem_alive) {
		dmamem_destroy(&v->dmem);
	}
	if (v->bar0 && (v->bar0 != MAP_FAILED)) {
		munmap(v->bar0, v->bar0_nbytes);
	}
	if (v->heap_base && (v->heap_base != MAP_FAILED)) {
		munmap(v->heap_base, v->heap_nbytes);
	}
}

/**
 * Map the heap and BAR0 and build a controller view from the init reply
 *
 * A heap described arithmetically is mapped again at the server's address when
 * nothing sits there, and kept where it first landed otherwise.
 */
static int
view_init(struct view *v, int heap_fd, int bar0_fd, const struct nvme_cplane_init_connection *init)
{
	size_t heap_nbytes = init->heap_nbytes;
	size_t bar0_nbytes = init->bar0_nbytes;
	const struct hostmem_shared_desc *desc;
	int err;

	v->heap_nbytes = heap_nbytes;
	v->heap_base = mmap(NULL, heap_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, heap_fd, 0);
	if (v->heap_base == MAP_FAILED) {
		printf("# FAILED: mmap(heap); errno(%d)\n", errno);
		return -errno;
	}

	if (init->desc_offset >= heap_nbytes) {
		printf("# FAILED: description at 0x%" PRIx64 " is outside the heap\n",
		       init->desc_offset);
		return -ERANGE;
	}
	desc = (const struct hostmem_shared_desc *)((char *)v->heap_base + init->desc_offset);
	if (desc->kind == HOSTMEM_SHARED_ARITHMETIC) {
		void *at = (void *)desc->base_addr;
		void *va;

		va = mmap(at, heap_nbytes, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_FIXED_NOREPLACE, heap_fd, 0);
		if (va == at) {
			munmap(v->heap_base, heap_nbytes);
			v->heap_base = va;
			desc = (const struct hostmem_shared_desc *)((char *)va +
								    init->desc_offset);
		} else if (va != MAP_FAILED) {
			munmap(va, heap_nbytes);
		}
	}
	err = dmamem_from_shared_hostmem(&v->dmem, v->heap_base, desc, 0);
	if (err) {
		printf("# FAILED: dmamem_from_shared_hostmem(); err(%d)\n", err);
		return err;
	}
	v->dmem_alive = 1;

	v->bar0_nbytes = bar0_nbytes;
	v->bar0 = mmap(NULL, bar0_nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, bar0_fd, 0);
	if (v->bar0 == MAP_FAILED) {
		printf("# FAILED: mmap(BAR0); errno(%d)\n", errno);
		return -errno;
	}

	if (init->ctrlr.cap != nvme_mmio_cap_read(v->bar0)) {
		printf("# FAILED: the base's cap is not what this BAR0 reads\n");
		return -EINVAL;
	}

	memset(&v->ctrlr, 0, sizeof(v->ctrlr));
	v->ctrlr.base = init->ctrlr;
	v->ctrlr.func.bars[0].region = v->bar0;
	v->ctrlr.func.bars[0].size = bar0_nbytes;
	v->ctrlr.func.bars[0].fd = -1;
	snprintf(v->ctrlr.func.bdf, sizeof(v->ctrlr.func.bdf), "%.12s", init->bdf);

	return 0;
}

/**
 * A queue pair from an allocation: memory by offset, doorbells from this BAR0 mapping
 *
 * The PRP scratch must match nvme_request_pool_init_prps_dmamem(): one 4 KiB
 * page per request.
 */
static int
view_qpair(struct view *v, const struct nvme_ioqpair *allocation, struct nvme_qpair *qpair)
{
	char *base = v->heap_base;
	int dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(v->bar0));

	if (!allocation->qid || (allocation->sq_offset >= v->heap_nbytes) ||
	    (allocation->cq_offset >= v->heap_nbytes) ||
	    (allocation->prp_offset >= v->heap_nbytes)) {
		return -ERANGE;
	}

	memset(qpair, 0, sizeof(*qpair));
	qpair->qid = allocation->qid;
	qpair->depth = allocation->depth;
	qpair->sq = base + allocation->sq_offset;
	qpair->cq = base + allocation->cq_offset;
	qpair->sqdb = (char *)v->bar0 + 0x1000 + ((2 * allocation->qid) << (2 + dstrd));
	qpair->cqdb = (char *)v->bar0 + 0x1000 + ((2 * allocation->qid + 1) << (2 + dstrd));
	qpair->tail_last_written = UINT16_MAX;
	qpair->phase = 1;

	qpair->rpool = calloc(1, sizeof(*qpair->rpool));
	if (!qpair->rpool) {
		return -errno;
	}
	nvme_request_pool_init(qpair->rpool);

	qpair->rpool->prps = base + allocation->prp_offset;
	for (uint16_t i = 0; i < NVME_REQUEST_POOL_LEN; ++i) {
		void *prp = base + allocation->prp_offset + ((size_t)i * 4096);

		qpair->rpool->reqs[i].prp = prp;
		qpair->rpool->reqs[i].prp_addr = dmamem_va_to_iova(&v->dmem, prp);
	}

	return 0;
}

static void
view_qpair_release(struct nvme_qpair *qpair)
{
	free(qpair->rpool);
	memset(qpair, 0, sizeof(*qpair));
}

/**
 * Attach to the controller and build a view of it from what comes back
 *
 * The third descriptor, when there is one, is kept in iommu when given, and
 * closed otherwise.
 */
static int
client_attach(int sock, struct view *view, struct nvme_cplane_iommu_handle *iommu)
{
	struct nvme_cplane_msg msg = {.op = NVME_CPLANE_OP_INIT_CONNECTION};
	int fds[NVME_CPLANE_FDS_MAX];
	uint32_t nfds = 0;
	int err;

	err = nvme_cplane_request(sock, &msg, fds, &nfds);
	if (err || (nfds != (msg.u.init_connection.iommu ? 3U : 2U))) {
		printf("# FAILED: attach; err(%d) nfds(%u)\n", err, nfds);
		nvme_cplane_fds_close(fds, &nfds);
		return err ? err : -EPROTO;
	}
	printf("client: heap descriptor received, description at 0x%" PRIx64 "\n",
	       msg.u.init_connection.desc_offset);

	if (iommu && (nfds == 3)) {
		iommu->kind = msg.u.init_connection.iommu;
		iommu->fd = fds[2];
		iommu->ioas_id = msg.u.init_connection.ioas_id;
		nfds = 2;
	}

	err = view_init(view, fds[0], fds[1], &msg.u.init_connection);
	nvme_cplane_fds_close(fds, &nfds);
	if (err) {
		return err;
	}
	printf("client: attached to %s\n", view->ctrlr.func.bdf);

	return 0;
}

/**
 * The client: holds nothing it was not handed.
 *
 * With bad_version set, the first message is sent with nvme_cplane_msg_send()
 * since nvme_cplane_request() stamps the current version; passes only when
 * the server refuses it.
 */
static int
client(const char *path, int bad_version)
{
	struct view view = {0};
	struct nvme_qpair qpair = {0};
	struct nvme_cplane_msg msg = {0};
	struct nvme_command cmd = {0};
	uint64_t payload_off = 0;
	void *payload;
	int sock, err;

	sock = connect_to(path);
	if (sock < 0) {
		printf("# FAILED: connect_to(); err(%d)\n", sock);
		return sock;
	}

	msg.op = NVME_CPLANE_OP_INIT_CONNECTION;
	if (bad_version) {
		msg.version = NVME_CPLANE_VERSION + 1;
		err = nvme_cplane_msg_send(sock, &msg, NULL, 0);
		if (!err) {
			err = nvme_cplane_msg_recv(sock, &msg, NULL, NULL);
		}
		if (err) {
			printf("# FAILED: version probe; err(%d)\n", err);
			return err;
		}
		if (msg.result != -EPROTO) {
			printf("# FAILED: server accepted version(%u), status(%d)\n",
			       NVME_CPLANE_VERSION + 1, msg.result);
			return -EIO;
		}
		printf("# LGTM: server refused version(%u) with EPROTO\n",
		       NVME_CPLANE_VERSION + 1);
		close(sock);
		return 0;
	}

	err = client_attach(sock, &view, NULL);
	if (err) {
		goto exit;
	}

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_ALLOC_IOQPAIR;
	msg.u.alloc_ioqpair.depth = QUEUE_DEPTH;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: allocation; err(%d)\n", err);
		goto exit;
	}
	printf("client: allocated qid(%u) depth(%u)\n", msg.u.alloc_ioqpair.allocation.qid,
	       msg.u.alloc_ioqpair.allocation.depth);

	err = view_qpair(&view, &msg.u.alloc_ioqpair.allocation, &qpair);
	if (err) {
		printf("# FAILED: building the queue pair; err(%d)\n", err);
		goto exit;
	}

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_ALLOC_BUF;
	msg.u.buf.nbytes = PAYLOAD_NBYTES;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: buffer; err(%d)\n", err);
		goto exit;
	}
	payload_off = msg.u.buf.offset;
	payload = (char *)view.heap_base + payload_off;

	cmd.opc = 0x2;
	cmd.nsid = 1;
	cmd.prp1 = dmamem_va_to_iova(&view.dmem, payload);
	{
		struct nvme_completion cpl = {0};

		err = nvme_qpair_submit_sync(&qpair, &cmd, view.ctrlr.base.timeout_ms, &cpl);
		if (err || cpl_status(&cpl)) {
			printf("# FAILED: read LBA 0; err(%d) status(0x%x)\n", err,
			       cpl_status(&cpl));
			err = err ? err : -EIO;
			goto exit;
		}
	}
	printf("# LGTM: read LBA 0 on an allocated queue\n");

	memset(payload, 0, PAYLOAD_NBYTES);
	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_ADMIN_CMD;
	msg.u.admin_cmd.cmd.opc = 0x6;
	msg.u.admin_cmd.cmd.nsid = 0;
	msg.u.admin_cmd.cmd.cdw10 = 0x1;
	msg.u.admin_cmd.cmd.prp1 = dmamem_va_to_iova(&view.dmem, payload);

	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err || cpl_status(&msg.u.admin_cmd.cpl)) {
		printf("# FAILED: identify; err(%d) status(0x%x)\n", err,
		       cpl_status(&msg.u.admin_cmd.cpl));
		err = err ? err : -EIO;
		goto exit;
	}

	{
		char sn[21] = {0};
		uint16_t vid;

		memcpy(&vid, payload, sizeof(vid));
		if (!vid) {
			printf("# FAILED: identify completed, but nothing landed here\n");
			err = -EIO;
			goto exit;
		}
		memcpy(sn, (char *)payload + 4, 20);
		printf("# LGTM: identify landed here, sn(%s)\n", sn);
	}

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_FREE_BUF;
	msg.u.buf.offset = payload_off;
	nvme_cplane_request(sock, &msg, NULL, NULL);

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_FREE_IOQPAIR;
	msg.u.free_ioqpair.qid = qpair.qid;
	nvme_cplane_request(sock, &msg, NULL, NULL);

exit:
	if (qpair.rpool) {
		view_qpair_release(&qpair);
	}
	view_term(&view);
	close(sock);

	return err;
}

/**
 * Memory of the client's own the device can reach: a memfd behind a udmabuf
 *
 * fds[0] is the dma-buf, which is what a registration names, and fds[1] the
 * memfd, which only this test's server needs; see server_register().
 */
static int
client_region(size_t nbytes, void **va, int fds[2])
{
	struct udmabuf_create create = {0};
	int memfd, udmabuf;

	memfd = memfd_create("upcie-cplane-at", MFD_ALLOW_SEALING);
	if (memfd < 0) {
		return -errno;
	}
	if (ftruncate(memfd, (off_t)nbytes) || fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		close(memfd);
		return -errno;
	}

	udmabuf = open("/dev/udmabuf", O_RDWR);
	if (udmabuf < 0) {
		close(memfd);
		return -errno;
	}
	create.memfd = memfd;
	create.size = nbytes;
	fds[0] = ioctl(udmabuf, UDMABUF_CREATE, &create);
	close(udmabuf);
	if (fds[0] < 0) {
		close(memfd);
		return -errno;
	}

	*va = mmap(NULL, nbytes, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	if (*va == MAP_FAILED) {
		close(fds[0]);
		close(memfd);
		return -errno;
	}
	fds[1] = memfd;
	memset(*va, 0, nbytes);

	return 0;
}

/**
 * Read LBA 0 on a queue pair placed in the registration, then hand it back
 *
 * The CQ is at the start of the region and, with sq_too, the SQ a page in.
 * The client reaps from the CQ the controller writes, so it needs no mirror.
 */
static int
client_at_read(int sock, struct view *view, void *reg_va, uint64_t desc_offset, int sq_too,
	       void *payload)
{
	struct nvme_cplane_msg msg = {.op = NVME_CPLANE_OP_ALLOC_IOQPAIR_AT};
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	struct nvme_qpair qpair = {0};
	uint64_t sq_offset = sq_too ? (uint64_t)getpagesize() : NVME_CPLANE_QUEUE_IN_HEAP;
	uint32_t qid;
	int err;

	memset(reg_va, 0, REG_NBYTES);

	msg.u.alloc_ioqpair_at.desc_offset = desc_offset;
	msg.u.alloc_ioqpair_at.sq_offset = sq_offset;
	msg.u.alloc_ioqpair_at.cq_offset = 0;
	msg.u.alloc_ioqpair_at.depth = QUEUE_DEPTH;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: placed allocation, sq_too(%d); err(%d)\n", sq_too, err);
		return err;
	}

	qid = msg.u.alloc_ioqpair_at.allocation.qid;

	err = view_qpair(view, &msg.u.alloc_ioqpair_at.allocation, &qpair);
	if (err) {
		printf("# FAILED: building the placed queue pair; err(%d)\n", err);
		return err;
	}
	qpair.cq = reg_va;
	if (sq_too) {
		qpair.sq = (char *)reg_va + sq_offset;
	}

	cmd.opc = 0x2;
	cmd.nsid = 1;
	cmd.prp1 = dmamem_va_to_iova(&view->dmem, payload);
	err = nvme_qpair_submit_sync(&qpair, &cmd, view->ctrlr.base.timeout_ms, &cpl);
	if (err || cpl_status(&cpl)) {
		printf("# FAILED: read LBA 0, sq_too(%d); err(%d) status(0x%x)\n", sq_too, err,
		       cpl_status(&cpl));
		err = err ? err : -EIO;
	} else {
		printf("# LGTM: read LBA 0 with the CQ%s in memory of the client's own\n",
		       sq_too ? " and the SQ" : "");
	}

	view_qpair_release(&qpair);

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_FREE_IOQPAIR;
	msg.u.free_ioqpair.qid = qid;
	nvme_cplane_request(sock, &msg, NULL, NULL);

	return err;
}

/**
 * A client placing queues in memory of its own
 */
static int
client_at(const char *path)
{
	struct view view = {0};
	struct nvme_cplane_msg msg = {0};
	uint64_t payload_off = 0, desc_offset = 0;
	void *reg_va = NULL, *payload;
	int reg_fds[2] = {-1, -1};
	int sock, err;

	sock = connect_to(path);
	if (sock < 0) {
		printf("# FAILED: connect_to(); err(%d)\n", sock);
		return sock;
	}

	err = client_attach(sock, &view, NULL);
	if (err) {
		goto exit;
	}

	err = client_region(REG_NBYTES, &reg_va, reg_fds);
	if (err) {
		printf("# FAILED: a udmabuf to register; err(%d)\n", err);
		reg_va = NULL;
		goto exit;
	}

	msg.op = NVME_CPLANE_OP_REGISTER_MEM;
	msg.u.mem.nbytes = REG_NBYTES;
	msg.u.mem.page_size = (uint32_t)getpagesize();
	err = nvme_cplane_request_with(sock, &msg, reg_fds, 2, NULL, NULL);
	if (err) {
		printf("# FAILED: registration; err(%d)\n", err);
		goto exit;
	}
	desc_offset = msg.u.mem.desc_offset;
	printf("client: registered, described at 0x%" PRIx64 "\n", desc_offset);

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_ALLOC_BUF;
	msg.u.buf.nbytes = PAYLOAD_NBYTES;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: buffer; err(%d)\n", err);
		goto exit;
	}
	payload_off = msg.u.buf.offset;
	payload = (char *)view.heap_base + payload_off;

	err = client_at_read(sock, &view, reg_va, desc_offset, 0, payload);
	if (!err) {
		err = client_at_read(sock, &view, reg_va, desc_offset, 1, payload);
	}

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_FREE_BUF;
	msg.u.buf.offset = payload_off;
	nvme_cplane_request(sock, &msg, NULL, NULL);

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_UNREGISTER_MEM;
	msg.u.mem.desc_offset = desc_offset;
	if (nvme_cplane_request(sock, &msg, NULL, NULL) && !err) {
		printf("# FAILED: unregistration\n");
		err = -EIO;
	}

exit:
	if (reg_va) {
		munmap(reg_va, REG_NBYTES);
	}
	for (int i = 0; i < 2; ++i) {
		if (reg_fds[i] >= 0) {
			close(reg_fds[i]);
		}
	}
	view_term(&view);
	close(sock);

	return err;
}

static int
read_lba0(struct view *view, struct nvme_qpair *qpair, uint64_t prp1)
{
	struct nvme_completion cpl = {0};
	struct nvme_command cmd = {0};
	int err;

	cmd.opc = 0x2;
	cmd.nsid = 1;
	cmd.prp1 = prp1;

	err = nvme_qpair_submit_sync(qpair, &cmd, view->ctrlr.base.timeout_ms, &cpl);
	if (err || cpl_status(&cpl)) {
		printf("# FAILED: read LBA 0; err(%d) status(0x%x)\n", err, cpl_status(&cpl));
		return err ? err : -EIO;
	}

	return 0;
}

/**
 * The client maps memory of its own, from malloc(), and the device reads into it
 *
 * LBA 0 is read into a heap buffer and into the client's own, each filled with
 * another pattern first, so their first 512 bytes agree only when both landed.
 * The heap must sit at the server's address, so the client's mapping, at an
 * IOVA equal to its address, translates through the heap's dmamem. Mapping it
 * again, or at the heap's IOVA, must be refused since those are taken.
 */
static int
client_own(const char *path)
{
	struct nvme_cplane_iommu_handle iommu = {0};
	struct view view = {0};
	struct nvme_qpair qpair = {0};
	struct nvme_cplane_msg msg = {0};
	uint64_t payload_off = 0;
	int payload_alive = 0, own_mapped = 0;
	uint8_t *ref, *own = NULL;
	int sock, err;

	sock = connect_to(path);
	if (sock < 0) {
		printf("# FAILED: connect_to(); err(%d)\n", sock);
		return sock;
	}

	err = client_attach(sock, &view, &iommu);
	if (err) {
		goto exit;
	}
	if ((iommu.kind != NVME_CPLANE_IOMMU_IOMMUFD) && (iommu.kind != NVME_CPLANE_IOMMU_TYPE1)) {
		printf("# FAILED: the server passed no IOMMU descriptor; iommu(%u)\n", iommu.kind);
		err = -EPROTO;
		goto exit;
	}
	printf("client: received the %s\n",
	       (iommu.kind == NVME_CPLANE_IOMMU_TYPE1) ? "type1 container" : "iommufd");
	if (view.heap_base != (void *)view.dmem.base_iova) {
		printf("# FAILED: the heap is not at the server's address(0x%" PRIx64 ")\n",
		       view.dmem.base_iova);
		err = -EADDRINUSE;
		goto exit;
	}

	msg.op = NVME_CPLANE_OP_ALLOC_IOQPAIR;
	msg.u.alloc_ioqpair.depth = QUEUE_DEPTH;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: allocation; err(%d)\n", err);
		goto exit;
	}
	err = view_qpair(&view, &msg.u.alloc_ioqpair.allocation, &qpair);
	if (err) {
		printf("# FAILED: building the queue pair; err(%d)\n", err);
		goto exit;
	}

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_ALLOC_BUF;
	msg.u.buf.nbytes = PAYLOAD_NBYTES;
	err = nvme_cplane_request(sock, &msg, NULL, NULL);
	if (err) {
		printf("# FAILED: buffer; err(%d)\n", err);
		goto exit;
	}
	payload_off = msg.u.buf.offset;
	payload_alive = 1;
	ref = (uint8_t *)view.heap_base + payload_off;

	memset(ref, 0xA5, PAYLOAD_NBYTES);
	err = read_lba0(&view, &qpair, dmamem_va_to_iova(&view.dmem, ref));
	if (err) {
		goto exit;
	}

	if (posix_memalign((void **)&own, 4096, PAYLOAD_NBYTES)) {
		err = -ENOMEM;
		goto exit;
	}
	memset(own, 0x5A, PAYLOAD_NBYTES);

	err = nvme_cplane_iommu_map(&iommu, own, PAYLOAD_NBYTES, (uint64_t)own);
	if (err) {
		printf("# FAILED: mapping own memory at its address; err(%d)\n", err);
		goto exit;
	}
	own_mapped = 1;

	err = read_lba0(&view, &qpair, dmamem_va_to_iova(&view.dmem, own));
	if (err) {
		goto exit;
	}
	if (memcmp(ref, own, 512)) {
		printf("# FAILED: what landed in own memory is not what landed in the heap\n");
		err = -EIO;
		goto exit;
	}
	printf("# LGTM: read LBA 0 into own memory at IOVA(%p)\n", (void *)own);

	err = nvme_cplane_iommu_map(&iommu, own, PAYLOAD_NBYTES, (uint64_t)own);
	if (err != -EEXIST) {
		printf("# FAILED: mapping the same range again; err(%d), expected -EEXIST\n", err);
		err = -EIO;
		goto exit;
	}
	err = nvme_cplane_iommu_map(&iommu, own, PAYLOAD_NBYTES, view.dmem.base_iova);
	if (err != -EEXIST) {
		printf("# FAILED: mapping at the heap's IOVA; err(%d), expected -EEXIST\n", err);
		err = -EIO;
		goto exit;
	}
	printf("# LGTM: ranges already taken are refused with EEXIST\n");

	err = nvme_cplane_iommu_unmap(&iommu, (uint64_t)own, PAYLOAD_NBYTES);
	own_mapped = 0;
	if (err) {
		printf("# FAILED: unmapping own memory; err(%d)\n", err);
		goto exit;
	}
	err = nvme_cplane_iommu_unmap(&iommu, (uint64_t)own, PAYLOAD_NBYTES);
	if (err != -ENOENT) {
		printf("# FAILED: unmapping it again; err(%d), expected -ENOENT\n", err);
		err = -EIO;
		goto exit;
	}
	err = 0;
	printf("# LGTM: unmapping a range with nothing mapped is refused with ENOENT\n");

	memset(&msg, 0, sizeof(msg));
	msg.op = NVME_CPLANE_OP_FREE_IOQPAIR;
	msg.u.free_ioqpair.qid = qpair.qid;
	nvme_cplane_request(sock, &msg, NULL, NULL);

exit:
	if (own_mapped) {
		nvme_cplane_iommu_unmap(&iommu, (uint64_t)own, PAYLOAD_NBYTES);
	}
	free(own);
	if (payload_alive) {
		memset(&msg, 0, sizeof(msg));
		msg.op = NVME_CPLANE_OP_FREE_BUF;
		msg.u.buf.offset = payload_off;
		nvme_cplane_request(sock, &msg, NULL, NULL);
	}
	if (qpair.rpool) {
		view_qpair_release(&qpair);
	}
	if (iommu.kind) {
		close(iommu.fd);
	}
	view_term(&view);
	close(sock);

	return err;
}

int
main(int argc, char *argv[])
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	if ((argc == 4) && !strcmp(argv[1], "server")) {
		return server(argv[2], argv[3], RUNTIME_UIO) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 5) && !strcmp(argv[1], "server") && !strcmp(argv[4], "vfio")) {
		return server(argv[2], argv[3], RUNTIME_VFIO) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 5) && !strcmp(argv[1], "server") && !strcmp(argv[4], "type1")) {
		return server(argv[2], argv[3], RUNTIME_TYPE1) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 3) && !strcmp(argv[1], "client")) {
		return client(argv[2], 0) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 3) && !strcmp(argv[1], "client-badversion")) {
		return client(argv[2], 1) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 3) && !strcmp(argv[1], "client-at")) {
		return client_at(argv[2]) ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if ((argc == 3) && !strcmp(argv[1], "client-own")) {
		return client_own(argv[2]) ? EXIT_FAILURE : EXIT_SUCCESS;
	}

	fprintf(stderr, "usage: %s server <bdf> <socket> [vfio|type1]\n", argv[0]);
	fprintf(stderr, "       %s client <socket>\n", argv[0]);
	fprintf(stderr, "       %s client-badversion <socket>\n", argv[0]);
	fprintf(stderr, "       %s client-at <socket>\n", argv[0]);
	fprintf(stderr, "       %s client-own <socket>\n", argv[0]);

	return 2;
}
