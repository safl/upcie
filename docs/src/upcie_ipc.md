# upcie_ipc: the device-server protocol

Status: version 1.0, a draft. The protocol is in no uPCIe release, and its
operations and layouts may change before one.

## Abstract

This document specifies `upcie_ipc`, the protocol between a device server and
its clients. A device server is a process that holds PCIe devices, bound to
`vfio-pci` or `uio_pci_generic`, and the IOMMU's address space they are in,
and lets client processes on the same host use them. The protocol covers what
every such server does around its device: version negotiation, admission,
device and region information, DMA memory, the ownership of mappings, status,
and the release of what a client held. Everything specific to a class of
device travels in one operation whose payload the protocol does not define.

## 1. Introduction

Three classes of server use the protocol. An NVMe server gives a client the
BAR and the address space, and the client submits its own I/O. A GPU server
gives a client nothing of the device, and every operation passes through the
server. A NIC server gives a client part of the device. The protocol serves
all three because it does not model the device: the server's domain does.

The protocol takes the layout of vfio-user's messages where the two do the
same work, so that a vfio-user server can forward a guest's memory to a device
server unchanged in layout. It is not vfio-user. In vfio-user the server
emulates a device for one client, which holds the memory and the IOMMU. Here
the server holds physical devices and the IOMMU, and serves several clients.

The structures, enumerations and constants in this document are included
from `include/upcie/upcie_ipc_msg.h` in the uPCIe repository, which asserts
the size of every structure and the offset of every field.
`include/upcie/upcie_ipc.h` implements the client, and
`include/upcie/upcie_server.h` the server.

## 2. Conventions and terminology

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD",
"SHOULD NOT", "RECOMMENDED", "NOT RECOMMENDED", "MAY", and "OPTIONAL" in this
document are to be interpreted as described in BCP 14 (RFC 2119, RFC 8174)
when, and only when, they appear in all capitals, as shown here.

Server
: The process that holds the devices and the address space, and listens on a
  unix socket.

Client
: A process connected to the server, admitted with full access.

Observer
: A process connected to the server, admitted to read status only.

Domain
: The part of a server that is specific to its class of device, such as NVMe
  queues or GPU contexts. A server serves one domain.

Command, reply, notice
: A command asks for a reply. A reply answers the command with the same
  `msg_id`. A notice is a command from the server that wants no reply.

Address space
: An iommufd IOAS, a vfio type1 container, or, without an IOMMU, physical
  memory, into which the server's devices are attached.

Heap
: DMA memory the server allocated in the address space and shares with its
  clients, as one descriptor.

All integers are in the host's byte order, since both ends run on one host.
Offsets and sizes are in bytes.

A field named `_rsvd` MUST be zero when sent and MUST be ignored when
received.

A field that holds a value of an enumeration, such as `kind`,
`aspace_kind`, `iova_policy` or `backend`, MUST hold a value the agreed minor
version defines. A server MUST fail a command that holds another value with
`EINVAL`. A client MUST treat a reply that holds another value in a field it
acts on, such as `aspace_kind` and `iova_policy` in the reply to
`UPCIE_IPC_OP_ATTACH`, as malformed, and MUST NOT use what the reply passes.
The status of section 9 is for display, and a reader of it MUST NOT reject
it for such a value.

A `char` array, such as `bdf`, `domain_name` or `name`, holds a string of at
most its length minus one bytes, with every byte after the string NUL. A
receiver MUST treat a message with such an array that holds no NUL as
malformed, except in the status of section 9, where the reader takes the
whole array.

The heap, a device's BARs and memory mapped with `UPCIE_IPC_OP_DMA_MAP` are
shared: devices, the server and other clients write them while a process
reads them. An implementation MUST access shared memory by volatile or atomic
accesses, or by copying it out, and MUST NOT assume that two reads of it give
the same value. In Rust this rules out a reference, `&` or `&mut`, into
shared memory. A server that checks what a client wrote in shared memory
MUST copy it out first and check the copy.

## 3. Transport

Messages travel on a unix socket of type `SOCK_SEQPACKET`, one message per
packet. A message and the descriptors it carries, passed as `SCM_RIGHTS`,
arrive together or not at all.

A receiver MUST receive with `MSG_CMSG_CLOEXEC`, so that no descriptor
reaches a child process before the receiver has taken it. A receiver MUST
treat a message whose data or descriptors were cut (`MSG_TRUNC`,
`MSG_CTRUNC`), or which carries other than `nfds` descriptors, as malformed:
it closes every descriptor that arrived with the message, and ends the
connection.

A server MUST admit a connection by the peer's credentials (`SO_PEERCRED`)
before it reads from it. A server SHOULD admit, by default, only peers of its
own user id.

Before `UPCIE_IPC_OP_VERSION` has been answered, a message MUST NOT be longer
than `UPCIE_IPC_MSG_NBYTES_BASE` nor carry more than `UPCIE_IPC_FDS_BASE`
descriptors. After it, neither end sends more than the limits agreed.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The longest message before VERSION */"
:end-at: "#define UPCIE_IPC_DOMAIN_NAME_NBYTES "
```

## 4. The message header

Every message starts with this header.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_hdr {"
:end-at: "};"
```

The type of the message is in bits 0 to 3 of `flags`, and the flags above
them.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** Bits 0 to 3 of flags: the message's type */"
:end-at: "#define UPCIE_IPC_HDR_FLAG_ERROR "
```

`nbytes` MUST be the length of the whole message, this header included, and
`nfds` the number of descriptors it carries. `_rsvd` MUST be zero.

A client MUST choose `msg_id` for each command, and the server MUST return it
in the reply. A reply MUST have `UPCIE_IPC_HDR_TYPE_REPLY`.

A failed command is answered with `UPCIE_IPC_HDR_FLAG_ERROR` and a positive
errno in `error`. A failed command's reply MUST NOT carry a payload, unless its
operation says that it does; `UPCIE_IPC_OP_VERSION` is the only one that does.

A server MUST answer a connection's commands in the order it received them. It
MAY take as long as it needs to answer one, and MUST NOT read the
connection's next command until it has.

`dev_index` names one of the server's devices, from zero. An operation about a
device MUST be answered with `ENODEV` when no device has that index.

## 5. The connection

A connection is in one of these states.

```{mermaid}
stateDiagram-v2
    [*] --> Admitted: admitted
    Admitted --> Client: VERSION
    Admitted --> Observer: VERSION, as observer
    Admitted --> Closed: other, EPROTO
    Client --> Client: any operation
    Observer --> Observer: observable operation
    Client --> Closed: not a command, EPROTO
    Observer --> Closed: not a command, EPROTO
    Closed --> [*]
```

Either end may close the connection in any state.

| State | Entered when | The connection may send |
|---|---|---|
| Admitted | the server accepts and admits it | `UPCIE_IPC_OP_VERSION` only |
| Client | the server answers `VERSION` without `UPCIE_IPC_VERSION_FLAG_OBSERVER` | every operation |
| Observer | the server answers `VERSION` with `UPCIE_IPC_VERSION_FLAG_OBSERVER` | the observable operations of section 6 |
| Closed | either end closes it, or the server ends it | nothing |

A server MUST answer any other command in the Admitted state with `EPROTO`
and close the connection, and so a `VERSION` in any other state. It MUST answer a message that is not a command with
`EPROTO` and close the connection. It MUST answer an operation an observer
may not send with `EPERM`.

A client is attached to a device after `UPCIE_IPC_OP_ATTACH` for it
succeeds. A server MUST answer `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO` and
`UPCIE_IPC_OP_DEVICE_RESET` with `EPERM` for a device the client is not
attached to.

When the connection closes, the server releases what the client held, in
section 10.

## 6. Operations

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_op {"
:end-at: "};"
```

An observer MAY send `UPCIE_IPC_OP_VERSION`, `UPCIE_IPC_OP_DEVICE_GET_INFO`
and `UPCIE_IPC_OP_STATUS`, the operations for which
`upcie_ipc_op_observable()` returns 1, and no other.

A command MUST be at least as long as its operation's structure below, which
`upcie_ipc_op_cmd_nbytes()` gives.

```{doxygenfunction} upcie_ipc_op_observable
```

```{doxygenfunction} upcie_ipc_op_cmd_nbytes
```

### Statuses

A failed command is answered with an errno in `error`, as section 4 says. As
NVMe sets its generic command statuses apart from those of each command, the
statuses in this table apply to every operation, and each operation lists
only its own. The "Closes" column says whether the server closes the
connection after the reply; after any other status it does not, unless the
operation says so.

| errno | Closes | When |
|---|---|---|
| `EPROTO` | yes | the message is not a command, the command comes before `VERSION`, or a `VERSION` comes after it |
| `EINVAL` | no | the command is shorter than its operation's structure |
| `ENODEV` | no | an operation about a device names no device with `dev_index` |
| `EPERM` | no | an observer sends an operation it may not send, or a client sends an operation that needs it attached to a device it is not attached to |
| `ENOSYS` | no | the server does not know the operation |
| `EMSGSIZE` | no | the reply would be longer, or carry more descriptors, than agreed |

### UPCIE_IPC_OP_VERSION

A client MUST send this operation first, with its major and minor version and
its limits. The layout of the message is the same in every version. Neither
the command nor the reply carries a descriptor.

The server MUST answer with the same major version, a minor version no higher
than the proposed one, its own limits, its IOMMU's page sizes, and the name
and version of its domain in `domain_name`, terminated. Both ends then use the
smaller of each limit. A failed `VERSION` is the only reply with an error that
carries a payload, and the server MUST close the connection after sending it.
A client MUST check `domain_name` before it sends `UPCIE_IPC_OP_DOMAIN`.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_version {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The server admitted the client as an observer */"
:end-at: "#define UPCIE_IPC_VERSION_FLAG_OBSERVER "
```

Its own statuses:

* `EINVAL`: the command is shorter than `struct upcie_ipc_version`, or
  proposes limits below `UPCIE_IPC_MSG_NBYTES_BASE` or `UPCIE_IPC_FDS_BASE`;
  the server closes the connection.
* `EPROTONOSUPPORT`: the server does not speak the proposed major version; the
  reply carries the version it speaks, and the server closes the connection.

### UPCIE_IPC_OP_DEVICE_GET_INFO

The payload has the layout of `struct vfio_device_info` of `<linux/vfio.h>`,
and capabilities follow it, at `info.cap_offset` from the start of `info`,
sized by `argsz` as for `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`. The operation
is about the device that `dev_index` names, and the server answers it whether
the client is attached to the device or not. Neither the command nor the
reply carries a descriptor. It has no statuses of its own.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_device_info {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_vfio_device_info {"
:end-at: "};"
```

Each capability starts with `struct upcie_ipc_info_cap_hdr`, the layout of
`struct vfio_info_cap_header`, 8-byte aligned, and at a larger offset than the
one before it. Capability IDs from `UPCIE_IPC_INFO_CAP_ID_BASE` are the
protocol's, and a server MUST NOT pass a kernel capability with such an ID. A
client MUST skip a capability it does not know.

A server MUST give `UPCIE_IPC_DEVICE_INFO_CAP_PROPS`, the properties of a
device whatever its domain. A server MAY give
`UPCIE_IPC_DEVICE_INFO_CAP_DOMAIN`, whose `version` is the domain's major
version and whose payload after the header the domain defines.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_info_cap_hdr {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_device_props {"
:end-at: "};"
```

### UPCIE_IPC_OP_DEVICE_GET_REGION_INFO

The payload has the layout of `struct vfio_region_info`, and capabilities may
follow it, at `info.cap_offset` from the start of `info`. The client sets
`info.argsz` to the room it has. When the information does not fit, the
server MUST answer with the `argsz` it needs and no capabilities, and the
client MAY ask again. Both ends MUST size the payload by `argsz`, not by the
size of the structure. The client MUST be attached to the device that
`dev_index` names.

When `info.flags` has `VFIO_REGION_INFO_FLAG_MMAP`, the reply carries one
descriptor, and the region is at `info.offset` in it. A
`VFIO_REGION_INFO_CAP_SPARSE_MMAP` capability names the parts of the region a
client may map, all in that one descriptor. Under vfio-pci the descriptor is
the vfio device's own, which also reaches the other regions, the interrupts
and reset; a server MUST NOT pass it to a client it does not trust with the
whole device.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_region_info {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_vfio_region_info {"
:end-at: "};"
```

Its own statuses:

* `EINVAL`: `info.argsz` is smaller than `struct upcie_ipc_vfio_region_info`.
* `ENOSYS`: the server gives no region information.

### UPCIE_IPC_OP_DEVICE_RESET

The command and the reply are the header alone. The client MUST be attached
to the device that `dev_index` names. A server MUST NOT reset a device that
another client is attached to.

Its own statuses:

* `EBUSY`: another client is attached to the device.
* `ENOSYS`: the server cannot reset the device.

### UPCIE_IPC_OP_DMA_MAP

The command carries one descriptor: a memfd, or a dma-buf with
`UPCIE_IPC_DMA_MAP_FLAG_DMABUF`. Under `UPCIE_IPC_IOVA_POLICY_VA` the client
gives the IOVA in `address`; under the other policies the server chooses it
and returns it there. The mapping belongs to the client. The reply carries no
descriptor.

A server MUST refuse a range that overlaps a mapping, and one the address
space does not allow. A client that chooses IOVAs learns the allowed ranges
only from that refusal. The reply names the mapping's description in the
heap, which without an IOMMU is a table of physical addresses, one per
granule, or `UPCIE_IPC_DMA_MAP_NO_DESC` when the IOVA is all a client needs.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_dma_map {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The device may read it */"
:end-at: "#define UPCIE_IPC_DMA_MAP_NO_DESC "
```

Its own statuses:

* `EOPNOTSUPP`: the address space cannot map passed memory, as without an
  IOMMU.
* `EINVAL`: its `argsz` is smaller than its payload, it carries other than
  one descriptor, its size is zero, or its range wraps around.
* `EEXIST`: the range overlaps a mapping.
* `ERANGE`: the address space does not allow the IOVA.
* `ENOSPC`: the server holds as many mappings as it can.

### UPCIE_IPC_OP_DMA_UNMAP

`address` and `size` MUST be those of one mapping the client made with
`UPCIE_IPC_OP_DMA_MAP`. A server MUST NOT remove part of a mapping, nor a
mapping the client reported. Neither the command nor the reply carries a
descriptor.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_dma_unmap {"
:end-at: "};"
```

Its own statuses:

* `EINVAL`: its `argsz` is smaller than its payload.
* `ENOENT`: `address` and `size` are not those of one mapping the client made
  with `UPCIE_IPC_OP_DMA_MAP`.

### UPCIE_IPC_OP_ATTACH

The server records the client as a user of the device that `dev_index` names
and answers with the address space and the heap. The command carries no
descriptor. The reply carries up to two descriptors, in this order: the heap,
when `heap_nbytes` is not zero, and the iommufd or type1 container of the
address space, when `aspace_fd` is 1. A server SHOULD pass the address
space's descriptor only to a client it trusts to map memory into it.

The heap's description is at `heap_desc_offset` in the heap; its layout is
that of `struct hostmem_shared_desc` in uPCIe, which this version does not yet
specify. BARs are not part of the reply; a client asks for those with
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`. It has no statuses of its own.

Under `UPCIE_IPC_IOVA_POLICY_VA` the heap's IOVA is the server's address of
it, and a description by base address names that address. A client that maps
memory at an IOVA equal to its own address SHOULD map the heap at the
server's address, so that the client's memory and the heap do not collide in
the address space.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_attach {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_aspace_kind {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_iova_policy {"
:end-at: "};"
```

### UPCIE_IPC_OP_HEAP_ALLOC

An allocation belongs to the client that made it. Neither the command nor the
reply carries a descriptor.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_heap_alloc {"
:end-at: "};"
```

Its own statuses:

* `EOPNOTSUPP`: the server has no heap.
* `EINVAL`: it asks for zero bytes, or for an alignment that is not a power of
  two.
* `ENOMEM`: the allocation is larger than the heap, or does not fit in it.
* `ENOSPC`: the server holds as many mappings as it can.

### UPCIE_IPC_OP_HEAP_FREE

The command has the layout of `struct upcie_ipc_heap_alloc`. The client names
the allocation by its `offset`, and MUST NOT use the memory after the reply.
Neither the command nor the reply carries a descriptor.

Its own statuses:

* `EOPNOTSUPP`: the server has no heap.
* `ENOENT`: `offset` is not that of one of the client's allocations.

### UPCIE_IPC_OP_MAP_REPORT

A server does not see a mapping a client makes through a passed address
space, so the client reports it. A client that maps memory through a passed
address space SHOULD report the mapping, and its removal. The server lists a
reported mapping as the client's, maps and unmaps nothing for it, and forgets
it on the removal or when the client goes. Neither the command nor the reply
carries a descriptor.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_map_report {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_map_kind {"
:end-at: "};"
```

Its own statuses:

* `EOPNOTSUPP`: the server passes no address space, so a client maps nothing
  itself.
* `EINVAL`: it reports zero bytes, a range that wraps around, or a kind other
  than `UPCIE_IPC_MAP_KIND_HOST` and `UPCIE_IPC_MAP_KIND_DMABUF`.
* `ENOENT`: a removal names a mapping the client did not report.
* `ENOSPC`: the server holds as many mappings as it can.

### UPCIE_IPC_OP_STATUS

The command is the header alone. The reply's payload is a
`struct upcie_ipc_status`, the entries it counts, and the domain's blob, as
section 9 describes. Neither the command nor the reply carries a descriptor.
It has no statuses of its own.

### UPCIE_IPC_OP_DOMAIN

The payload, of any length up to the agreed limit, and the descriptors belong
to the server's domain, which defines its own operations, version and
structures. The protocol does not read the payload. A domain's errnos are its
own.

Its own statuses:

* `ENOSYS`: the server has no domain.

## 7. Notices

A server MAY send a client a notice, a command with
`UPCIE_IPC_HDR_FLAG_NO_REPLY`, at any time. A client MUST handle a notice
that arrives while it waits for a reply, and wait on. A server MUST NOT send
a command that wants a reply, and MUST NOT wait for a client on the
connection. This version defines no notices; a domain MAY define its own.
A client MUST ignore a notice it does not know.

A client's commands MUST want a reply, except that a client MAY post a
`UPCIE_IPC_OP_DOMAIN` command with `UPCIE_IPC_HDR_FLAG_NO_REPLY` where the
domain defines it. A server MUST handle a posted command in order with the
connection's other commands and MUST NOT reply to it. When a posted command
fails, the domain MAY report the failure in a notice; otherwise the server
MUST end the connection. A server MUST end the connection of a client that
posts a command of another operation, or posts before `UPCIE_IPC_OP_VERSION`.

A server MUST deliver its replies and notices to a client in the order it
sends them, and MUST NOT drop a reply. What the client's socket cannot take
yet waits at the server. A server MAY drop a notice that its domain defines
as one it may drop, MAY stop reading a client while messages wait for it, and
MAY end the connection of a client that leaves more waiting than the server
holds. A client MUST NOT wait to send a command without reading what arrives
meanwhile.

These rules leave no state in which the client and the server wait for each
other.

## 8. Domains

The reply to `UPCIE_IPC_OP_VERSION` names the server's domain and its
version, as in `xnvme-homi 1`. uPCIe assigns no domain names. What two
domains both need moves into the protocol in a minor version.

## 9. Status

The reply to `UPCIE_IPC_OP_STATUS` starts with `struct upcie_ipc_status`,
below. The entries follow at `hdr_nbytes`: `ndevs` devices, `naspaces`
address spaces, `nmaps` mappings and `nclients` clients, in that order, each
of the length the structure gives. A later version appends fields to an entry
and to the structure, so a reader MUST step by the lengths given and not by
the sizes it was built with. Each length MUST be at least the size its
structure had in version 1.0, which `UPCIE_IPC_STATUS_*_NBYTES_MIN` gives, and
a reader MUST reject a status with a shorter one. A reader of an entry
shorter than its structure MUST take the fields the entry does not give as
zero, and a version that appends a field MUST give zero the meaning "not
given". The domain's blob follows the entries, at
`nbytes`. When the mappings do not fit in one message, the server lists part
of them and sets `UPCIE_IPC_STATUS_FLAG_MAPS_CUT`.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The server holds more mappings than listed */"
:end-at: "#define UPCIE_IPC_STATUS_FLAG_MAPS_CUT "
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_backend {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** BARs of a type 0 function */"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status_dev {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status_aspace {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status_map {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status_client {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The client is an observer */"
:end-at: "#define UPCIE_IPC_CLIENT_FLAG_OBSERVER "
```

## 10. Release of a client

When a client's connection closes, for any reason, the server MUST release
what the client held, in this order: first the domain stops the device using
the client's memory, then the server unmaps the client's
`UPCIE_IPC_OP_DMA_MAP` mappings, frees its heap allocations and forgets the
mappings it reported. The order holds because a queue has to be deleted before
the memory under it is unmapped.

## 11. Versions and operation numbers

A minor version adds to the protocol and changes nothing a lower one defined,
so an end that speaks minor N speaks every minor below it. A change to a
layout or to the meaning of a field takes a new major version. An operation
number, once released, MUST NOT be given to another operation.

## 12. Security considerations

A client given the vfio device's descriptor, in `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`, reaches all of
the device, its interrupts and its reset. A client given the address space's
descriptor, in `UPCIE_IPC_OP_ATTACH`, maps any memory of its own into the address space,
where every device attached to it reaches that memory. A server passes these
descriptors only to clients it trusts with that; admission by user id, in
section 3, is the protocol's only means to decide it.

Without an IOMMU, a device reaches all of physical memory, and the heap's
description holds physical addresses. A server under `uio_pci_generic` gives
its clients, and its devices, no isolation.

A client that dies leaves its mappings to the server's release, in section
10. A server whose domain does not stop the device first leaves the device
able to reach memory that the server then frees.

## 13. References

* RFC 2119 and RFC 8174, Key words for use in RFCs to Indicate Requirement
  Levels (BCP 14).
* `<linux/vfio.h>`, the Linux UAPI header of VFIO.
* The Linux iommufd documentation, `Documentation/userspace-api/iommufd.rst`.
* vfio-user, the protocol by which QEMU talks to a device emulated in another
  process, `docs/interop/vfio-user.rst` in QEMU.
