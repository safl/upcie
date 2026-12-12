// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * What memory is, for a party that is handed it
 * =============================================
 *
 * A party given memory to use, for example a GPU given the queues and the
 * doorbells of an NVMe queue pair, decides from struct upcie_mem_info whether
 * it can reach the memory and how: memory of its own it uses at `va`; host
 * memory it reaches if its own mapping of host memory covers `va`; memory of
 * another device it reaches by importing `dmabuf_fd`. A party that can do
 * none of these turns the memory down.
 *
 * The header compiles on its own, without upcie/upcie.h.
 *
 * @file upcie_mem.h
 * @version 0.13.1
 */

#ifndef __UPCIE_MEM_H
#define __UPCIE_MEM_H

// upcie/upcie.h needs it, and a libc header included here would fix the feature set first
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stddef.h>
#ifndef UPCIE_STATIC_ASSERT
// As upcie/debug.h defines it, so that either may come first
#if defined(__cplusplus)
#define UPCIE_STATIC_ASSERT(cond, msg) static_assert(cond, msg);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define UPCIE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg);
#else
#define UPCIE_STATIC_ASSERT(cond, msg)
#endif
#endif

/**
 * Where memory lies
 */
enum upcie_mem_kind {
	UPCIE_MEM_KIND_NONE = 0,   ///< Nothing is described
	UPCIE_MEM_KIND_HOST = 1,   ///< System memory
	UPCIE_MEM_KIND_DEVICE = 2, ///< Memory on a PCIe device, for example a GPU's VRAM
	UPCIE_MEM_KIND_MMIO = 3,   ///< Registers in a BAR; written with aligned 32-bit stores
};

/**
 * A range of memory: where it lies, where it is addressed, and how another
 * device imports it
 *
 * `va` is an address in one address space: this process's for HOST and MMIO,
 * and the owner's for DEVICE, as the owner's runtime gives it, for example a
 * CUDA device pointer. `dmabuf_fd` is a descriptor of this process, valid as
 * long as whoever filled the description holds the memory; a party that keeps
 * the memory longer duplicates it.
 */
struct upcie_mem_info {
	uint32_t kind;          ///< An enum upcie_mem_kind
	uint32_t owner;         ///< For DEVICE and MMIO, the device's struct pci_addr value
	uint64_t va;            ///< Its start; 0 when not mapped in that address space
	uint64_t nbytes;        ///< Its length
	uint64_t dmabuf_offset; ///< Where `va`'s start lies in the dma-buf
	int32_t dmabuf_fd;      ///< A dma-buf holding it, or -1 when there is none
	uint32_t _rsvd[3];      ///< Zero
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_mem_info) == 48, "upcie_mem_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, va) == 8, "upcie_mem_info.va")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, nbytes) == 16, "upcie_mem_info.nbytes")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, dmabuf_offset) == 24,
		    "upcie_mem_info.dmabuf_offset")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_mem_info, dmabuf_fd) == 32, "upcie_mem_info.dmabuf_fd")

#endif // __UPCIE_MEM_H
