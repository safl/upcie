// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * struct upcie_mem_info: a description of a range of memory
 * =========================================================
 *
 * A consumer of memory that another component allocated, for example a GPU
 * that accesses the queues and the doorbells of an NVMe queue pair, reads from
 * struct upcie_mem_info whether it can access the memory and how. The consumer
 * accesses memory of its own at `va`, host memory at `va` when its own mapping
 * of host memory covers `va`, and memory of another device by importing
 * `dmabuf_fd`. A consumer that can do none of these cannot use the memory.
 *
 * The header compiles on its own, without upcie/upcie.h.
 *
 * @file upcie_mem.h
 * @version 0.13.1
 */

#ifndef __UPCIE_MEM_H
#define __UPCIE_MEM_H

// upcie/upcie.h requires _GNU_SOURCE, which has an effect only before the first libc header
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stddef.h>
#ifndef UPCIE_STATIC_ASSERT
// The same definition as in upcie/debug.h, so that either header may be included first
#if defined(__cplusplus)
#define UPCIE_STATIC_ASSERT(cond, msg) static_assert(cond, msg);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define UPCIE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg);
#else
#define UPCIE_STATIC_ASSERT(cond, msg)
#endif
#endif

/**
 * Whether a range of memory is system memory, device memory or registers
 */
enum upcie_mem_kind {
	UPCIE_MEM_KIND_NONE = 0,   ///< Nothing is described
	UPCIE_MEM_KIND_HOST = 1,   ///< System memory
	UPCIE_MEM_KIND_DEVICE = 2, ///< Memory on a PCIe device, for example a GPU's VRAM
	UPCIE_MEM_KIND_MMIO = 3,   ///< Registers in a BAR; written with aligned 32-bit stores
};

/**
 * A range of memory: its kind, its address, and the dma-buf through which
 * another device imports it
 *
 * `va` is an address in one address space: this process's for HOST and MMIO,
 * and the owner's for DEVICE, as the owner's runtime returns it, for example a
 * CUDA device pointer. `dmabuf_fd` is a descriptor of this process, valid
 * until the process that filled the description frees the memory; a consumer
 * that uses the memory longer duplicates the descriptor.
 */
struct upcie_mem_info {
	uint32_t kind;          ///< An enum upcie_mem_kind
	uint32_t owner;         ///< For DEVICE and MMIO, the device's struct pci_addr value
	uint64_t va;            ///< Start address; 0 when not mapped in that address space
	uint64_t nbytes;        ///< Length in bytes
	uint64_t dmabuf_offset; ///< The offset of `va` in the dma-buf
	int32_t dmabuf_fd;      ///< A dma-buf that contains the range, or -1 for none
	uint32_t _rsvd[3];      ///< Zero
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_mem_info) == 48, "upcie_mem_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, va) == 8, "upcie_mem_info.va")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, nbytes) == 16, "upcie_mem_info.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, dmabuf_offset) == 24,
		    "upcie_mem_info.dmabuf_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, dmabuf_fd) == 32, "upcie_mem_info.dmabuf_fd")

#endif // __UPCIE_MEM_H
