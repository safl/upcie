# Device servers on a shared uPCIe layer

Status: a plan. Of it, the protocol of section 3 and the server base of
section 4 are implemented. Every name this plan introduces
is marked "(proposed)" where it first appears. Every other identifier was
read in the code at these revisions: uPCIe `main` at 9f6780c and the branch
`pci-dmamem` at 6e780f4, xNVMe `main` at e6b6b4ed3, urdma `main` at 2c60436,
systems-devenv `main` at 08c8fed (v0.20.0), Linux at fd179f8a05be (606
commits after v7.3-rc4), and QEMU's `hw/misc/edu.c` as last changed by
195801d700.

This file is kept out of `docs/src`, so that Sphinx does not publish a plan as
a description of uPCIe.

## Goal

A device server is a process that holds a PCIe device bound to `vfio-pci` or
`uio_pci_generic` and lets other processes, its clients, use it. Three use
cases need one:

* Storage: an NVMe controller, served by xNVMe's HOMI server.
* Networking: an RDMA NIC, for urdma.
* Compute: a GPU that runs work on behalf of its clients.

Each server repeats the same PCIe and memory work: opening the device,
building the IOMMU address space, allocating DMA memory, making client memory
and dma-bufs reachable by the device, admitting clients over a socket,
releasing what a client held when it disconnects or dies, and reporting
status. uPCIe implements that work in one place. Each server adds what is
specific to its device: NVMe queues and admin commands, GPU contexts and
work, NIC queue pairs and keys. This plan calls that part the server's
domain. uPCIe does not model the domain. It carries the domain's messages as
an opaque payload that the server interprets.

## 1. Three ways a server shares a device

The use cases differ in how much of the device a client holds. The layer has
to serve all three.

### Storage: the client drives the device

HOMI gives a client the heap, all of BAR0 and, behind an IOMMU, the iommufd
or type1 container, in the reply to `NVME_CPLANE_OP_INIT_CONNECTION`. The
client maps its own memory into the address space with
`nvme_cplane_iommu_map()`, at an IOVA equal to its virtual address, and
submits I/O itself. The server creates queues and submits admin commands. No
I/O passes through the server.

One HOMI server holds up to `XNVME_CPLANE_MAX_CTRLRS` (64) controllers, which
share one address space and one heap, so that a buffer registered once is
reachable by every controller. HOMI runs one reader thread and one thread per
controller. `cplane_serve_owe()` queues queue, admin and memory-registration
requests to the controller's thread, and that thread
(`cplane_serve_admin_main()`) answers them. HOMI admits only clients that run
under its own uid (`xnvme_be_upcie_cplane_peer_check(sock, 0)`). It listens
on `/tmp/xnvme-homi-<id>.sock`.

This arrangement requires of the layer: more than one device in one address
space; an IOVA policy of "IOVA equals the virtual address"; handing a client
the address-space descriptor and a whole BAR; and the three backends, vfio
cdev with iommufd, vfio type1 and `uio_pci_generic`.

What the arrangement lacks today is a record of client mappings. The
`nvme_cplane.h` header says of a client's own mappings that "the server
neither hears of them nor removes them", and that a client that dies "leaves
them until the address space goes".

### Compute: the server mediates everything

A GPU server is the main case of full mediation. A client is given no device
descriptor and no IOMMU descriptor. The client hands memory to the server as
a memfd sealed against shrinking, or as a dma-buf, and the server maps it
into the GPU's address space at an IOVA the server allocates. Every
operation passes through the server, from memory registration to batches of
work. Because every operation passes through the server, the server can
count the memory each client pins and the bytes it moves, and can export a
range of VRAM to a client as a dma-buf.

This arrangement requires of the layer one device per server, with an
address space of its own and IOVAs confined to a window the server gives
(`iommufd_ioas_allow_iovas()`). It requires registration of memory passed as
a descriptor and mapped by the server, and export of a BAR range as a
dma-buf (`vfio_device_bar_export_dmabuf()`). Its messages have to be of any
length, since a batch of work is larger than the 80-byte payload of
`struct nvme_cplane_msg`, and the server has to send messages no request
asked for, for events and faults. It admits more than one uid with full
access, admits observers who may read status and nothing else, and limits
what each uid pins. It needs an open that does not reset the device:
`vfio-pci` resets a function on open when its `reset_method` is set, so a
GPU server has to clear `reset_method` before it opens the card. The vfio
cdev with iommufd is the only backend it needs.

### Networking: the client holds part of the device

urdma today uses a NIC that the kernel drives, through libibverbs
(`include/urdma_verbs.h`). Its README names the next step: a user-space
driver for a NIC bound to `vfio-pci`, sharing one iommufd address space with
an NVMe controller and with GPU memory. The first candidate is AMD Pensando's
ionic.

urdma has no user-space driver to read yet, so the requirements below are
taken from the kernel's ionic RDMA driver, `drivers/infiniband/hw/ionic/`.
The driver allocates one doorbell page per user context (`ionic_get_dbid()`)
and maps that page of the doorbell BAR into the process, and no other
doorbell page. It allocates protection-domain ids (`ionic_get_pdid()`) and
memory-region ids (`ionic_get_mrid()`) from pools of the device. It creates
a memory region by an admin command (`IONIC_V1_ADMIN_CREATE_MR`) that
carries a table of the region's DMA addresses. Its event queues each signal
through an interrupt.

In this arrangement the client holds its doorbell page and the memory of its
queues, and the server holds the admin queue, the keys and the address space.
The layer therefore has to provide: a registration whose page IOVAs the
domain can read, with a callback to the domain when the registration is
removed; interrupt vectors as eventfds, which `vfio_device_set_irqs()` can
set up; messages no request asked for; and no bound on how many objects a
client holds, which follows from the layer not modelling them.

A NIC server starts in the storage arrangement: clients of the server's own
uid, given the whole BAR. A grant of one BAR page becomes a core operation
only after it is shown, on Linux 6.19 or later in a guest with an IOMMU, that
a process can mmap one page of a dma-buf that `vfio-pci` exports from a BAR.
At fd179f8a05be that is not possible: `vfio_pci_dmabuf_ops` in
`drivers/vfio/pci/vfio_pci_dmabuf.c` has no `.mmap`, and
`dma_buf_mmap_internal()` returns `-EINVAL` for a dma-buf without one. The
grant therefore needs a kernel change first. Which doorbell page belongs to
which client is state of the NIC domain.

### Sharing a device with clients that do not trust each other

The storage arrangement is safe only among clients that trust each other. A
device trusts its queues, its doorbells and every address in a command it
fetches, and whoever writes those decides where the device reads and writes.
A HOMI client writes all three. It holds all of BAR0, so it can write every
queue's doorbell, and its commands carry IOVAs, which can name any page of the
address space, the server's heap and other clients' memory included. Mapping
less of BAR0 does not help: an NVMe controller places its doorbells
`4 << CAP.DSTRD` bytes apart (`NVME_CAP_STRIDE()` in `include/linux/nvme.h`),
so with `CAP.DSTRD` 0 every doorbell of the controller lies in one 4 KiB page.
No check the server makes holds once a client writes to the device itself.
HOMI is safe today because it admits only clients of its own uid.

A device can be shared with clients that do not trust each other if each client
writes only memory the device does not trust. Two arrangements do that, and
the server chooses one per client at `UPCIE_IPC_OP_ATTACH`, from the client's
credentials and the server's policy. A client the server trusts with the
whole device, such as one of its own uid, keeps the storage arrangement.

In the partitioned arrangement each client is given a function of its own,
such as an SR-IOV virtual function, or a PASID on a device that tags its DMA
by PASID. The IOMMU then gives each client an address space of its own: vfio's
cdev attaches a PASID to an IOAS with `VFIO_DEVICE_ATTACH_IOMMUFD_PT` and the
flag `VFIO_DEVICE_ATTACH_PASID`. The device keeps the partitions' queues and
doorbells apart, and the client submits to the device directly. The server
creates the partitions and assigns them. This is the only arrangement that is
both delegated and safe, and it depends on the device.

In the mediated arrangement the server owns the queues, the doorbells and the
PRP lists, in memory no client maps. A client places requests in a submission
ring in shared memory. The server copies each entry, checks the
copy, translates it into an NVMe submission entry, and writes the doorbell
once per batch. It reaps the completion queue and places completions in the
client's completion ring. Data is not copied: buffers stay in
client memory mapped into the address space. A request names its buffer by a
region handle, an offset and a length, never by an address. The handle is an
index into the client's region table, which the server holds, and
carries a generation number, so that translation is a bounds check and an
addition. The server checks that the opcode is on the list the domain set for
the client, that the namespace and the LBA range are within the client's
grant, that the length matches the LBA count and the controller's MDTS, that
the handle's generation is current, and that the offset and length lie within
the region. A region with I/O in flight stays pinned, and an unmap of it
returns `EBUSY`. The server keeps the regions of a client that dies pinned
until the device has completed that client's I/O. A channel has a credit per
entry of its completion ring, and a request holds one until the client has
taken its completion, so the server never waits for a client. The domain
takes fewer of a channel's requests at a time when the device's queue is to be
shared out.

Each ring is single-producer and single-consumer, with the head and the tail
on cache lines of their own and entries of a fixed size. Every entry carries a
tag, and completions arrive in any order. This is the model of PCIe 6.x
Unordered I/O: every request completes with its tag, and a requester that
needs order waits for a completion. The socket stays the control path: it
sets the rings up, passing their memory as a memfd and a socket pair per
channel, which carries the wake-ups when a ring is idle. An eventfd shared
with a client would let the client block the server's write to it. A socket message
per I/O does not scale. On the Ryzen 7
7840U below, `docs/design/bench/ipc_bench.c` sent 0.87M to 0.90M 64-byte
requests per second at one request per message, and 33M to 35M per second at
64 per message, against 121M to 128M per second through two polled rings. On
the EPYC 7532 below, where the two processes have L3 caches of their own, the
same figures were 0.42M to 0.47M, 10M to 11M and 26M to 34M.

The figures in this section and the next are the minimum and maximum of six
runs, in two sets of three, of `cijoe/tasks/bench_rings.yaml` and
`cijoe/tasks/bench_nvme_mediation.yaml`, the latter with the matrix in
`cijoe/configs/bench-epyc-02.toml`. The NVMe benchmark ran on uPCIe's NVMe
driver, which moved to xNVMe; uPCIe has it, its task and its matrix up to
62b57da1.

The cost of mediation was measured twice. `docs/design/bench/mediate_bench.c`
runs clients, one server and, per client, a stand-in for the device, each
on a physical core of its own, with no DMA and with doorbells in ordinary
memory. `docs/design/bench/mediate_nvme.c` runs client threads and one server
thread against NVMe controllers on `vfio-pci` and iommufd, reading 4 KiB at
random LBAs, and compares that with each client submitting to its own queue
pair directly. The checks and the translation take 4 to 7 ns per request for
4 KiB I/O and 14 to 25 ns for 128 KiB, where the server fills a PRP list.

With the stand-in and one to three clients, one server core mediated 18M to
26M 4 KiB I/Os per second on a Ryzen 7 7840U under WSL2, where all cores share
one L3 cache, and 5.4M to 7.5M per second on an EPYC 7532, where every two
cores have an L3 cache of their own. Forwarding requests without checks was up
to 36% faster. The server's
time goes mostly to moving each request, submission entry, completion entry
and completion between caches.

With controllers, the EPYC 7532 drove four Samsung 9100 PRO on Gen4 x4 links,
with the IOMMU translating, after an NVMe Format so that reads find
deallocated LBAs. 4 KiB reads are limited by bandwidth: one controller gave
1.8M IOPS, its link's limit, and the four together 2.8M to 3.4M. 512-byte
reads measure the command rate. One controller gave 4.0M IOPS, directly and
mediated alike. Four controllers gave 12.6M to 13.7M IOPS to four or eight
clients submitting directly, which spent 242 to 273 ns of their own cores per
I/O, and 13.1M to 15.2M IOPS through one mediating server core, which was
fully occupied at 66 to 76 ns per I/O. Clients submitting directly that waited 10 to 20 us
after each pass reached 16.0M IOPS, the four controllers' 4.0M each, at 41
to 49 ns per I/O, so one mediating core, not the controllers, set the 15M.

The cost per I/O on either side falls as batches grow. At that load the
server completed 450 to 1024 I/Os per pass over its clients and wrote a
doorbell for 2 to 3% of them, while a client polling its queue without
waiting completed about 2 per pass and wrote nearly one doorbell per I/O.
Waiting 20 us raised that client's batch to 80 and lowered its cost to 41
to 42 ns. With 256 commands outstanding per queue the wait cost no latency: by
Little's law the mean latency fell from 75 to 82 us to 64 us as throughput rose. At
equal batches direct submission costs less than mediation, 41 to 49 ns
against 66 to 76 ns per I/O. When completions trickle in, as at 4 KiB, the
server polls nearly empty queues and spends 290 to 565 ns per I/O, which
measures its polling and not its capacity. When the server waited between
passes so that 4 KiB completions collected into batches of 54 per queue, a
client on the server's L3 cache lowered the server's cost from 79 to 87 ns
per I/O to 49 to 55 ns, against 44 to 45 ns for the client submitting
directly.

On this processor one server core therefore mediates about 15M IOPS, and
100M IOPS takes about seven server cores, beside what the clients spend on
their rings, which was not measured. Batching clients submitting directly
would spend about five cores on the same rate. The server's threads belong
on the L3 caches of the clients they serve.

What the layer provides here is independent of NVMe: the rings and their
set-up over `upcie_ipc.h`, the region table with its generations and in-flight
counts, the credits, limits on what each client pins, a notice that a device
was revoked, and admission by the credentials `SO_PEERCRED` gives. A domain
provides the checks of its entries: the NVMe domain its opcodes, namespaces
and PRPs, and a GPU server those of its batches of work, which can move from
`UPCIE_IPC_OP_DOMAIN` to the rings.

## 2. What the layer owns

The layer is the bottom of a server, below the protocol and below the
domain. A server opens an address space, opens its devices into it, and
hands both to the server base, which serves them over the protocol; the
domain adds what is particular to the device class. Opening a device is the
same whether a server, a client in its own process, or a driver with no
protocol at all does it.

### PCIe association and bring-up

`struct upcie_device` in `upcie_device.h` is a function opened through the
interface of the driver it is bound to: a vfio device cdev bound to an
iommufd, a vfio type1 group, or `uio_pci_generic`.
`upcie_aspace_device_open()` reads the driver from sysfs and opens the
function through the interface that fits the address space. The handle maps
BARs, reads and writes the configuration space, sets and clears Bus Master
Enable, resets through vfio, and describes the device and its regions as
vfio-pci does, also under `uio_pci_generic`. A BAR is resized through
`pci.h`.

Device servers never bind or unbind drivers. The layer provides the helpers
that binding needs, for the programs that do bind: setting
`driver_override`, unbinding, binding, checking the IOMMU group, and listing
the processes that hold a device. xNVMe has these as `rebind()`,
`group_ok()` and `proc_holding()` in `lib/platform/linux/xnvme_driver_linux.c`,
and a tool that moves a GPU from its vendor driver to `vfio-pci` needs the
same. The checks of whether a device may be taken stay with the caller.
xNVMe returns an error when asked to unbind a controller whose namespace is
in use (`blockdev_in_use()`); a GPU tool checks the card's own state. The
`upcie` command of section 5 binds with these helpers.

### The address space

`struct upcie_aspace` in `upcie_aspace.h` is one iommufd IOAS, one type1
container, or none under `uio_pci_generic`. It is opened before its devices,
since vfio attaches a device to an address space as it opens it, and with
the memory its devices reach, carved at the open. One or more devices are
opened into it; the devices of one IOMMU group go into the same address
space. It grows by more hugepage memory, `upcie_aspace_mem_alloc()`, and by
dma-bufs, `upcie_aspace_dmabuf_map()`, the BAR of a peer device say. Memory
is mapped at an IOVA equal to its address, or allocated inside a window the
server gives. Mapping a range that overlaps one already mapped fails. A
server owns one address space for its devices, and may add one per client
besides, as section 4 describes.

### DMA memory

The layer provides the heap and allocations from it; registration of host
memory; import of a dma-buf through `IOMMU_IOAS_MAP_FILE`, through
`iommu_map_pa`, or as a table of physical addresses from the `dmabuf_import`
module; and export of a BAR range as a dma-buf. Host memory is registered in
one of two ways. A client that holds the address-space descriptor maps the
memory itself and reports the IOVA and length to the server. A client that
does not hold it passes the memory as a descriptor, and the server maps it.
Every registration has an owning client, and the layer removes a client's
registrations when the client disconnects or dies.

The client's half is `upcie_ipc_mem.h`, so xNVMe, a GPU device server and urdma do not each
write it. It attaches to the devices of one connection, maps the heap once
for all of them, chooses between the two ways for each registration, and puts
the heap's translation and every registration's into the registry of one
dmamem. A command then translates any buffer with one table load, wherever its
memory came from, and memory is mapped once however many registrations fall
inside it. What stays in a client
is its own API: xNVMe's `xnvme_buf_register()`, its reference counts per
address and its alignment rules.

## 3. The protocol

`include/upcie/upcie_ipc.h` (prefix `upcie_ipc_`) defines the protocol
between a client and any device server, and `include/upcie/upcie_server.h`
(prefix `upcie_server_`) the helpers for the server's end. The protocol
defines no domains. Its specification is `docs/src/upcie_ipc.md`. The
messages are C structures in `include/upcie/upcie_ipc_msg.h`, as the kernel's
UAPI headers define vfio and iommufd, and the specification includes them
from that header. The header asserts every size and offset, and switches over
every operation so that the compiler checks the operations' values.
Messages travel on a `SOCK_SEQPACKET` unix socket, one message per packet,
with descriptors passed by `SCM_RIGHTS`.

### What it takes from vfio-user

vfio-user is the protocol by which QEMU talks to a PCI device emulated in
another process. `upcie_ipc.h` takes its shape where the two do the same
work:

* the header: a 16-bit message id that the reply returns, a type that tells
  a command from a reply, a flag for a command that wants no reply, and a
  flag with a positive errno for a failed command;
* version negotiation: a major version that must match, a minor version that
  only adds, the longest message and the most descriptors each end accepts,
  and the IOMMU page sizes, as binary fields rather than vfio-user's JSON;
* `UPCIE_IPC_OP_DEVICE_GET_INFO`, `_DEVICE_GET_REGION_INFO` and
  `_DEVICE_RESET`, whose payloads are the structures of `<linux/vfio.h>`,
  with the argsz convention: a requester gives the room it has, and a reply
  that does not fit carries the argsz it needs;
* `UPCIE_IPC_OP_DMA_MAP` and `_DMA_UNMAP` for memory a client passes as a
  memfd or a dma-buf, with an unmap that must name one mapping exactly.

Operation numbers are its own. A message's layout follows vfio-user's, but
neither end speaks vfio-user. vfio-user's interrupt messages and its region
reads and writes are left out until a server implements them, since
vfio-user specified messages before implementing them and had to remove
them. Its JSON capabilities, its DMA reads and writes, and its migration
messages are left out.

### What it learns from vfio-user

vfio-user's review threads and issues name the mistakes `upcie_ipc.h`
avoids. A server's command that waited for a reply from the client
deadlocked against a client's command in flight, and vfio-user added a
second socket in 2023 to fix it; here a server sends only notices, which
want no reply. Writes sent without a reply lost their errors and were not
ordered against access through a mapped BAR; here only a domain's command
may be posted without a reply, its failure reaches the client in a notice
or ends the connection, and a client orders it against its own access to
mapped memory by a command that wants a reply, which the server answers
after every command posted before it. An error reply could carry no payload; here an operation may
say that its error reply carries one, as `UPCIE_IPC_OP_VERSION` does. The
device id that vfio-user's first draft had in its header was removed because
a client could name another client's device; here `dev_index` stays, and the
server base of section 4 checks it against what the connection attached to. Interrupts and
reset were defined for one client per device; here a server resets a device
only for its only user.

### What it adds

In vfio-user the server emulates a device for one client, and the client
owns the memory and the IOMMU. Here the server holds physical devices and the
IOMMU's address space and serves several clients, so `upcie_ipc.h` adds:

* `dev_index` in the header, since a server may hold more than one device;
* `UPCIE_IPC_OP_ATTACH`, which records the client as a user of a device and
  passes the heap and, where the client may map memory itself, the iommufd
  or type1 container of the address space;
* `UPCIE_IPC_OP_HEAP_ALLOC` and `_HEAP_FREE`, for DMA memory from the
  server's heap, and a description of each mapping in the heap, which
  without an IOMMU is a table of physical addresses;
* `UPCIE_IPC_OP_MAP_REPORT`, by which a client reports a mapping it made
  through a passed iommufd, which the server cannot see, and by which the
  server unmaps it when the client is done;
* `UPCIE_IPC_OP_STATUS` and observers, of section 4;
* `UPCIE_IPC_OP_DOMAIN`, of the next section;
* notices, commands from the server with no reply wanted, which a client
  handles while it waits for a reply.

Under `vfio-pci` the descriptor of a region a client may map is the vfio
device's own, which also reaches the other regions, the interrupts and reset.
A server passes it only to a client it trusts with the whole device, such as
a client of its own uid in the storage arrangement. A descriptor of the
region alone, a dma-buf of the BAR, cannot be mmapped at fd179f8a05be, as the
networking arrangement of section 1 describes.

### Domains

Everything domain-specific travels in `UPCIE_IPC_OP_DOMAIN`. It carries a
payload of any length up to the negotiated limit, and descriptors. The
server base hands the payload unread to the server's one domain handler. The
domain defines what is inside: its own operation numbers, its version and
its structures. A fully mediating server, such as a GPU server, can send
every operation through it, batches of work included. NVMe sends admin
commands and queue allocation, and keeps I/O in the client.

The reply to `UPCIE_IPC_OP_VERSION` names the server's domain and its
version, for example `nvme 1`. The client checks the string, and
uPCIe passes it along without interpreting it. uPCIe assigns no domain ids.
What two domains both need moves into the protocol in a minor version. A
sub-range grant of a BAR is the first candidate.

### Phasing in upcie_ipc

`upcie_ipc.h` shares nothing with `nvme_cplane.h`: not the header, not the
operation numbers, not the socket. A server serves both, each on a socket of
its own, while its clients move to `upcie_ipc.h`, and `nvme_cplane.h` stays
unchanged until no client uses it. xNVMe ships its client and server
together, so HOMI's clients move in one xNVMe release. That release drops
the old socket, so a client built against an earlier xNVMe release does not
connect to its HOMI, and a host upgrades the client and the server together.

### Serving a virtual machine

A server could also serve a guest of QEMU, as a device emulated over
vfio-user. That is a separate program: a vfio-user server that presents a
paravirtual device to the guest and is itself a client of a device server
over `upcie_ipc.h`. QEMU passes the guest's memory to it as descriptors in
vfio-user's `DMA_MAP`, which that program can forward in
`UPCIE_IPC_OP_DMA_MAP` unchanged, since the two share the layout. For a GPU
server this would give a guest every card the server drives, through one
paravirtual device. Whether `IOMMU_IOAS_MAP_FILE` accepts QEMU's guest
memory was not tried.

## 4. The server base

`struct upcie_server` in `include/upcie/upcie_server.h` is the server base. It
is library code; uPCIe ships no server program. Each server keeps its own
`main()`, its threads and its systemd unit, and drives the base from its own
loop. The base has no thread and no loop. `upcie_server_listen()` opens the
socket, `upcie_server_pollfds()` gives the descriptors to poll, and
`upcie_server_step()` accepts a connection, reads and answers one message, or
sends what waits for a client, without waiting for one: a reply or a notice
the client's socket cannot take waits in the connection's outbox, the base
stops reading a client whose outbox holds `outbox_read_max` messages, and it
ends the connection of one whose outbox would hold more than
`outbox_max_nbytes`. `upcie_server_notice()` sends a notice from any thread,
and drops it instead when the outbox holds as many messages as the domain
allows for that notice. `upcie_server_outbox()` and the domain's `drained`
callback let a domain hold back what it sends until an outbox empties. `upcie_server_adopt()` takes a socket connected by other
means.

The server hands the base what it opened. `upcie_server_dev_add()` adds a
`struct upcie_device`, and the base fills the device's status entry,
`struct vfio_device_info` and properties from it, answers region
information and reset through it, and clears Bus Master Enable through it
when a client's release fails. `upcie_server_use_aspace()` serves the
`struct upcie_aspace` the devices are in, with a mapper for memory passed in
`UPCIE_IPC_OP_DMA_MAP`: memfds and dma-bufs that vfio-pci exported into an
iommufd, memfds into a type1 container through a mapping of the server's.
The server adds the heap and its description. The base checks the command,
the overlap and the owner of a mapping, and the mapper in
`struct upcie_server_aspace_ops` maps and unmaps; a server replaces it where
it maps more, as GPU dma-bufs through `iommu_map_pa`. Without an IOMMU no
mapper is set yet, and clients use the heap.

`struct upcie_server_domain` holds the domain's name and its callbacks:
`handle` for `UPCIE_IPC_OP_DOMAIN`, `release`, `status` for the domain's
blob, and `region_info` and `reset`, which take the place of the base's
where a domain sets them, as one with queues on the device has to before a
reset. Each connection carries one pointer for the domain's state.

The base answers the other operations itself. It checks `dev_index`, refuses
region information and reset to a client not attached to the device, and
refuses reset while another client is attached. It keeps each client's heap
allocations, mappings and reported mappings, and lists them in the status;
when a status message cannot hold every mapping it lists part of them and
sets `UPCIE_IPC_STATUS_FLAG_MAPS_CUT`, and when it cannot hold every client
either, it lists part of those and sets `UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT`.

`release` runs before the base unmaps the memory of a client that
disconnected or died and frees its heap allocations, since a queue has to be
deleted before the memory under it is unmapped.
`xnvme_be_upcie_cplane_serve_conn_release()` keeps this order today. Every
mapping and heap allocation is a region with a handle, with or without an
IOMMU, and a queue names its memory by handle. The domain holds the region
under a queue with `upcie_server_region_get()` until the queue is deleted, so
an unmap of it returns `EBUSY`. When a hold outlives `release`, as when a
delete fails, the base calls the domain's `stop`, which aborts only that client's queues
where it can, so that the other clients keep the device. Failing that, the
base clears Bus Master Enable and marks the device failed until a reset.
Then it frees the client's memory; it keeps the memory only when the device
cannot be stopped at all. A domain that allocates
memory of its own for a client, as a GPU server allocates device memory,
enters it with `upcie_server_region_enter()`, and the client's requests name
it like any other region.
HOMI runs its queue and admin operations, registration and the release of a
client on the controller's thread (`cplane_serve_admin_main()`), which owns
the admin queue. So `handle`, `region_info`, `reset` and `release` may return
`-EINPROGRESS`, and the domain answers later with `upcie_server_send()` or
`upcie_server_done()` from any thread. The callbacks run under the base's
lock, which those two take. While an answer is owed,
`upcie_server_pollfds()` leaves that connection out and the base frees
nothing of it, as HOMI does today with `conn->owed`; a pipe in the poll set
wakes the loop when the answer has gone. `upcie_server_term()` waits for
owed answers, so the domain's thread runs until it returns.

`tests/test_upcie_server.c` runs the base against clients in another process
on a memfd heap with no device, with a domain that defers an answer and a
release to a thread of its own. `tests/test_upcie_server_nvme.c` serves an
NVMe controller in the guests, under `uio_pci_generic` and under `vfio-pci`.

One part of the plan is not built. A NIC domain needs to create a memory
region on each mapping, through `registered` and `unregistering` callbacks
(proposed) that run after the base maps and before it unmaps.

The base is C only, and this plan has no Rust implementation of it.

### Admission and observers

The base admits by socket credentials (`SO_PEERCRED`). A connection is
either a client with full access or an observer. An observer may send
`UPCIE_IPC_OP_VERSION`, `UPCIE_IPC_OP_STATUS` and
`UPCIE_IPC_OP_DEVICE_GET_INFO` only (`upcie_ipc_op_observable()`), and is
never sent a descriptor. HOMI will admit its own uid with full access,
root as an observer always, and the members of a group as observers when
started with `--observe <group>` (proposed). A GPU server has to admit more
than one uid with full access.

### Status

The reply to `UPCIE_IPC_OP_STATUS` is a generic record followed by an opaque
domain blob. Each kind of entry has its length in the record, so a reader of
one minor version steps over fields a later one appends.

The generic record describes what the layer owns. Per device: the BDF, vendor
and device id, backend, IOMMU group, command register, and the BARs with size
and whether they are mapped. Per address space: the kind, with the IOAS id
for iommufd, the devices attached, the IOVA policy, and the heap's size and
bytes in use. Per mapping: the kind (heap, host memory mapped by the client,
host memory from a descriptor, imported dma-buf, exported BAR range), IOVA,
length, owning client, and for a dma-buf its `st_dev` and `st_ino`. Per
client: pid, uid, command name, connect time, whether it is an observer, the
devices it attached to, and the count and bytes of its mappings by kind.

Two servers that report the same dma-buf inode, one as an export and one as
an import, are the two ends of one peer-to-peer path. Joining them this way
depends on the inode being the same in both processes, which was not
verified.

### Discovery

Servers register in `/run/upcie/` (proposed), one entry per device naming the
server's pid, domain and socket. uPCIe installs a tmpfiles.d entry that
creates the directory with mode 1777, that is world-writable with the sticky
bit. The HOMI socket moves from `/tmp` to `/run/upcie/`. For one release,
the xNVMe client looks in `/run/upcie/` first and then in `/tmp`.

### One server per address space

There is no host-wide broker that owns every device. With one process per
address space, a GPU fault, an NVMe admin timeout or a burst of NIC events
in one server does not stop another, and each domain's state stays in its
own process. Devices of different servers reach each other's memory through
dma-bufs. A server that wants a NIC and an NVMe controller in one IOAS
attaches both to its address space, since the layer allows more than one
device per address space. A host-wide view is assembled by a reader from the
registry and the status records.

### uio_pci_generic

Under `uio_pci_generic` the layer maps BARs through the sysfs resource files
(`pci_bar_map()`), and sets bus mastering through the configuration space in
sysfs. The address space is of kind none, and devices take physical
addresses. The heap is hugepages with a table of physical addresses
(`dmamem_from_hostmem_registry()`), and a dma-buf is imported as a table of
physical addresses through the `dmabuf_import` module.

There is no isolation: the device reaches all physical memory. The core
operations that need an IOMMU return `-ENOTSUP` under `uio_pci_generic`:
registration of memory from a descriptor, an IOVA window, BAR range export,
a sub-range grant, and reset through vfio. Where uPCIe is built without the
`dmabuf_import` UAPI header, the calls in
`include/upcie/experimental/dmabuf_import.h` are stubs that return
`-ENOTSUP`, and so does a dma-buf import.

## 5. The upcie command

`upcie` (proposed) is a command-line tool that inspects and changes what a
user-space driver depends on: PCIe devices and their drivers, the IOMMU,
hugepages, the uPCIe kernel modules, and the device servers. Its aims are
convenience and ease of use: one command shows what is missing and names the
command that fixes it, and one command moves a device to the driver it
needs. It is written in C on the uPCIe headers, so it reads and changes the
system through the same code that the servers use. Today uPCIe installs
headers, `upcie.pc`, and its example and test programs; `upcie` is its first
tool for users.

### The front-end

`upcie` is built as the `xnvme` front-end on xNVMe `main` is built
(`tools/xnvme.c`). `upcie` implements its built-in commands itself, and runs
a program `upcie-<name>` from its exec path as `upcie <name>` when `<name>`
is not a built-in. The exec path is `<libexecdir>/upcie`, or the
`:`-separated directories in `UPCIE_EXEC_PATH` (proposed). Another project
extends `upcie` by installing an `upcie-<name>` program on the exec path and
a `<name>.extension` file, which names a section of the overview and a
description, in `<datadir>/upcie/extensions` or the directory
`UPCIE_EXTENSION_DIR` (proposed) names. `upcie.pc` names both directories,
as `xnvme.pc` names `libexecdir` and `extensiondir`.

`upcie driver`, `upcie iommu` and `upcie hugepages` need root, so `upcie`
runs a program, and reads a `<name>.extension`, only when it can trust the
file, by the rules of `cli_untrusted()` in `tools/xnvme.c`. The file and its
directory, both as named and as `realpath()` resolves them, belong to root
or to the user running `upcie`, and no one but that user and their group can
write them. Under `sudo`, the user in `SUDO_UID` and the group in `SUDO_GID`
count as the user running `upcie`.

Bare `upcie` and `upcie --help` print the overview. `upcie --list-cmds`
prints the commands, for one hand-written bash completion script that asks
`upcie` what to complete. The man-pages are generated from the `--help` of
each command. A program on the exec path that has the name of a built-in is
neither run nor listed, since the built-in is found first, and a test checks
that the built-ins match what `upcie --list-cmds` prints with
`UPCIE_EXEC_PATH` set to a directory that does not exist.

### The built-in commands

`upcie env`, `upcie perf`, `upcie conform` and `upcie test` are built, and
docs/src/upcie-command.md describes them; the others are proposed. Each
prints its result as YAML, as `xnvme list`, `xnvme env` and `xnvme driver`
do, except `upcie conform`, which prints the Test Anything Protocol.

* `upcie env`: the IOMMU mode and groups, whether iommufd and the vfio cdevs
  are available, whether the vfio no-IOMMU mode is enabled, whether
  `vfio-pci`, `uio_pci_generic`, `dmabuf_import` and `iommu_map_pa` are
  available and loaded and at which version, the hugepages of each size and
  NUMA node, the hugetlbfs mounts, and the memlock limit. Each item that is
  missing carries a `hint`; once `upcie driver`, `upcie iommu` and
  `upcie hugepages` exist, the hint names the one that sets the item.
  `upcie env` changes nothing. `xnvme env` has the same form.
* `upcie list`: every PCIe function with its BDF, vendor and device id,
  class, driver, IOMMU group, the other functions in that group, the
  processes holding it, and the device server serving it, from the
  registry.
* `upcie driver <driver> <bdf>`: moves a function to `vfio-pci`, to
  `uio_pci_generic`, or back to its kernel driver, with the binding helpers
  of section 2, and prints the driver each function is on, whether that
  changed, and why not. It fails for a function held by a process or sharing
  its IOMMU group with a device on another driver. It checks nothing
  specific to a domain, so for a mass-storage function it fails and names
  `xnvme driver`, which checks mounts, device-mapper, md, LVM and swap,
  unless given `--force`.
* `upcie iommu`: prints the IOMMU mode, and sets it by rewriting the kernel
  command line, applied at the next boot, with the modes of the Python
  `iommu`: `pt`, `strict`, `off-for-uio` and `off-for-vfio`.
* `upcie hugepages`: prints the hugepage pools, reserves hugepages of a size
  on a NUMA node, and mounts hugetlbfs.
* `upcie servers`: every server in `/run/upcie/`, with the generic status
  record of each. `upcie` sends only `UPCIE_IPC_OP_VERSION` and
  `UPCIE_IPC_OP_STATUS`. A server that closes the connection is
  listed from its registry entry, with its status as not readable. `upcie`
  prints each server's domain blob as bytes, since it does not know the
  domain. It pairs dma-buf exports and imports by inode into peer-to-peer
  paths.
* `upcie perf`: times uPCIe's primitives, with no NVMe code: mapping and
  unmapping host memory in an iommufd IOAS for each size and page size (base
  pages, 2 MiB, 1 GiB), with the pages faulted in and untouched; the same in
  a type1 container; `IOMMU_IOAS_MAP_FILE` of a dma-buf; and
  `hostmem_heap_init()` and `hostmem_dma_malloc()` for each heap size; and
  `dmamem_va_to_iova()` in picoseconds per lookup, for each kind of memory a
  dmamem describes. A mapping is timed with a device attached to the address
  space, so that the IOMMU page tables are written. The timings hold for any
  device on `vfio-pci`.
* `upcie conform <socket>`: runs the checks of `upcie_ipc_conform.h` against
  the server listening at the socket, one connection per check, and prints
  the outcome in the Test Anything Protocol. `--list-checks` prints the
  checks, and `--check` runs a selection of them.
* `upcie test <name>`: runs the program `upcie-test-<name>`, as
  `xnvme test` runs `xnvme-test-<name>`. These are the tests of section 6.

The Python tools `devbind`, `hugepages` and `iommu`, each in its own
repository, do what `upcie driver`, `upcie hugepages` and `upcie iommu` do.
Once `upcie` covers them, the uPCIe documentation and the test rigs use
`upcie`, and retiring the Python tools is a decision for their
repositories.

xNVMe splits its benchmarks into two programs, on the branch
`perf-xfer-host` of safl/xnvme and not merged. `xnvme perf-buf register`
times `xnvme_buf_register()` and `xnvme_buf_register_dmabuf()` on each xNVMe
backend, and `xnvme perf-buf lookup` times `xnvme_buf_vtophys()`, which on
the uPCIe backend is `dmamem_va_to_iova()`, in nanoseconds per lookup over
batches of 1024. `xnvme perf-xfer htod` measures the bandwidth of CUDA and
HIP host-to-device copies as the reference for xNVMe's NVMe-to-GPU rates.
These three stay in xNVMe, since they compare backends that are not built on
uPCIe or measure the GPU runtime. `xnvme perf-buf heap` times device open and
close for each heap size, and its time is dominated by the start of the NVMe
controller. `upcie perf` times the heap without that start, and when
`upcie perf` exists, xNVMe removes `perf-buf heap`.

A domain tool adds the domain's view and checks on top of `upcie`. A planned
`xnvme mgmt status` (proposed), in xNVMe, would add namespaces, block devices
in use and NVMe queues per client.

## 6. Testing the layers below the domains

uPCIe's NVMe driver and the tests of it moved to xNVMe (step 13 of section
8). uPCIe's tests that need a device to do DMA, among them
`test_dmamem_dmabuf_registry_nvme.c`, `test_dmamem_nvme_vram.c` and
`test_upcie_server_nvme.c`, run `tests/nvme_min.h`, a minimal NVMe driver
that is not installed: the admin queue, one I/O queue pair, Identify, Read
and Write, with every buffer given as an IOVA. QEMU emulates an NVMe
controller and every host has one, so these tests run in CI and on the lab
hosts.

Two kinds of device cover the layers. QEMU's `edu` device tests raw data
transfer under `vfio-pci` and `uio_pci_generic`: the address space on each
backend, DMA memory, registration, dma-buf import and export, and
interrupts. An NVMe controller, emulated by QEMU in the rig or present in a
host, tests association and bring-up: binding and unbinding, the IOMMU
group, the holder list, the configuration space, the command register and
bus mastering, mapping BAR0 and reading the controller's registers (CAP, VS,
CSTS) through `mmio.h`, and reset through `vfio_device_reset()`. Reading the
registers needs no NVMe driver, and every host that runs uPCIe for storage
has a controller to read.

The `edu` device (`hw/misc/edu.c`) copies up to 4096 bytes between memory
and a buffer of its own at offset 0x40000, programmed by the registers 0x80
(source), 0x88 (destination), 0x90 (count) and 0x98 (command), and raises an
interrupt when a copy completes if the command asks for one. Its DMA mask is
28 bits by default, and the property `dma_mask` changes it.

The tests are `upcie-test-<name>` programs, run by `upcie test <name>` on any
host and by the uPCIe test-suite in the QEMU guests that CI boots, with a
rig that has an NVMe controller and an `edu` device. On each backend, vfio
cdev with iommufd, vfio
type1 and `uio_pci_generic`, a test maps memory of each kind into the
address space, has the `edu` device copy into it and out of it, and compares
the bytes: the heap, hugepages, a memfd, host memory by address, and a
dma-buf. Under the IOMMU, the IOVA window policy confines IOVAs below the
28-bit mask. An interrupt test sets an eventfd for the device's interrupt
through `vfio_device_set_irqs()` and waits on it. In the guest of the
`verify-rocm` job, which has an emulated GPU, a test imports a dma-buf of
VRAM and has the `edu` device copy into it, which tests peer-to-peer DMA
without an NVMe controller. On a host without an `edu` device, `upcie test`
runs the tests that need no DMA engine, among them the register tests on the
host's NVMe controllers, and reports the others as skipped.

uPCIe's tests run on the rigs of systems-devenv. uPCIe's CI runs in systems-devenv's host container once the
branch `refenv` is merged. `compute-node-emulated` has an NVMe controller and an emulated
GPU (rocjitsu) behind one PCIe switch. `rdma-node-emulated` and
`rdma-pair-emulated` have an emulated RDMA NIC (rocm-ernic), and
`cluster-node-emulated` has a GPU, an RDMA NIC and an NVMe controller behind
one switch, which is the arrangement urdma's README aims at. On these rigs
the bring-up tests run on every device class, the NIC included, and the
peer-to-peer tests move data between the `edu` device, the GPU's VRAM and,
later, the NIC.

A rig is a cijoe config with a `[rig]` table (systems-devenv's
`cijoe/scripts/rig.py`), so a project brings its own rigs, as uPCIe does
today with `cijoe/rigs/upcie-nvme.toml`. A config layered on a rig changes a
field of a device by naming it and adds devices after the rig's own. No
systems-devenv rig has an `edu` device, so uPCIe adds one in a layer of its
own, `cijoe/rigs/upcie-edu.toml` (proposed), passed after
`cluster-node-emulated`: it raises the switch's `downstream_ports` from 3 to
4 and puts `[rig.devices.edu0]`, of provider `qemu` with `device = "edu"`, on
the free port `p2p_dn3`. systems-devenv is not changed.

The server base is tested by the minimal server of step 9, whose domain
echoes its payload, on memory from `dmamem_memfd`.

## 7. A tutorial: writing a user-space driver with uPCIe

With the layers of section 2, the server base and the `edu` device, uPCIe
can teach how to write a user-space device driver, on a device every reader
can create with QEMU. The tutorial is a page in `docs/src` and two programs
in `example/`. CI builds the programs and runs
them in the guest with the `edu` device, so a change to uPCIe that breaks
the tutorial fails CI.

The first program is a driver in one process. It follows these steps:

1. Move the device to `vfio-pci` with `upcie driver vfio-pci <bdf>`. The
   `edu` device has vendor id 0x1234 and device id 0x11e8.
2. Open the device through its vfio cdev, build an iommufd address space,
   and attach the device to it.
3. Map BAR0 and read the identification register at 0x00, which reads
   0x010000ed.
4. Write a value to the liveness register at 0x04 and read back its
   inverse.
5. Write a number to the factorial register at 0x08, poll the status
   register at 0x20 until bit 0 clears, and read the result from 0x08.
6. Allocate DMA memory, map it into the address space, and have the device
   copy into it and out of it through the registers 0x80 (source), 0x88
   (destination), 0x90 (count) and 0x98 (command).
7. Set an eventfd for the device's MSI with `vfio_device_set_irqs()`, start
   a copy with the interrupt bit set in the command, wait on the eventfd,
   and acknowledge the interrupt at 0x64.
8. Run the same driver under `uio_pci_generic`, where the device takes
   physical addresses, to show what the IOMMU adds.

The second program turns the driver into a device server on the base of
section 4. Its domain, `edu 1` (proposed), takes two messages in
`UPCIE_IPC_OP_DOMAIN`: compute a factorial, and copy a buffer the client
registered. A client registers memory as a memfd and never holds the device
or the address space, so the program shows the fully mediated arrangement.
`upcie servers` lists the server and its
clients while the example runs.

## 8. Order of work

Each uPCIe step is merged and released before the step in xNVMe or urdma
that uses it, and each xNVMe step bumps `subprojects/upcie.wrap`. HOMI
serves `nvme_cplane.h` until step 11, so HOMI clients and servers of
different xNVMe releases work together until then.

1. uPCIe: merge `pci-dmamem` and `refenv`, and release.
2. uPCIe: `upcie` with its front-end, and the built-in `perf`. Test: the
   front-end test of the built-in names; and, in the QEMU guests that CI boots
   with the IOMMU on, `upcie perf` times the primitives with the guest's
   NVMe controller on `vfio-pci` and prints YAML in which every timing is
   above zero.
3. uPCIe: the binding helpers of section 2, and the built-ins `env`, `list`,
   `driver`, `iommu`, `hugepages` and `test`. Test: in the QEMU guests that
   CI boots, with the IOMMU on and off, `upcie driver` moves the guest's
   NVMe controller between drivers, `upcie list` lists a holder while a
   process holds the controller, and `upcie env` reports the hugepages that
   `upcie hugepages` reserved.
4. uPCIe: the rig layer `cijoe/rigs/upcie-edu.toml`, the tests of section
   6 as `upcie-test-<name>` programs, run by the uPCIe test-suite in CI on
   that rig and on every backend, and the first program of the tutorial of
   section 7, with its page.
5. uPCIe: `upcie_ipc.h` and the helpers of `upcie_server.h`, beside
   `nvme_cplane.h`, which is unchanged. Test: `tests/test_upcie_ipc.c`, a
   client against a server forked onto a socketpair.
6. xNVMe: HOMI serves `upcie_ipc.h` on a second socket, with its queue and
   admin operations in `UPCIE_IPC_OP_DOMAIN`, keeps each client's
   credentials, and admits observers. The client moves to `upcie_ipc.h` and
   reports the mappings it makes with `UPCIE_IPC_OP_MAP_REPORT`. Test: in
   xNVMe's `test_homi.py`, a client holding a queue is listed with its pid,
   its mappings are gone after it is killed, and a client of the previous
   release still runs over `nvme_cplane.h`.
7. uPCIe: association and the address space as library objects. xNVMe
   replaces `xnvme_be_upcie_resolve_vfio_cdev()` and the device halves of its
   runtime set-up.
8. uPCIe: DMA memory with owners, tested on the `edu` device.
9. uPCIe: the server base, with a minimal server under `tests/` whose domain
   echoes its payload, on memory from `dmamem_memfd`, so the base is tested
   in uPCIe's CI without a device. The base and its test exist.
   `upcie servers` is added, and tested
   against that server. The second program of the tutorial is added.
10. xNVMe: HOMI rebuilt on the base, and its client registers memory through
    `upcie_ipc_mem.h`. The registry is written, and the socket moves to
    `/run/upcie/`.
11. xNVMe: HOMI stops serving `nvme_cplane.h`, and xNVMe removes it and its
    tests.
12. urdma: the ionic driver on `vfio-pci`, in one process, on the
    association, address-space and DMA-memory parts of steps 7 and 8. A NIC
    server follows, on the base, in the storage arrangement.
13. uPCIe's NVMe driver and the NVMe tests move to xNVMe. Done: xNVMe
    carries the driver, private to its upcie backend, and uPCIe's tests
    make a controller do DMA with `tests/nvme_min.h`.
14. uPCIe: the rings, the region table and the credits of the mediated
    arrangement of section 1, with a domain under `tests/` that checks and
    translates entries of its own. Test: a client's request that names a
    region of another generation, a range outside its region, or an opcode
    off its list completes with an error and reaches no queue, and an unmap of
    a region with I/O in flight returns `EBUSY`. The channels, the region
    table and `tests/test_upcie_channel.c` exist; a notice that a device was
    revoked does not.

No step above depends on a GPU server adopting the protocol.

## 9. Open questions

1. When does the protocol need a model checker? Today it cannot deadlock by
   construction: one command per connection waits for a reply, the server
   never waits for a client, and a client handles notices while it waits.
   ThreadSanitizer, in CI's concurrency job, covers the server base's threads.
   A model, as in SPIN's Promela, earns its upkeep once the protocol has several
   commands outstanding on a connection, commands from the server that want a
   reply, or servers that are clients of other servers.

## 10. What was not verified

Of the plan, only the protocol of section 3 and the synchronous server base
of section 4 were built and run, by `tests/test_upcie_ipc.c` and
`tests/test_upcie_server.c`, with no device. No real server uses them.

The HOMI functions cited were read on xNVMe `main`. The division of HOMI's
code into layer and domain was done by reading, not by moving code, and the
size of the part that moves to the layer was not measured.

The networking requirements come from the kernel's ionic RDMA driver, read
only at the functions cited. No other NIC was looked at, and rocm-ernic,
which urdma tests against, was not read.

That a dma-buf exported by `vfio-pci` cannot be mmapped was read in the two
kernel files cited, not run. Two kernel behaviours the plan depends on were
not checked: whether a dma-buf has the same `st_ino` in the exporting and the
importing process, and which interrupts `uio_pci_generic` offers.

The `edu` device was read in QEMU's `hw/misc/edu.c` at 195801d700, and
`qemu-system-x86_64 -device help` lists it. No guest was booted with it.
Whether its 28-bit DMA mask is workable under `uio_pci_generic`, where the
device takes physical addresses, and whether it can reach the emulated GPU's
VRAM, were not tried. Whether a layered config can raise a switch's
`downstream_ports`, as it can change a device's field, was not tried.

How much an IOAS mapping costs without a device attached, compared with one
attached, was not measured. The source of `xnvme perf-buf` and
`xnvme perf-xfer` was not read for this plan.

The mediated arrangement was measured on two processors and one kind of
controller, the Samsung 9100 PRO, with reads only and one server thread. The
clients' cost of placing requests and reaping completions in mediated mode
was not measured, and neither were reads of written LBAs. Before the format,
four controllers gave from 3.2M to 5.95M 4 KiB IOPS directly from one run to
the next, and the cause was not found; after it, six runs gave 3.0M to
3.3M. The matrix ran twice on one day, three times per entry each time, the
second time from a fresh clone, and between the two sets the median of an
entry moved by up to 9%.

What the Python `devbind`, `hugepages` and `iommu` do was taken from their
`--help` output and from uPCIe's documentation, not from their source.
