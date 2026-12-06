# Moving HOMI and oXIO to the uPCIe device server protocol

This plan is kept out of `docs/src`, as `device-servers.md` is. It takes the
protocol on `wip` as its base, and the inventories the xNVMe and oXIO
sessions made of their code on 2026-12-04: xNVMe at b5bd6b989, oXIO at
fb07cb80. On 2026-12-05 xNVMe has steps 1 to 3 of section 2 running on a lab
host and step 4 built, and oXIO has step 1 of section 3 committed and step 2
running locally; neither project has merged any of it.

## 1. What the protocol must settle before 0.1

A release of uPCIe that carries upcie_ipc, as protocol version 0.1, comes
after both migrations: xNVMe with HOMI and oXIO work end to end on the
protocol first, built against the unreleased `wip`, so that what they find
changes the wire format before anything is released. A version 0.x is not
stable, and both ends must speak the same one, so each change of the wire
format after a release costs every project a coordinated update. The items below change the wire format or the
server base, so they are settled before 0.1. Each names who
needs it and a proposal; the ones marked as a decision are for the
maintainer.

| # | Item | Needed by | Proposal |
|---|---|---|---|
| 1 | Payloads longer than 64 KiB: oXIO's status blob is 80672 bytes, its profile summary 64 KiB plus 296, its batches 128 KiB | oXIO | Decided: no. A message stays within the agreed length, at most `UPCIE_IPC_MSG_NBYTES_MAX`, 64 KiB. A domain returns a longer result in parts, over several `DOMAIN` commands, as oXIO's status blob and profile summary. Batches go to channels in step 5, and until then are posted `DOMAIN` commands split at 64 KiB. A payload in a memfd was built and dropped: it added a second framing rule and a second way for a client to make the server read a descriptor |
| 2 | The domain decides how the heap is allocated, under one lock | HOMI (2 MiB granules, queue memory from the same heap) | `heap_alloc` and `heap_free` callbacks of the domain, called by the base under its lock; the base's allocator is the default. Decided: `dmamem_heap` takes no lock of its own. A domain whose heap is also allocated from without a server guards it with a lock of its own, taken inside the base's, and reports the bytes allocated through `heap_used`. The queue-pair create and delete of `nvme_controller.h` split into heap phases and admin phases, so that no admin command runs under the lock that guards the heap |
| 3 | A domain command names a device that need not exist | HOMI | A base helper the domain calls, which answers `ENODEV`, `EPERM` and `EIO` as the base does for its own operations. No wire change |
| 4 | Address spaces other than the IOMMU's: a GPU VA per context, and no IOMMU at all (oXIO's emulated card) | oXIO | Done: a server holds an address space per client besides its own at index 0, added and removed while it serves. `upcie_server_aspace_add()` adds one, of the new kind `UPCIE_IPC_ASPACE_KIND_DEVICE` for a device's own addresses or of an IOMMU kind, and says whether the server mapped the heap into it and whether an IOMMU translates the device's addresses; `upcie_server_dev_aspace()` puts a device in it, and the domain's attach puts one client's attachment in it with `upcie_server_conn_aspace()`, as a GPU context per client. ATTACH answers with the attachment's address space, and passes the heap and the address-space descriptor only where they hold. `DMA_MAP` lands there, with its IOVA policy, and the mapper is told which; overlaps are checked per address space. `upcie_server_region_enter()` takes the address space. `MAP_REPORT` applies to attachments in address space 0, whose descriptor alone is passed. A mediated client learns and names addresses in a device's own address space, and the emulated card is one. Decided: the mediated arrangement may run without an IOMMU, with a pin limit; in an address space of `UPCIE_IPC_ASPACE_KIND_NONE` the server checks every address a request names |
| 5 | Channel entries longer than one slot (oXIO's operations run to 5704 bytes) | oXIO | Done: a request takes consecutive slots, `nslots` in `struct upcie_ring_req`, up to the channel's `sq_entry_slots_max`, which the domain sets; a request holds one credit whatever its slots |
| 6 | Channels that complete in order (oXIO's queues run in order, and clients pipeline 128 operations) | oXIO | A `CHANNEL_CREATE` flag by which the domain promises completion in order |
| 7 | A wake that does not wait behind a pending command | oXIO | A `SOCK_SEQPACKET` socketpair per channel, one end passed in the reply to `CHANNEL_CREATE`; wake-ups in both directions are one-byte messages on it, the `CHANNEL_WAKE` operation is gone, and the server sends and reads with `MSG_DONTWAIT` on its own end, which nothing the client does to its end can block. Done: a channel no longer uses the connection after its creation. Not an eventfd, for the reason section 11 of the specification gives: a client that reads it between the server's `poll()` and `read()` would block the server |
| 8 | `CHANNEL_DESTROY` waits without bound for the device | oXIO | The domain may abort what the device holds, and completes each aborted request with `ECANCELED` |
| 9 | The teardown order: `upcie_server_term()` closes a client's socket after the domain's release, while HOMI's clients fail their in-flight commands only when the socket goes | HOMI | `upcie_server_term()` shuts every client's socket down first |
| 10 | 1024 regions per client, counting mappings, heap allocations and domain memory together | HOMI (not measured whether any workload exceeds it) | A server field for the limit |
| 11 | The heap's descriptor is -1 for a heap without an IOMMU | HOMI | The hostmem heap keeps its memfd, so that ATTACH can pass it |
| 12 | The name of the NVMe domain, and where its header lives | HOMI | Decided: "nvme", with `include/upcie/nvme/nvme_ipc_msg.h` in uPCIe beside the NVMe structures it embeds. It moves with the NVMe driver, under the same name, if the driver moves to xNVMe. Done: the header defines `NVME_IPC_OP_CTRLR_RESET`, a notice to every client of a controller whose reset succeeded, and `NVME_IPC_OP_QPAIR_FREE` hands back a queue pair lost to it |
| 13 | A process that drives its devices itself, without a server, as xNVMe does without HOMI, has a code path of its own | xNVMe | Decided: the process serves itself. `upcie_server_connect_local()` connects a client in the server's own process over a socket pair, whose requests step the server while they wait, so the served and the unserved case are one code path |

Items 2 to 13 are done on `wip`, and item 1 is decided against.

Items 5 to 8 concern channels only, which HOMI does not use, since its
clients drive their NVMe queues themselves. They go into 0.1, as decided, so
that oXIO's step 5 needs no new version.

Two items are not about the wire and stay with the projects. Neither
`struct upcie_ipc_conn` nor a connection's notices are safe to use from two
threads, so xNVMe serialises its idle check with its requests.
`upcie_ipc_mem` serves one device; mapping the heap once for several
devices, and mapping through a type1 container, are client-side changes in
uPCIe that xNVMe's GPU paths need.

## 2. xNVMe and HOMI

xNVMe ships its client and server together, and serves the old socket beside
the new one for one release, as section 3 of `device-servers.md` says. The
order of xNVMe pull requests:

1. Build against uPCIe's `wip`, and bump `subprojects/upcie.wrap` to the
   release of section 1 once it exists. The NVMe backend opens a `struct upcie_aspace` with the heap's memory, opens
   each device into it with `upcie_aspace_device_open()`, into `ctrlr->dev`,
   and then opens the controller with `nvme_controller_open()`;
   the three `nvme_controller_open_dmamem_*()` functions and their context
   structs are gone, and `ctrlr->func` is `ctrlr->dev.func`. Nothing else
   changes, and the HOMI jobs still run `nvme_cplane`.
2. Split HOMI's NVMe operations out of the `nvme_cplane` dispatch into
   functions both transports call, and put the heap under one lock. No wire
   change; `test_homi.py` and `test_homi_cuse.py` cover it.
3. A upcie_ipc listener on the server base, beside the `nvme_cplane` one:
   VERSION, observers, ATTACH, BAR0 by region information, the heap, STATUS
   and MAP_REPORT. The devices are added with `upcie_server_dev_add()` and
   the address space with `upcie_server_use_aspace()`, which maps client
   memfds into an iommufd or a type1 container, and dma-bufs that vfio-pci
   exported into an iommufd; HOMI adds its own mappers for GPU dma-bufs and
   for no IOMMU.
   Every controller stays in address space 0, as all attach to one IOAS or
   container, and dma-bufs are mapped per controller in `ops.dma_map` by
   `dev_index`. New cijoe tests speak upcie_ipc from Python, as `test_homi.py` does for
   `nvme_cplane` today.
4. The NVMe domain in the server, from `include/upcie/nvme/nvme_server.h`
   in uPCIe until the NVMe driver moves to xNVMe: the controller's base, admin commands,
   queue pairs in the heap and in client memory, release with the stop
   callback, the status blob, and dma-bufs through `iommu_map_pa`. The
   domain has one message path and two ways to complete it. Without
   controller threads, as in the process that serves itself in step 5, it
   submits the admin command in `handle` and polls its completion there.
   Served HOMI returns `-EINPROGRESS` from `handle` and answers with
   `upcie_server_send()` from the controller's thread, as today, since
   `handle` runs under the base's lock and a Format NVM or Sanitize polled
   there would hold every client of every controller for its duration. Its
   `handle` checks a queue pair's command and holds the client's regions
   with `nvme_server_qpair_hold()`. The controller's thread allocates the
   queues with `nvme_controller_io_qpair_alloc()` under the domain's lock that
   guards the heap, and releases that lock before it submits their creation
   with `nvme_controller_io_qpair_create_cmds()`. The
   library starts no thread either way. A test runs a long admin command on
   one controller while a client of a second does `HEAP_ALLOC` and
   `DMA_MAP`. HOMI's release returns an errno when a delete of a queue in
   the heap failed or timed out, which has the base call stop before it
   frees the client's heap memory; queues in client memory are held as
   regions instead. Stop runs for every controller of the client on the
   thread that called `upcie_server_done()`, under the base's lock, and must
   not wait for another controller's thread. HOMI's stop returns 0 for a
   controller whose deletes succeeded, acts directly on the controller whose
   thread it runs on, and returns an errno for any other, which has the base
   clear Bus Master Enable; a client of several controllers whose release
   fails on one may so fail another for all its clients. HOMI's stop returns
   0 only when both deletes of the client's queues succeeded or an abort was
   confirmed, and `UPCIE_SERVER_STOPPED` or an errno when a
   delete timed out, which fails the controller for every client. A reset of
   a failed controller no longer waits for its other clients, so HOMI needs a
   path that sets the controller up again after the reset: a new admin
   queue, and the other clients' queues declared gone. The qids of clients
   attached before the reset stay reserved until each sends
   `NVME_IPC_OP_QPAIR_FREE` or goes, since such a client may still ring the
   doorbells of its old qids through its mapping of BAR0. The domain declares
   its status blob's length in `status_nbytes`, so that mappings cannot crowd
   the controller information out of `STATUS`. A test fails a delete, resets,
   and runs I/O from a second client across the reset.
5. The host client over upcie_ipc, with MAP_REPORT for
   `xnvme_buf_register()`, and a fallback to `nvme_cplane` for an old
   server. Without a server, xNVMe runs the server in its own process and
   connects with `upcie_server_connect_local()`, so that it takes the same
   path; the non-served path of `xnvme_buf_register()` goes with it. Since
   the NVMe domain answers on the thread that steps, the process starts no
   thread for it. One
   connection carries one request at a time, so xNVMe keeps one connection
   per process and takes a lock around each request on it, since
   `xnvme_buf_register()` and `xnvme_buf_alloc()` run on any thread. One
   connection per thread would not do: a client's regions belong to its
   connection, so a buffer registered on one thread could not be freed on
   another, and each connection takes one of the server's 64 slots. Every
   allocation and registration then becomes a request over a socket,
   serialised by the lock, where `nvme_cplane_iommu_*` is a direct call
   today. The base keeps a client's mappings in an array of `maps_max`
   entries, allocated per connection and searched linearly under the base's
   lock, so the pull request names the `maps_max` xNVMe sets. It reports
   xNVMe's perf-buf results with that `maps_max`, for register, heap and
   lookup, before and after, with more than one thread, so that the cost is
   known before it is merged.
6. The removal of the upcie-cuda and upcie-hip backends, decided on
   2026-12-05. It lands before step 5, so that the host client of step 5
   has no GPU backend to carry. The upcie backend keeps the setup that
   names no GPU vendor: `xnvme_buf_register_dmabuf()` registers memory by
   a description laid out as `struct upcie_mem_info`; `xnvme_queue_create()`
   with the `external` option creates a queue pair that an accelerator
   drives, and `xnvme_queue_get_info()` describes its queues and doorbells,
   each as a `struct upcie_mem_info`, so that the host code of an
   accelerator can turn down a queue whose memory the accelerator does not
   reach; the `cq_mirror` option creates a queue for I/O that an accelerator
   assists. The device code is xNVMe's aisio headers, which need neither
   libxnvme nor uPCIe and compile as C, C++, CUDA, HIP and OpenCL C, and
   the host code per vendor is a library outside libxnvme, built on uPCIe's
   `cudamem_*` and `hipmem_*` helpers. In the served case a GPU client
   imports the controller's doorbells as a dma-buf from
   `UPCIE_IPC_OP_DEVICE_REGION_EXPORT`. The NVMe domain exports the
   doorbells of BAR0 to a delegated client, from SQ0TDBL to the end of the
   page that holds the last I/O queue's doorbell, and not the doorbells of
   the client's own queues alone, since a dma-buf outlives the queues.
7. `libxnvme_cplane.h` over the observer STATUS, with its signatures
   unchanged. It can land before step 5.
8. One release later, the removal of the `nvme_cplane` listener, the
   fallback and the raw `nvme_cplane` tests. Since step 5 serves the process
   itself, nothing in xNVMe uses `nvme_cplane_iommu_*` any more, and
   `nvme_cplane.h` can leave uPCIe after this step.

Nothing in `include/upcie/nvme/` moves into xNVMe for the migration. The
NVMe domain, `nvme_server.h`, serves controllers the application opened and
handed to it, which is what HOMI does today. It moves to xNVMe with the NVMe
driver, later.

## 3. oXIO

oXIO ships its server, its C client and its tools in one repository, so each
step switches all of them at once. The order:

1. A Rust mirror of `upcie_ipc_msg.h` with layout tests against the C
   header, and tests of the specification's MUSTs over a socket pair. No
   behaviour changes.
2. The transport. VERSION, admission with refusal by text, the outbox and
   observers; every oXIO request becomes a `DOMAIN` command with its payload
   unchanged, the counter and client pages pass through a `DOMAIN` command,
   and batches are posted `DOMAIN` commands split at 64 KiB. The server, the
   C client, the `oxio` tool, `oxio-mgmt-server` and the tests switch
   together, and fuzzing moves to the new framing. The status blob and the
   profile summary are read in parts, as item 1 decides. oXIO stops
   telling a dma-buf by `fstatfs()` on the serving thread.
3. ATTACH with the domain's attach callback for context quotas, and release
   with the stop callback, which destroys or resets the context.
4. Memory as regions: registered memfds and imports become `DMA_MAP` and
   `DMA_UNMAP`, and the client drains its queues before it unmaps, since
   `DMA_UNMAP` answers `EBUSY` instead of waiting. VRAM, the heap and globals
   are entered as domain memory into the session's address space of
   `UPCIE_IPC_ASPACE_KIND_DEVICE`, which the attach callback creates for each
   `CONTEXT_ATTACH`, on the card and on the emulated card alike.
5. Queues as channels: `CHANNEL_CREATE` with oXIO's payload, submission
   entries for batches, completion entries for the counter page, and the
   wake path for `NOTIFY_FD`. Needs items 5 to 8. oXIO's server honours
   `UPCIE_RING_FLAG_WAKE_AT`, and its clients wait for an armed ticket
   with `upcie_ipc_channel_wait_for()`. On WSL2, waiting for the last of 8
   requests at 1 us each took 37 us against 19 us when woken at every
   completion, while 32 and more requests gained; the step measures this on
   a lab host before oXIO's clients wait so for small batches.
6. The removal of oXIO's own operations, its framing and the old fuzz
   harness.

## 4. Decisions taken

The protocol is named the uPCIe device server protocol; its C definitions
keep the prefix `upcie_ipc`. The library starts no thread; a domain answers
on the thread that steps, or later from a thread its server starts where it
needs one. No message is longer than the agreed length, at
most 64 KiB (item 1). The NVMe domain is "nvme", with its header in
uPCIe (item 12). The mediated
arrangement may run without an IOMMU (item 4). The channel items 5 to 8 go
into 0.1. The first version is 0.1; 1.0 is kept for when the protocol is
stable.
