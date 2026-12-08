// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * A ring of requests in memory that two parties share
 * ===================================================
 *
 * One producer places requests in a ring's slots and one consumer takes them;
 * either may be a CPU thread, a GPU kernel or a device. The ring is two lines
 * of 64 bytes and its slots. The producer writes only struct upcie_ring_prod
 * and the consumer only struct upcie_ring_cons, so each line can be placed
 * where the party that polls it reads it fastest; the two lines and the slots
 * need not be adjacent. Each line starts on a 64-byte boundary.
 *
 * A ring has a power of two of slots, `nslots`, each of the same length, a
 * power of two of at least UPCIE_RING_SLOT_NBYTES_MIN bytes, and the slots
 * start on a 64-byte boundary, so a slot of up to 64 bytes is one aligned
 * load. The counters are 64 bits and never wrap. Request `n` starts in slot
 * `n & (nslots - 1)`, and a request that takes more than one slot continues
 * in the slots that follow by count.
 *
 * The two parties agree, when they set the ring up, on how it completes:
 *
 * With a completion ring, a second ring that the consumer produces, a
 * request starts with struct upcie_ring_req and its completion is one
 * struct upcie_ring_cpl with the request's tag. The consumer writes `head`
 * as it takes requests, and the producer places request `n` only while
 * `n - head < nslots`.
 *
 * By count, the consumer writes `completed`: every request below it has
 * succeeded and written its results. The consumer does not write `head`,
 * and the producer places request `n` only while `n - completed < nslots`.
 * A slot's content is the consumer's own. The first request that fails stops
 * the ring: the consumer moves `completed` up to it, writes `fail_req`,
 * `fail_status` and `fail_info`, and then `state` with release; the producer
 * reads `state` with acquire before it reads the other three. Requests at or
 * above `completed` may have run, in whole or in part, so the producer does
 * not read their results, and a request must be safe to run again. Once the
 * producer sets `stop`, the consumer completes every request below `tail`,
 * unless the ring fails first, and then writes `state` as
 * UPCIE_RING_STATE_STOPPED with release.
 *
 * Ordering, at system scope when the parties are on either side of PCIe: the
 * producer writes a request's slots, then `tail` with release; the consumer
 * reads `tail` with acquire before it reads the slots below it. The consumer
 * finishes reading a slot, and by count writes the request's results, before
 * it writes `head` or `completed` past it with release; the producer reads
 * that counter with acquire before it writes the slot again or reads the
 * results. Storing `tail` is the doorbell.
 *
 * A party that waits for the other MAY ask to be woken: it writes, in its own
 * line, `wake_at` and then `flags` with UPCIE_RING_FLAG_NEED_WAKEUP, and with
 * UPCIE_RING_FLAG_WAKE_AT when `wake_at` holds the count it waits for; it then
 * reads again what it waits for, and waits only while that has not arrived.
 * The other party writes its counter and then reads the waiter's `flags`;
 * both of those pairs of accesses are sequentially consistent. How a party is
 * woken, a socket or a device's interrupt, is the ring's setup's.
 *
 * The header compiles on its own, without upcie/upcie.h, as C, C++ and
 * OpenCL C; as OpenCL C without the inline helpers.
 *
 * @file upcie_ring.h
 */

#ifndef __UPCIE_RING_H
#define __UPCIE_RING_H

#ifdef __OPENCL_C_VERSION__
// OpenCL C names the fixed-width types otherwise, and has no stdint.h or stddef.h
typedef ulong uint64_t;
typedef uint uint32_t;
typedef ushort uint16_t;
typedef uchar uint8_t;
#ifndef UPCIE_STATIC_ASSERT
#define UPCIE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg);
#endif
#ifndef offsetof
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
#else
#include <stddef.h>
#include <stdint.h>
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
#endif

// clang-format off

/** The line of a ring that only its producer writes */
struct upcie_ring_prod {
	/** The requests placed, from 0 */
	uint64_t tail;
	/** By count: nonzero once the producer asks the consumer to end */
	uint64_t stop;
	/** With UPCIE_RING_FLAG_WAKE_AT: the consumer's count the producer waits for */
	uint64_t wake_at;
	/** UPCIE_RING_FLAG_*: what the producer waits for */
	uint32_t flags;
	/** Reserved, zero */
	uint32_t _rsvd0;
	/** Reserved, zero */
	uint8_t _rsvd1[32];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ring_prod) == 64, "upcie_ring_prod")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_prod, tail) == 0, "upcie_ring_prod.tail")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_prod, stop) == 8, "upcie_ring_prod.stop")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_prod, wake_at) == 16, "upcie_ring_prod.wake_at")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_prod, flags) == 24, "upcie_ring_prod.flags")

/** The line of a ring that only its consumer writes */
struct upcie_ring_cons {
	/** By count: UPCIE_RING_STATE_* */
	uint64_t state;
	/** By count: every request below it has succeeded */
	uint64_t completed;
	/** By count: the request that failed, equal to completed once the ring failed */
	uint64_t fail_req;
	/** By count: UPCIE_RING_FAIL_*, why the request failed */
	uint16_t fail_status;
	/** By count: the detail of fail_status, such as which argument */
	uint16_t fail_info;
	/** UPCIE_RING_FLAG_*: what the consumer waits for */
	uint32_t flags;
	/** With a completion ring: the requests taken, from 0 */
	uint64_t head;
	/** With UPCIE_RING_FLAG_WAKE_AT: the producer's tail the consumer waits for */
	uint64_t wake_at;
	/** Reserved, zero */
	uint8_t _rsvd[16];
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ring_cons) == 64, "upcie_ring_cons")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, state) == 0, "upcie_ring_cons.state")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, completed) == 8, "upcie_ring_cons.completed")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, fail_req) == 16, "upcie_ring_cons.fail_req")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, fail_status) == 24, "upcie_ring_cons.fail_status")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, fail_info) == 26, "upcie_ring_cons.fail_info")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, flags) == 28, "upcie_ring_cons.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, head) == 32, "upcie_ring_cons.head")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cons, wake_at) == 40, "upcie_ring_cons.wake_at")

/** The two lines of a ring placed together */
struct upcie_ring {
	struct upcie_ring_prod prod;
	struct upcie_ring_cons cons;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ring) == 128, "upcie_ring")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring, cons) == 64, "upcie_ring.cons")

/** In flags: the party waits for the other's counter, and a wake-up */
#define UPCIE_RING_FLAG_NEED_WAKEUP 0x1U
/** In flags, with UPCIE_RING_FLAG_NEED_WAKEUP: wake the party only once the counter reaches wake_at */
#define UPCIE_RING_FLAG_WAKE_AT 0x2U

/** In state: the consumer takes requests */
#define UPCIE_RING_STATE_RUNNING 0
/** In state: the consumer ended, as stop asked */
#define UPCIE_RING_STATE_STOPPED 1
/** In state: a request failed, fail_req says which */
#define UPCIE_RING_STATE_FAILED 2

/** In fail_status: an opcode the consumer does not know */
#define UPCIE_RING_FAIL_OPCODE 0x0001
/** In fail_status: an argument out of range; fail_info says which */
#define UPCIE_RING_FAIL_ARGUMENT 0x0002
/** In fail_status: flags or a reserved field not zero */
#define UPCIE_RING_FAIL_RESERVED 0x0003
/** In fail_status: tail more than nslots ahead of completed */
#define UPCIE_RING_FAIL_OVERRUN 0x0010
/** In fail_status: tail moved backwards */
#define UPCIE_RING_FAIL_TAIL 0x0011
/** In fail_status: a bound of the consumer's own, such as a full table */
#define UPCIE_RING_FAIL_BOUND 0x0012
/** In fail_status: the first of the consumer's own statuses, 0x0100 to 0x01ff */
#define UPCIE_RING_FAIL_DOMAIN 0x0100

/** The shortest slot of a ring that completes by count */
#define UPCIE_RING_SLOT_NBYTES_MIN 8

/**
 * The start of every request in a ring with a completion ring
 */
struct upcie_ring_req {
	/** Chosen by the producer, and returned in the request's completion */
	uint64_t tag;
	/** The consumer's operation */
	uint16_t opcode;
	/** The consumer's flags for the operation */
	uint16_t flags;
	/** The consecutive slots the request takes, at least 1 */
	uint16_t nslots;
	/** Reserved, zero */
	uint16_t _rsvd;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ring_req) == 16, "upcie_ring_req")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_req, tag) == 0, "upcie_ring_req.tag")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_req, opcode) == 8, "upcie_ring_req.opcode")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_req, flags) == 10, "upcie_ring_req.flags")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_req, nslots) == 12, "upcie_ring_req.nslots")

/**
 * The start of every completion in a completion ring
 */
struct upcie_ring_cpl {
	/** The tag of the request */
	uint64_t tag;
	/** 0 when the request succeeded, else a positive errno */
	uint32_t error;
	/** The consumer's status, such as a device's */
	uint32_t status;
};

UPCIE_STATIC_ASSERT(sizeof(struct upcie_ring_cpl) == 16, "upcie_ring_cpl")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cpl, tag) == 0, "upcie_ring_cpl.tag")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cpl, error) == 8, "upcie_ring_cpl.error")
UPCIE_STATIC_ASSERT(offsetof(struct upcie_ring_cpl, status) == 12, "upcie_ring_cpl.status")

// clang-format on

#ifndef __OPENCL_C_VERSION__

/**
 * The slot where request @p n starts, in @p slots of @p nslots slots of
 * @p slot_nbytes each
 */
static inline void *
upcie_ring_slot(void *slots, uint32_t nslots, uint32_t slot_nbytes, uint64_t n)
{
	return (uint8_t *)slots + (size_t)(n & (nslots - 1)) * slot_nbytes;
}

/**
 * The slots a producer at @p tail may still fill, given the consumer's
 * @p freed, its head or its completed
 *
 * @return The free slots, 0 when the ring is full or the counters are
 * inconsistent
 */
static inline uint64_t
upcie_ring_room(uint64_t tail, uint64_t freed, uint32_t nslots)
{
	uint64_t used = tail - freed;

	return (used >= nslots) ? 0 : nslots - used;
}

#endif // __OPENCL_C_VERSION__

#endif // __UPCIE_RING_H
