# uPCIe device server protocol

Status: version 0.1, a draft. The protocol is in no uPCIe release. While the
major version is 0, each minor version may change operations and layouts, as
section 12 says.

## Abstract

This document specifies the uPCIe device server protocol, the protocol
between a device server and its clients. Its C definitions carry the prefix
`upcie_ipc`. A device server is a process that holds PCIe devices, bound to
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
`include/upcie/upcie_ipc_conform.h` checks a server against the requirements
of sections 3 to 7 that a client can observe without a device or a domain:
how the server settles the version, the states of a connection, malformed
and posted messages, and the statuses of commands that are short, of an
unknown operation, or about a device that is not there or not attached. It
does not check an operation on a device the client is attached to, the
notices of section 7, or a domain's commands. `upcie conform <socket>` runs
those checks against the server listening at the socket.

## 2. Conventions and terminology

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD",
"SHOULD NOT", "RECOMMENDED", "NOT RECOMMENDED", "MAY", and "OPTIONAL" in this
document are to be interpreted as described in BCP 14 (RFC 2119, RFC 8174)
when, and only when, they appear in all capitals, as shown here.

Server
: The process that holds the devices and their address spaces, and listens on a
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
: The addresses a device reaches memory at: an iommufd IOAS, a vfio type1
  container, physical memory without an IOMMU, or a device's own addresses,
  as a GPU's virtual addresses of a context. A server holds one or more. Each
  client's attachment to a device is in one: the device's, or one the server
  gives that attachment alone, as a GPU context per client.

Heap
: DMA memory the server allocated and shares with its clients, as one
  descriptor, in the address spaces that hold it.

Channel
: A pair of rings in memory the server shares with one client, which carry
  the requests of the server's domain and their completions, as section 11
  describes.

Region
: Memory of a client's that the server names by a handle, as section 11
  describes.

All integers are in the host's byte order, since both ends run on one host.
Offsets and sizes are in bytes.

A field named `_rsvd` MUST be zero when sent and MUST be ignored when
received.

A structure marks each field that only one direction uses with "Command:"
or "Reply:". A receiver MUST ignore the fields of the other direction,
whatever they hold, and the rules below apply to the fields of the message's
own direction only.

A field that holds a value of an enumeration, such as `kind`,
`aspace_kind`, `iova_policy` or `backend`, MUST hold a value the agreed minor
version defines. A server MUST fail a command that holds another value with
`EINVAL`, except in `op`, for which section 6 gives `ENOSYS`. A client MUST treat a reply that holds another value in a field it
acts on, such as `aspace_kind` and `iova_policy` in the reply to
`UPCIE_IPC_OP_ATTACH`, as malformed, and MUST NOT use what the reply passes.
The status of section 9 is for display, and a reader of it MUST NOT reject
it for such a value.

A `char` array, such as `bdf`, `domain_name` or `name`, holds a string of at
most its length minus one bytes, with every byte after the string NUL. A
receiver MUST treat a message with such an array that holds no NUL as
malformed, except in the status of section 9, where the reader takes the
whole array.

The heap, a device's BARs, memory mapped with `UPCIE_IPC_OP_DMA_MAP` and a
channel's memory are shared: devices, the server and other clients write them while a process
reads them. An implementation MUST access shared memory by volatile or atomic
accesses, or by copying it out, and MUST NOT assume that two reads of it give
the same value. In Rust this rules out a reference, `&` or `&mut`, to a
type in shared memory that is not atomic; a reference to an atomic type, as
`AtomicU64::from_ptr()` returns, is how Rust makes an atomic access. A server that checks what a client wrote in shared memory
MUST copy it out first and check the copy.

## 3. Transport

Messages travel on a unix socket of type `SOCK_SEQPACKET`, one message per
packet. A message and the descriptors it carries, passed as `SCM_RIGHTS`,
arrive together or not at all.

A client in the server's own process speaks the protocol as any other, on one
end of a socket pair whose other end the server serves. The server admits it
by its credentials and releases what it holds when it closes, as for a
client in another process. A process that has no thread for the server steps
the server while its client waits for a reply.

A receiver MUST receive with `MSG_CMSG_CLOEXEC`, so that no descriptor
reaches a child process before the receiver has taken it. A receiver MUST
treat as malformed a message whose data or descriptors were cut (`MSG_TRUNC`,
`MSG_CTRUNC`), which is shorter than the header, whose length differs from
`nbytes`, which carries other than `nfds` descriptors, or which is longer or
carries more descriptors than the limits in force, as below. It closes every
descriptor that arrived with the message, and ends the connection. A receive
of zero bytes means that the peer closed the connection. A command whose
operation carries no descriptor, and that comes with descriptors within the
limits, is not malformed: the server closes them and answers the command as
without them.

A server MUST decide whether to admit a connection, by the peer's
credentials (`SO_PEERCRED`), before it reads from it. A server that holds as
many connections as it serves closes a new one without reading from it, which
the client cannot tell from a refusal. A server SHOULD admit,
by default, only peers of its own user id. A server refuses a peer either by
closing the connection without reading from it, or by reading only the peer's
`UPCIE_IPC_OP_VERSION`, answering it with `EACCES` and a reason text, as
section 4 describes, without waiting for the peer's socket to take the reply,
and closing the connection.

A client MUST check the server's credentials before it sends
`UPCIE_IPC_OP_VERSION`, and refuse a server that runs as neither root nor
the client's own user, unless it is told to trust another. The server's
socket can sit in a directory that others can write, and the client maps
memory the server passes it.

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
in the reply, with the command's `op` and `dev_index`. A reply MUST have
`UPCIE_IPC_HDR_TYPE_REPLY`, and `error` zero unless it has
`UPCIE_IPC_HDR_FLAG_ERROR`. A client fails the request with `EPROTO` when the
reply's `msg_id` or `op` differs from its command's, or when the reply's
`error` and `UPCIE_IPC_HDR_FLAG_ERROR` disagree.

A receiver treats as malformed a message of a type other than
`UPCIE_IPC_HDR_TYPE_COMMAND` and `UPCIE_IPC_HDR_TYPE_REPLY`, a command with
`UPCIE_IPC_HDR_FLAG_ERROR`, and a reply with `UPCIE_IPC_HDR_FLAG_NO_REPLY`. A
server answers a malformed message with `EPROTO` and closes the connection,
as section 5 says for a message that is not a command. A client fails the
request it waits for with `EPROTO`.

The successful reply to `UPCIE_IPC_OP_DEVICE_RESET`,
`UPCIE_IPC_OP_DETACH`, `UPCIE_IPC_OP_DMA_UNMAP`, `UPCIE_IPC_OP_HEAP_FREE` and
`UPCIE_IPC_OP_CHANNEL_DESTROY` is the header alone. That to
`UPCIE_IPC_OP_STATUS` and `UPCIE_IPC_OP_DOMAIN` is as long as its content.
That to `UPCIE_IPC_OP_DEVICE_GET_INFO` and
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO` is its structure and the information
after it, up to `argsz`. That to `UPCIE_IPC_OP_CHANNEL_CREATE` is its
structure and MAY carry a payload of the domain's after it. That to every
other operation is exactly its structure. A client fails the request with `EPROTO` when a successful reply
is shorter than that, or longer than the room it made for the reply.

A failed command is answered with `UPCIE_IPC_HDR_FLAG_ERROR` and a positive
errno in `error`. A failed command's reply MUST NOT carry a payload, unless its
operation says that it does; `UPCIE_IPC_OP_VERSION` is the only one that does.
After that payload, a failed reply MAY carry a reason text for a person to
read, terminated, of at most `UPCIE_IPC_ERROR_TEXT_NBYTES` bytes with its
NUL. A client MUST NOT act on the text, takes the errno as the outcome, and
MUST accept a failed reply up to that much longer than the reply it expects.
A client that receives a text without its NUL, or a longer one, cuts it to
`UPCIE_IPC_ERROR_TEXT_NBYTES` with its NUL, and the errno stands.

A server MUST answer a connection's commands in the order it received them. It
MAY take as long as it needs to answer one, and MUST NOT read the
connection's next command until it has. A client therefore cannot cancel a
command with another one; a client that stops waiting for a reply closes the
connection.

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
| Observer | the server answers `VERSION` with `UPCIE_IPC_VERSION_FLAG_OBSERVER`, because it admitted the peer as one or the peer asked for it | the observable operations of section 6 |
| Closed | either end closes it, or the server ends it | nothing |

A server MUST answer any other command in the Admitted state with `EPROTO`
and close the connection, and so a `VERSION` in any other state. It MUST answer a message that is not a command with
`EPROTO` and close the connection. It MUST answer an operation an observer
may not send with `EPERM`.

A client is attached to a device after `UPCIE_IPC_OP_ATTACH` for it
succeeds. The first `UPCIE_IPC_OP_ATTACH` that succeeds gives the client its
arrangement and the IOVA policy. A server MUST answer
`UPCIE_IPC_OP_HEAP_ALLOC` with `EPERM` before then, and
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`, `UPCIE_IPC_OP_DEVICE_REGION_EXPORT`,
`UPCIE_IPC_OP_DEVICE_RESET`, `UPCIE_IPC_OP_DMA_MAP`, `UPCIE_IPC_OP_MAP_REPORT`,
`UPCIE_IPC_OP_CHANNEL_CREATE` and `UPCIE_IPC_OP_DETACH` with `EPERM` for a
device the client is not attached to, except `UPCIE_IPC_OP_DEVICE_RESET` of a
device marked `UPCIE_IPC_DEV_FLAG_FAILED`, as that operation says. The client
stays attached until `UPCIE_IPC_OP_DETACH` for the
device succeeds, or the connection closes.

When the connection closes, the server releases what the client held, in
section 10.

### Devices that come and go

A server MAY add a device, and MAY remove one, at any time, as when a device
is plugged in or unplugged. It adds a device at the lowest free index and
sends every connected client an `UPCIE_IPC_OP_DEVICE_EVENT` notice with
`UPCIE_IPC_DEVICE_EVENT_ADDED`, as section 7 says.

Before it removes a device that is still there, the server stops the device's
DMA. Its domain fails what the device held of each client, and puts the
regions the requests held, as section 11 says. The server then marks the
device `UPCIE_IPC_DEV_FLAG_REMOVED` in the status, and sends every connected
client an `UPCIE_IPC_OP_DEVICE_EVENT` notice with
`UPCIE_IPC_DEVICE_EVENT_REMOVED`. From then on it answers every operation that
names the device with `ENODEV`, except `UPCIE_IPC_OP_DETACH` and
`UPCIE_IPC_OP_CHANNEL_DESTROY`.

A removed device's index is free once no client is attached to it and no
client holds a mapping made with a command that named it. Until then, the
server MUST NOT give the index to another device, so that an index never
names two devices to one client. A client attached to a removed device
destroys its channels on it and detaches, or closes the connection.

### Devices that fail

A server marks a device `UPCIE_IPC_DEV_FLAG_FAILED` when the device reports
an error, as AER reports one, when the server finds the device broken, or
when it stops the device's DMA in a release, as section 10 says. It then
answers the operations section 10 lists for the device with `EIO` until a
reset succeeds, or until it sets the device up again itself and clears the
flag. When it marks a device that was not failed, it sends every connected
client an `UPCIE_IPC_OP_DEVICE_EVENT` notice with
`UPCIE_IPC_DEVICE_EVENT_FAILED`. A client MAY then reset the device, as
`UPCIE_IPC_OP_DEVICE_RESET` says.

## 6. Operations

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_op {"
:end-at: "};"
```

An observer MAY send `UPCIE_IPC_OP_DEVICE_GET_INFO` and
`UPCIE_IPC_OP_STATUS`, and the `UPCIE_IPC_OP_DOMAIN` commands its domain lets
an observer send, as a subscription to the domain's notices, and no other.
A server answers `UPCIE_IPC_OP_STATUS` with `EPERM` to an observer it would
give `UPCIE_IPC_ARRANGEMENT_MEDIATED`, as that operation says.
`upcie_ipc_op_observable()` returns 1 for these two operations and for
`UPCIE_IPC_OP_VERSION`, which a connection sends once, before it becomes an
observer, as section 5 says. An observer posts nothing.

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
| `ENODEV` | no | `DEVICE_GET_INFO`, `DEVICE_GET_REGION_INFO`, `DEVICE_REGION_EXPORT`, `DEVICE_RESET`, `ATTACH`, `DETACH`, `DMA_MAP`, `MAP_REPORT`, `CHANNEL_CREATE`, or a `DOMAIN` command that acts on a device, names no device with `dev_index`; every one but `DETACH`, a device marked `UPCIE_IPC_DEV_FLAG_REMOVED` too |
| `EIO` | no | `DEVICE_GET_REGION_INFO`, `DEVICE_REGION_EXPORT`, `ATTACH`, `DMA_MAP`, `CHANNEL_CREATE`, or a `DOMAIN` command that acts on a device, names a device marked `UPCIE_IPC_DEV_FLAG_FAILED`, as section 10 says |
| `EPERM` | no | an observer sends an operation it may not send, or a client sends an operation that needs it attached, as section 5 says, and is not |
| `ENOSYS` | no | the server does not know the operation |
| `EMSGSIZE` | no | the reply would be longer, or carry more descriptors, than agreed |

A server that knows an operation and does not serve it, as a server that maps
no passed memory and `UPCIE_IPC_OP_DMA_MAP`, answers it with the status the
operation lists for that case, in a failed reply, and keeps the connection.
`ENOSYS` in this table is for an operation the server does not know.

Where several statuses apply, a server SHOULD answer the first of them in
this order: `EPROTO`; `EPERM` for an observer; `ENOSYS`; `EINVAL` for a short
command;
`ENODEV`; `EPERM` for a device the client is not attached to; `EIO`; then the
operation's own. A client MUST NOT depend on which of them it gets.

A posted command that fails closes the connection, whatever its status,
unless its domain reports the failure in a notice, as section 7 says. A server MAY answer an errno that neither this table nor the
operation lists, as a domain's; a client MUST take it as the command's
failure.

### UPCIE_IPC_OP_VERSION

A client MUST send this operation first, with its major and minor version and
its limits. The layout of the message is the same in every version. Neither
the command nor the reply carries a descriptor.

The server MUST answer with the same major version, a minor version no higher
than the proposed one, the proposed minor version itself while the major
version is 0, its own limits, its IOMMU's page sizes in `pgsizes`, and the name
and version of its domain in `domain_name`, terminated. Both ends then use the
smaller of each limit. A client MUST fail with `EPROTO`, and close the
connection, on a reply whose limits are below `UPCIE_IPC_MSG_NBYTES_BASE` or
`UPCIE_IPC_FDS_BASE`. A failed `VERSION` is the only reply with an error that
carries a payload: the whole `struct upcie_ipc_version`, with the server's
major and minor version and limits, and zeros elsewhere. The server MUST
close the connection after sending it.

A client that sets `UPCIE_IPC_VERSION_FLAG_OBSERVER` in `flags` asks to be an
observer, as a status query that must not become a client. The server MUST
then make the connection an observer and say so in the reply, and a client
whose reply does not say so MUST close the connection.
A client MUST check `domain_name` before it sends `UPCIE_IPC_OP_DOMAIN`.

A `pgsizes` of zero lists no page sizes: the server has no IOMMU, or
maps no passed memory. A client MUST accept a zero `pgsizes`,
and learns whether the server maps its memory from the reply to
`UPCIE_IPC_OP_DMA_MAP`.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_version {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** Command: the client asks to be an observer; reply: the connection is one */"
:end-at: "#define UPCIE_IPC_VERSION_FLAG_OBSERVER "
```

Its own statuses:

* `EINVAL`: the command is shorter than `struct upcie_ipc_version`, or
  proposes limits below `UPCIE_IPC_MSG_NBYTES_BASE` or `UPCIE_IPC_FDS_BASE`;
  the server closes the connection.
* `EPROTONOSUPPORT`: the server does not speak the proposed major version, or,
  while the major version is 0, the proposed minor version; the reply carries
  the version it speaks, and the server closes the connection.
* `EACCES`: the server does not admit the peer, as section 3 says; the server
  closes the connection.

### UPCIE_IPC_OP_DEVICE_GET_INFO

The payload has the layout of `struct vfio_device_info` of `<linux/vfio.h>`,
and capabilities follow it, at `info.cap_offset` from the start of `info`,
sized by `argsz` as for `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`. The operation
is about the device that `dev_index` names, and the server answers it whether
the client is attached to the device or not. Neither the command nor the
reply carries a descriptor.

Its own statuses:

* `EINVAL`: `info.argsz` is smaller than `struct vfio_device_info`.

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
to the device that `dev_index` names, unless the device is marked
`UPCIE_IPC_DEV_FLAG_FAILED`, which no client can attach to; a client in
`UPCIE_IPC_ARRANGEMENT_MEDIATED` MUST NOT reset a device either way. A server MUST NOT reset a device that
another client is attached to, unless the device is marked
`UPCIE_IPC_DEV_FLAG_FAILED` and so serves no client. A reset that succeeds
clears the flag.

Its own statuses:

* `EBUSY`: another client is attached to the device, and it is not failed.
* `ENOSYS`: the server cannot reset the device.

### UPCIE_IPC_OP_DMA_MAP

The command carries one descriptor: a memfd, or a dma-buf with
`UPCIE_IPC_DMA_MAP_FLAG_DMABUF`. Under `UPCIE_IPC_IOVA_POLICY_VA` the client
gives the IOVA in `address`, unless it sets `UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA`;
otherwise the server chooses the IOVA, does not read `address`, and returns
the IOVA there. A server ignores `UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA` under the
other policies. A client SHOULD set it for a dma-buf, which has no address in
the client, and which the server may map for more than one device or client.
`dev_index` names the device the client maps the memory for, which MUST be
one the client is attached to. The mapping is in the address space of that
attachment, and belongs to the client. The reply
carries no descriptor.

A server MUST refuse an IOVA the client chose that overlaps a mapping or the
heap in the same address space, and one the address space does not allow. A client that chooses IOVAs learns the
allowed ranges only from that refusal. The reply names the mapping's description in the
heap, which without an IOMMU is a table of physical addresses, one per
granule, or `UPCIE_IPC_DMA_MAP_NO_DESC` when the IOVA is all a client needs.
The reply also gives the mapping's region handle, as section 11 describes.
To a client in `UPCIE_IPC_ARRANGEMENT_MEDIATED` the server MUST answer
`desc_offset` as `UPCIE_IPC_DMA_MAP_NO_DESC`, and `address` as zero unless
the mapping is in an address space of `UPCIE_IPC_ASPACE_KIND_DEVICE`, since
without an IOMMU both would give it physical addresses. In a device's own
address space the server answers the address there, as section 11
describes.

The device MUST NOT reach memory in a way the client cannot. For a descriptor
that is not a dma-buf, a server MUST answer `EACCES` when the flags let the
device read the memory and the descriptor is open for writing only, or let
the device write it and the descriptor is not open for reading and writing,
or is sealed with `F_SEAL_WRITE` or `F_SEAL_FUTURE_WRITE`. A dma-buf's
exporter decides how a device may reach it. A server MUST NOT take a
descriptor for a dma-buf because the client sets
`UPCIE_IPC_DMA_MAP_FLAG_DMABUF`: it checks memory that `F_GET_SEALS` accepts
as above, whatever the flag, answers `EACCES` to other descriptors without
the flag, and maps one with the flag only through an interface of the
kernel's that refuses what is not a dma-buf.

A client's descriptor can be a file of a file system the client serves, as
through FUSE, which can delay any call that reaches it. A server MUST NOT
make such a call, as `fstat()` or `fstatfs()`, on a descriptor before it
knows the descriptor to be memory or a dma-buf, on a thread that serves other
clients. Closing the descriptor reaches the file system too, and closing the
last reference to a socket the client set to linger waits out the linger
time. Neither can be avoided, so a server SHOULD close the descriptors a
client sent on a thread that serves no client, also those of a message it
refuses. Closing a connection's socket releases the descriptors of messages
the server has not received, so the same holds for the socket of every
connection, also one the server refuses when it accepts it. A close of a
FUSE file can wait without bound, and holds back every close queued behind
it. A server therefore closes the descriptors of each user apart from other
users', so that a close that waits holds back only closes of its own user,
bounds the descriptors of each user that wait to be closed, reads no more
from a connection of a user whose descriptors are at that bound, and SHOULD
turn off `SO_LINGER` on a socket a client sent before closing it. A user at
the bound can still open and drop connections, each a socket to close, so a
server MUST NOT queue the close of a descriptor of a user at the bound. It
keeps such descriptors open until the user is below the bound, and accepts
no connection while those it keeps could exceed a limit of its own.

`fcntl()` with `F_GETFL` or `F_GET_SEALS` reaches no file system, and
`F_GET_SEALS` succeeds on shmem and hugetlbfs memory only. This version names
no call that tells a dma-buf from a file without reaching the file system, so
a server learns that a descriptor is a dma-buf only from the kernel interface
that maps it. A server that maps the memory for accesses of its own CPU MAY
require `F_SEAL_SHRINK`, since a client that shrinks a memfd makes those
accesses fault.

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

* `EOPNOTSUPP`: the server maps no passed memory.
* `EPERM`: the client is not attached to the device `dev_index` names.
* `EINVAL`: its `argsz` is smaller than its payload or larger than the
  command after the header, it carries other than one descriptor, its size is
  zero, its flags hold an undefined bit or neither
  `UPCIE_IPC_DMA_MAP_FLAG_READ` nor `UPCIE_IPC_DMA_MAP_FLAG_WRITE`, its
  `page_size` is neither zero nor a power of two, or the IOVA the client chose
  wraps around or lies where the address space allows no mapping, as in a
  reserved range.
* `EEXIST`: the range overlaps a mapping or the heap.
* `EACCES`: the descriptor does not allow the access the flags give the
  device, or the server requires `F_SEAL_SHRINK` and the memory is not sealed
  with it.
* `ENOSPC`: the client holds as many mappings as the server gives one
  client.
* `EDQUOT`: the client's mappings would exceed what the server lets it pin.

### UPCIE_IPC_OP_DMA_UNMAP

`region` MUST be the handle of a mapping the client made with
`UPCIE_IPC_OP_DMA_MAP`. A server MUST NOT remove a region it gave for a heap
allocation or for memory of its own, nor a mapping the client reported.
Neither the command nor the reply carries a descriptor.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_dma_unmap {"
:end-at: "};"
```

Its own statuses:

* `EINVAL`: its `argsz` is smaller than its payload.
* `ENOENT`: `region` names no current mapping the client made with
  `UPCIE_IPC_OP_DMA_MAP`, as one that `UPCIE_IPC_OP_DETACH` ended with its
  address space.
* `EBUSY`: a request of one of the client's channels, or the server's domain,
  holds the mapping's region, as section 11 describes.

A server that fails to remove the mapping from the address space answers with
that errno, and the mapping and its region stay as they were.

### UPCIE_IPC_OP_ATTACH

The server records the client as a user of the device that `dev_index` names
and answers with the address space of the client's attachment to it, and the
heap when that address space holds it. The command carries no descriptor.
The reply carries up to two descriptors, in this order: the heap, when
`heap_nbytes` is not zero, and the iommufd or type1 container of address
space 0, when `aspace_fd` is 1. A server passes no descriptor of another
address space, so `aspace_fd` is 1 only for an attachment in address space
0. A server SHOULD pass the address space's descriptor only to a client it
trusts to map memory into it. In the
command, `arrangement` is the arrangement the client asks for, or zero for the
server's choice; in the reply, the one it has, as section 11 describes. In the
reply, `aspace` is the index of the attachment's address space, as in
`UPCIE_IPC_OP_STATUS`; two attachments of a client share an address space
only when their `aspace` is the same.

A server has at most one heap. An address space holds it when the server has
mapped the heap into it at the addresses the heap's description gives, and a
server MUST NOT pass the heap for a device whose address space does not hold
it. The reply to `UPCIE_IPC_OP_ATTACH` of each device whose address space
holds the heap passes the same heap, and a client that attaches to several
such devices maps it once.

Every client and the server map the heap's memfd, and a client that shrank it
would make the next access to it by any of them fault. A server MUST seal the
memfd with `F_SEAL_SHRINK`, `F_SEAL_GROW` and `F_SEAL_SEAL` before it passes
it. A server that cannot seal its heap so MUST NOT pass it, and answers
with `EPERM` every `UPCIE_IPC_OP_ATTACH` that would give the client
`UPCIE_IPC_ARRANGEMENT_DELEGATED`. A client MUST fail with `EPROTO` a
reply whose heap descriptor is smaller than `heap_nbytes`, is no memfd, or
lacks `F_SEAL_SHRINK` and `F_SEAL_GROW`, before it maps the heap. The heap's
description is in memory every client of the heap can write, so a client
MUST read each field of it once and check that copy.

The seals keep the heap's size, not its pages: a client can still punch a
hole in the heap with `fallocate()`, since no seal that leaves the clients'
writable mappings forbids that, and a later access to the hole by any process
may then fault. The clients a server passes the heap to are therefore one
trust domain over the heap, as their devices already reach all of it, and
section 13 says what a server requires of them.

The heap's description is at `heap_desc_offset` in the heap; its layout is
that of `struct hostmem_shared_desc` in uPCIe, which this version does not yet
specify. BARs are not part of the reply; a client asks for those with
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`.

Its own statuses:

* `EINVAL`: `arrangement` is unknown, or differs from the arrangement an
  earlier `UPCIE_IPC_OP_ATTACH` of the client gave.
* `EPERM`: the server does not give the client
  `UPCIE_IPC_ARRANGEMENT_DELEGATED`: the client asks for it and the server
  gives it `UPCIE_IPC_ARRANGEMENT_MEDIATED`, or the server has a heap it cannot
  seal.
* `EOPNOTSUPP`: the client asks for `UPCIE_IPC_ARRANGEMENT_MEDIATED` and the
  server cannot give that arrangement: it does not limit the bytes a client
  pins, or it cannot confine the client to its own memory.

An `UPCIE_IPC_OP_ATTACH` of a device the client is attached to answers as
the first one did, and changes nothing. The server's domain MAY refuse the
first attachment to a device with an errno of its own, such
as `EBUSY` when the device takes one client at a time, or `EDQUOT` when the
client's user holds as much as the domain lets it. A refused
`UPCIE_IPC_OP_ATTACH` changes nothing of the client's.

Under `UPCIE_IPC_IOVA_POLICY_VA` the heap's IOVA is the server's address of
it, and a description by base address names that address. A client that maps
memory at an IOVA equal to its own address SHOULD map the heap at the
server's address, so that the client's memory and the heap do not collide in
the address space. A client in the server's own process finds that address
taken by the server's own mapping of the heap, which keeps the client's memory
from those addresses just the same.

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

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "enum upcie_ipc_arrangement {"
:end-at: "};"
```

### UPCIE_IPC_OP_DETACH

The client ends its attachment to the device that `dev_index` names. The
command and the reply are the header alone. The client MUST have destroyed
its channels on the device first. The client's mappings and heap allocations
stay, since they belong to the address space and the connection, and are
released with the connection or with `UPCIE_IPC_OP_DMA_UNMAP`,
`UPCIE_IPC_OP_MAP_REPORT` and `UPCIE_IPC_OP_HEAP_FREE`. A later
`UPCIE_IPC_OP_ATTACH` of the device is a first one again. A client MAY detach
from a device marked `UPCIE_IPC_DEV_FLAG_REMOVED`, which frees its index once
no other client is attached.

A server MAY give an attachment an address space that ends with it, as a GPU
context made at `UPCIE_IPC_OP_ATTACH` in an address space of
`UPCIE_IPC_ASPACE_KIND_DEVICE`. A mapping in such an address space cannot
stay, so the server answers `UPCIE_IPC_OP_DETACH` with `EBUSY` while the
client holds a mapping there, and a client unmaps first. Of a device marked
`UPCIE_IPC_DEV_FLAG_REMOVED` or `UPCIE_IPC_DEV_FLAG_FAILED` the server
instead ends those mappings with the attachment, and a later
`UPCIE_IPC_OP_DMA_UNMAP` of one answers `ENOENT`. The server never moves such
a mapping to another address.

Its own statuses:

* `EBUSY`: the client has a channel on the device, or a mapping in an address
  space that ends with the attachment, or the server's domain still holds
  something of the client's for the device, as a queue it made for it.

A refused `UPCIE_IPC_OP_DETACH` changes nothing of the client's.

### UPCIE_IPC_OP_HEAP_ALLOC

An allocation belongs to the client that made it. The reply gives its offset
in the heap and its region handle, as section 11 describes. The server MAY
allocate more than `nbytes`, in a granule or alignment of its own, and the
status gives the length it allocated. `dev_index` is not read, since every
device shares the heap. Neither the command nor the reply
carries a descriptor.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_heap_alloc {"
:end-at: "};"
```

Its own statuses:

* `EOPNOTSUPP`: the server has no heap, the client is in
  `UPCIE_IPC_ARRANGEMENT_MEDIATED`, or none of the client's attachments is in
  an address space that holds the heap.
* `EINVAL`: it asks for zero bytes, or for an alignment that is not a power of
  two.
* `ENOMEM`: the allocation is larger than the heap, or does not fit in it.
* `ENOSPC`: the client holds as many mappings as the server gives one client.

### UPCIE_IPC_OP_HEAP_FREE

The command has the layout of `struct upcie_ipc_heap_alloc`. The client names
the allocation by its `offset`, and MUST NOT use the memory after the reply.
Neither the command nor the reply carries a descriptor.

Its own statuses:

* `EOPNOTSUPP`: the server has no heap, or the client is in
  `UPCIE_IPC_ARRANGEMENT_MEDIATED`.
* `EINVAL`: the command is shorter than `struct upcie_ipc_heap_alloc`.
* `ENOENT`: `offset` is not that of one of the client's allocations.
* `EBUSY`: a request of one of the client's channels, or the server's domain,
  holds the allocation's region, as section 11 describes.

### UPCIE_IPC_OP_MAP_REPORT

A server does not see a mapping a client makes through a passed address
space, so the client reports it. A client that maps memory through a passed
address space MUST report the mapping, since the server keeps other mappings
off only the ranges it knows of. The server lists a reported mapping
as the client's and answers with its region handle, which requests and the
domain name as they name a `UPCIE_IPC_OP_DMA_MAP` mapping's, as for a queue
the domain places in the memory. A client MUST NOT unmap a
mapping it reported; it reports the removal instead, and the server unmaps
the mapping and forgets it. When the client goes, the server unmaps what the
client reported and did not remove, since the client cannot any more. A
server MUST refuse a report that overlaps a mapping or its heap in the same
address space, and MUST NOT unmap a reported mapping, at a removal or at the
client's release, when its range overlaps a mapping made after the report,
so that the unmap reaches no other mapping the server knows of. `dev_index`
names a device whose attachment is in the address space whose descriptor the
server passed. A `removed` other than zero reports a removal, which names the
mapping by the `kind`, `iova` and `nbytes` it was reported with. Neither the
command nor the reply carries a descriptor.

In an address space of `UPCIE_IPC_ASPACE_KIND_NONE` a client reports memory of
its own by its physical addresses: `npages` addresses follow the structure,
each the start of `page_nbytes` of physical memory, in the order of the range,
and `iova` is not read. The client keeps the memory pinned, as hugetlb memory
is, for as long as the report stands, and reads the addresses as
`/proc/self/pagemap` gives them. The server lists the mapping at the first
address and does not unmap anything at a removal or at the client's release,
since nothing was mapped. It trusts the addresses only as far as it trusts
the client: without an IOMMU a delegated client reaches any memory through
the device anyway. A removal names the mapping by `kind`, the first address as
`iova`, and `nbytes`.

A request or the domain that holds a reported mapping's region keeps it, as
for a `UPCIE_IPC_OP_DMA_MAP` mapping, and the server answers a removal of it
with `EBUSY` until the region is let go. A delegated client could still unmap
the range through the passed descriptor; the hold keeps only a client that
follows the protocol from pulling memory from under its own queues.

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

* `EOPNOTSUPP`: the client is in `UPCIE_IPC_ARRANGEMENT_MEDIATED`; or, without
  `npages`, the server passes no descriptor of the device's address space, so
  a client maps nothing in it itself; or, with `npages`, the device's address
  space is not of `UPCIE_IPC_ASPACE_KIND_NONE`.
* `EINVAL`: it reports zero bytes, a range that wraps around, a kind other
  than `UPCIE_IPC_MAP_KIND_HOST` and `UPCIE_IPC_MAP_KIND_DMABUF`, or flags other
  than `UPCIE_IPC_DMA_MAP_FLAG_READ` and `_WRITE`; or, with `npages`, a kind
  other than `UPCIE_IPC_MAP_KIND_HOST`, a `page_nbytes` that is not a power of
  two of at least 4096, a count of addresses that does not cover `nbytes`, a
  command too short to hold them, or an address that is zero or not aligned to
  `page_nbytes`.
* `ENOENT`: a removal names a mapping the client did not report.
* `EBUSY`: a removal names a mapping whose region a request or the domain
  holds.
* `EEXIST`: the range overlaps a mapping or the heap.
* `EBUSY`: a removal names a mapping whose range overlaps a mapping made after
  the report.
* `ENOSPC`: the client holds as many mappings as the server gives one client.

A server that fails to unmap a removed mapping answers with that errno and
keeps listing the mapping.

### UPCIE_IPC_OP_STATUS

The command is the header alone. The reply's payload is a
`struct upcie_ipc_status`, the entries it counts, and the domain's blob, as
section 9 describes. Neither the command nor the reply carries a descriptor.

Its own statuses:

* `EPERM`: the client is in `UPCIE_IPC_ARRANGEMENT_MEDIATED`, or the server
  would give it that arrangement, whether it has attached or not and whether
  it is an observer or not, whatever the server would withhold from it;
  section 11 gives the rule.

A server MAY withhold from the asker what the status says about another
client: its `pid`, `uid` and `comm`, and the `iova`, `st_dev` and `st_ino` of
its mappings. It then gives zero for each, `UPCIE_IPC_STATUS_UID_REDACTED` for
the `uid`, and sets `UPCIE_IPC_CLIENT_FLAG_REDACTED` in the client's `flags`.
What a server withholds depends on who asks, by the asker's credentials and
admission, and not on whether the asker has attached. A server SHOULD
withhold another user's clients from an asker that is neither root nor an
observer it admitted.

### UPCIE_IPC_OP_DOMAIN

The payload, of any length up to the agreed limit, and the descriptors belong
to the server's domain, which defines its own operations, version and
structures. The protocol does not read the payload. A domain's errnos are its
own. A domain with more to return than the agreed limit returns it in parts,
over several commands.

The header's `dev_index` is the domain's to use. A domain command that acts
on a device MUST name it in `dev_index`, and the server MUST answer it as the
statuses of section 5 say for a device: `ENODEV` for a device the
server does not have, `EPERM` for a device the client has not attached, and
`EIO` for a device that failed. A domain command that acts on no device
ignores `dev_index`.

Its own statuses:

* `ENOSYS`: the server has no domain.

### UPCIE_IPC_OP_CHANNEL_CREATE

The client MUST be attached to the device that `dev_index` names, in either
arrangement. The command proposes the slots of each ring, each a power of
two, or zero for the server's choice. The server answers with the slots each
ring has, at most those proposed and a power of two, the length of each
ring's slots, which the domain sets, and in `sq_entry_slots_max` the most
slots a request may take, from 1 to the submission ring's slots. The reply
carries two
descriptors: a memfd holding the channel's memory, zeroed, which the client
maps shared, for reading and writing, and the client's end of the channel's
wake socket, as section 11 describes. The command carries no descriptor.

The command MAY carry a payload of the domain's after the structure, as what
the channel is for, and the reply MAY carry one, as the domain's name for the
channel's queue; their layout is the domain's, as for `UPCIE_IPC_OP_DOMAIN`.
A server whose domain takes no payload answers a command with one with
`EINVAL`. A client MUST accept a reply longer than the structure.

The reply's `flags` holds what the server promises of the channel. A client
MUST send `flags` as zero in the command, and a server MUST ignore the
command's `flags`. A server sets `UPCIE_IPC_CHANNEL_FLAG_IN_ORDER` for a
channel whose completions it places in the order of their requests, as
section 11 describes, and MUST NOT set a flag that the agreed version does
not define.

The rings lie in the channel's memory as section 11 describes, and the memfd
is at least as long as they are. A client MUST check the reply's fields
before it computes the length of the rings: each ring's slots a power of two,
and at most the number proposed where the command proposed one; each slot
length a power of two of at least `UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN`; and
`sq_entry_slots_max` from 1 to the submission ring's slots. Each count and
length is then at most 2^31, and the length of the rings,
`upcie_ipc_channel_nbytes()`, stays below 2^64. A client MUST fail with
`EPROTO` a reply that fails these checks, whose rings do not fit the memfd,
or whose second descriptor is not a `SOCK_SEQPACKET` socket, and MUST destroy
the channel before it closes the descriptors.

The server maps the channel's memory itself, and a client that shrank the
memfd would make the server's next access to it fault. A server MUST seal the
memfd with `F_SEAL_SHRINK` before it maps it, and SHOULD also seal it with
`F_SEAL_GROW` and `F_SEAL_SEAL`.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_channel_info {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** In the reply's flags: the server places"
:end-at: "#define UPCIE_IPC_CHANNEL_FLAG_IN_ORDER "
```

Its own statuses:

* `ENOSYS`: the server's domain defines no requests for channels.
* `EINVAL`: a proposed number of slots is neither zero nor a power of two,
  or the domain does not take the payload.
* `ENOSPC`: the client holds as many channels as the server gives one client.
* `EMSGSIZE`: the agreed limit of descriptors is below the reply's two.
* `EMFILE`: the server's descriptors are near its limit.

Each channel holds a descriptor of the server's for as long as it exists, its
end of the wake socket. A server MUST answer `EMFILE` rather than create a
channel that would leave it too few descriptors to accept a client, to
receive a message carrying the 253 descriptors that Linux lets one message
carry, and to hold every descriptor whose close it may yet let wait, so that
one user's channels cannot keep the server from serving the others.

### UPCIE_IPC_OP_CHANNEL_DESTROY

The command has the layout of `struct upcie_ipc_channel_info` and names the
channel by `channel_id`; the server ignores `dev_index`. The server stops
taking requests from the channel. For each request it took from the channel
and has not completed, the server either waits until the device has completed
the request or aborts the request, as section 11 describes. The server places
the completions of these requests, and answers. Requests still in the
submission ring get no completion. The server then no longer accesses the
channel's memory, and MAY give its `channel_id` to a later channel of the
client. Neither the command nor the reply carries a descriptor.

A server that aborts nothing answers only when the device has completed
every request, which a device that completes none delays without bound. The
channel's memory stays the client's after the reply, so a client MAY take
the completions from the completion ring then.

A `CHANNEL_DESTROY` that fails with a status other than `ENOENT` leaves the
channel in place: the server MAY still take requests from it and complete
them, and the client destroys it again, or the server frees it when the
client goes.

Its own statuses:

* `ENOENT`: `channel_id` names no channel of the client.

### UPCIE_IPC_OP_DEVICE_REGION_EXPORT

The command names a range of a region of the device that `dev_index` names:
the region by its vfio region index in `index`, and the range by `offset` and
`nbytes` in the region. `flags` MUST be zero. The client MUST be attached to
the device. The reply is the command's structure, and carries one
descriptor: a dma-buf of the range, as vfio-pci exports with
`VFIO_DEVICE_FEATURE_DMA_BUF`. A client imports the dma-buf where a peer
device needs to reach the range, as a GPU that writes a doorbell register of
an NVMe controller.

The dma-buf reaches the range alone. The descriptor of
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO` also reaches the device's other
regions, its interrupts and its reset. The server's domain decides which
ranges it exports to which client. The dma-buf stays the client's after the
connection closes, so a server MUST export only a range that the client may
keep reaching after its release. A reset of the device MAY revoke the
dma-buf.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_region_export {"
:end-at: "};"
```

Its own statuses:

* `EINVAL`: `nbytes` is zero, `offset` plus `nbytes` wraps around, or `flags`
  is not zero.
* `EACCES`: the server does not export the range to the client.
* `EOPNOTSUPP`: the server exports no range.
* `EPERM`: the client is in `UPCIE_IPC_ARRANGEMENT_MEDIATED`.
* `EMSGSIZE`: the client agreed to take no descriptor.

## 7. Notices

A server MAY send a client a notice, a command with
`UPCIE_IPC_HDR_FLAG_NO_REPLY`, at any time. A client MUST handle a notice
that arrives while it waits for a reply, and wait on. A server MUST NOT send
a command that wants a reply, and MUST NOT wait for a client on the
connection. This version defines one notice, `UPCIE_IPC_OP_DEVICE_EVENT`, and a
domain MAY define notices of its own. A client MUST ignore a notice it does
not know.

A server sends `UPCIE_IPC_OP_DEVICE_EVENT` to every connected client, observers
included, when it adds, removes or fails a device, as section 5 says. `dev_index`
names the device, `event` says what happened, and `bdf` names the device as
the status does. A server MUST NOT drop it.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** In a UPCIE_IPC_OP_DEVICE_EVENT: a device was added"
:end-at: "};"
```

A client's commands MUST want a reply, with one exception: a client MAY post a
`UPCIE_IPC_OP_DOMAIN` command, with `UPCIE_IPC_HDR_FLAG_NO_REPLY`, where the
domain defines it. A server MUST handle a posted command in order with the
connection's other commands and MUST NOT reply to it. When a posted command
fails, the domain MAY report the failure in a notice; otherwise the server
MUST end the connection. The domain makes that choice for each failure and
defines it, so a client MUST NOT expect one domain to choose as another does. A domain whose posted command carries several
requests defines whether the refusal of one fails the command, or is
reported in that request's completion. A server MUST end the connection of a client that
posts a command of another operation, that posts before
`UPCIE_IPC_OP_VERSION`, or that is an observer.

A server MUST deliver its replies and notices to a client in the order it
sends them, and MUST NOT drop a reply. What the client's socket cannot take
yet waits at the server. A server MAY drop a notice that its domain defines
as one it may drop, MAY stop reading a client while messages wait for it, and
MAY end the connection of a client that leaves more waiting than the server
holds. A client MUST NOT wait to send a command without reading what arrives
meanwhile. The end of the connection arrives after the notices sent before
it, so a client that checks between commands whether the server is still
there takes the notices that wait first.

These rules leave no state in which the client and the server wait for each
other.

No order holds between the messages on the socket and the slots of a
channel's rings. A domain that needs a notice to reach the client before a
completion, as output a request wrote, MUST provide the order itself, as by a
count in the completion that the client compares with the notices it has
received.

## 8. Domains

The reply to `UPCIE_IPC_OP_VERSION` names the server's domain and its
version, as in `nvme 1`. uPCIe assigns no domain names. What two
domains both need moves into the protocol in a minor version.

A domain MAY need limits above `UPCIE_IPC_MSG_NBYTES_BASE` and
`UPCIE_IPC_FDS_BASE`, and then defines them. Its server answers the domain's
commands with `EMSGSIZE` while the agreed limits are below them, and MUST NOT
refuse `UPCIE_IPC_OP_VERSION` for that reason, since an observer or a client
that sends only the operations of section 6 needs no more than the base
limits.

## 9. Status

The reply to `UPCIE_IPC_OP_STATUS` starts with `struct upcie_ipc_status`,
below. The entries follow at `hdr_nbytes`: `ndevs` devices, `naspaces`
address spaces, `nmaps` mappings and `nclients` clients, in that order, each
of the length the structure gives. A later version appends fields to an entry
and to the structure, so a reader MUST step by the lengths given and not by
the sizes it was built with. Each length MUST be at least the size its
structure had in version 0.1, which `UPCIE_IPC_STATUS_*_NBYTES_MIN` gives, and
a reader MUST reject a status with a shorter one. A reader of an entry
shorter than its structure MUST take the fields the entry does not give as
zero, and a version that appends a field MUST give zero the meaning "not
given". The domain's blob follows the entries, at the offset `nbytes` from
the start of `struct upcie_ipc_status`, and is `domain_nbytes` long. A reader
MUST reject a status whose `hdr_nbytes` and entries together exceed `nbytes`,
or whose `nbytes` and `domain_nbytes` together exceed the reply's payload. When the mappings do not fit in one message, the server lists part
of them and sets `UPCIE_IPC_STATUS_FLAG_MAPS_CUT`. When the clients do not fit
either, the server lists part of them too and sets
`UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT`. A message of
`UPCIE_IPC_MSG_NBYTES_BASE` has room for at most 29 clients. The server SHOULD cut the mappings, and then the clients, rather
than the domain's blob, which a reader may need whole. It MUST NOT cut the
devices or the address spaces.

The mappings include the regions of memory of the server's own that its domain
gave a client, as `UPCIE_IPC_MAP_KIND_DOMAIN`.

Each device and each mapping names its address space in `aspace`, by its
index among the address-space entries; a device's is the one its clients'
attachments are in unless the server gives an attachment its own. An entry
whose `kind` is zero is an index not in use, as of an address space the
server removed after its last client went. An address space lists
`heap_nbytes` and `heap_used` only when it holds the heap. The server's
domain enters memory into an address space of
`UPCIE_IPC_ASPACE_KIND_DEVICE`, as a GPU's addresses of a context; the
server passes no descriptor of such an address space, so its clients neither
map into it themselves nor report mappings.

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_status {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "/** The server holds more mappings than listed */"
:end-at: "#define UPCIE_IPC_STATUS_FLAG_CLIENTS_CUT "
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
:start-at: "/** In a device's flags: the server stopped its DMA"
:end-at: "#define UPCIE_IPC_STATUS_UID_REDACTED "
```

## 10. Release of a client

When a client's connection closes, for any reason, the server MUST release
what the client held, in this order: first the server stops taking requests
from the client's channels, the domain stops the device using the client's
memory, and the server waits until the device has completed every request
that holds one of the client's regions, and the domain lets go of the regions
it holds and of the memory it entered; then the server unmaps the client's
`UPCIE_IPC_OP_DMA_MAP` mappings and the mappings it reported, frees its heap
allocations, and frees its channels. The order holds because a queue has to be
deleted, and a request completed, before the memory under it is unmapped.

A server cleans up the memory of a client that went, always. A domain that
cannot delete a queue, or cannot tell that the device has stopped using a
region, keeps holding the region, or reports that its release failed when
the queue lies in memory of the server's, as the heap, and the server then
MUST make the device reach none of the client's memory before it unmaps
anything. The domain first
tries what spares the other clients, as aborting only that client's queues.
Failing that, the server stops all of the device's DMA, as by clearing Bus
Master Enable in the command register or by a function reset, marks the
device with `UPCIE_IPC_DEV_FLAG_FAILED` in the status, and answers
`UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`, `UPCIE_IPC_OP_DEVICE_REGION_EXPORT`,
`UPCIE_IPC_OP_ATTACH`, `UPCIE_IPC_OP_DMA_MAP` and
`UPCIE_IPC_OP_CHANNEL_CREATE` for the device with
`EIO` until a reset succeeds, or until the server sets the device up again
itself and clears the flag, as it answers a `DOMAIN` command that acts on
the device, as section 6 says. Either way the server then unmaps and frees the
client's memory as for any release. No device reaches the old IOVAs, so a
later mapping MAY be given them. Memory the domain entered stays the
domain's. A server that cannot stop the device MUST leave the client's
mappings and heap allocations in place rather than let another client be
given their IOVAs while the device reaches them, until a held region is let
go or, when none is held, until the server ends. Stopping the device takes it
from its other clients too, which is the price of the cleanup.

## 11. Channels

A channel carries a domain's requests and their completions in memory the
server shares with one client, without a message on the socket per request.
The client places requests in the channel's submission ring, and the server
takes them, checks them, has the device carry them out, and places their
completions in the completion ring. The connection carries only the set-up
of channels, and each channel's wake socket the wake-ups. The domain defines its requests and their checks,
and the protocol the rings, the regions by which requests name memory, and
the credits. A client in either arrangement MAY use channels.

### Arrangements

The reply to `UPCIE_IPC_OP_ATTACH` says in `arrangement` how the client uses
the device. The server chooses it per client, from the client's credentials
and its own policy. A client MAY ask for an arrangement in the command. A
server MUST give `UPCIE_IPC_ARRANGEMENT_MEDIATED` to a client that asks for
it, when the server limits the bytes a client pins and can confine the
client to its own memory, and MUST NOT give
`UPCIE_IPC_ARRANGEMENT_DELEGATED` to a client it would mediate. The first
`UPCIE_IPC_OP_ATTACH` of a client fixes its arrangement for the connection. A
device trusts its queues, its doorbells and every
address in a command it fetches, so a client that writes any of them reaches
all memory the device reaches.

Under `UPCIE_IPC_ARRANGEMENT_DELEGATED` the server delegates the device's
data path to the client: it MAY pass the client the device's regions, the
address space and the heap, and the client MAY submit to the device itself.
The server still holds the device, admits the client, resets the device and
releases the client's memory. This is safe among clients that trust each other, or when
the client was given a function of its own, such as an SR-IOV virtual
function, in an address space of its own that does not hold the heap.

Under `UPCIE_IPC_ARRANGEMENT_MEDIATED` the client reaches the device only
through channels and `UPCIE_IPC_OP_DOMAIN`, and names memory by region, and,
in an address space of `UPCIE_IPC_ASPACE_KIND_DEVICE`, by its addresses
there.
The server MUST answer `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`,
`UPCIE_IPC_OP_DEVICE_REGION_EXPORT`, `UPCIE_IPC_OP_DEVICE_RESET` and
`UPCIE_IPC_OP_STATUS` from such a client with `EPERM`, answers `UPCIE_IPC_OP_HEAP_ALLOC`, `UPCIE_IPC_OP_HEAP_FREE` and
`UPCIE_IPC_OP_MAP_REPORT` with `EOPNOTSUPP`, and MUST NOT pass it the address
space nor the heap, which every client of the device shares. The server
chooses the IOVAs of its mappings, and answers with
`UPCIE_IPC_IOVA_POLICY_ALLOC`. A server MUST limit the bytes such a client
pins; a limit on the number of its mappings alone does not bound them.

A device with addresses of its own, as a GPU with a context per client or a
device emulated in software, translates them itself, and is in an address
space of `UPCIE_IPC_ASPACE_KIND_DEVICE`. A mediated client MAY learn and name
addresses of that address space, as a GPU kernel computes them, since the
device's translation confines it to what the server mapped there. A server
that gives a mediated client's attachment such an address space MUST map into
it only that client's regions and the memory its domain entered for that
client. The server can confine a client there only when the address space is
the client's own. In one that the device's clients share, such as one GPU
context for every client of a card, code that a client runs on the device can
compute the address of another client's memory, so the server MUST NOT give
`UPCIE_IPC_ARRANGEMENT_MEDIATED` in it.

A server MAY give this arrangement in an address space of
`UPCIE_IPC_ASPACE_KIND_NONE`, of a device that reaches all of physical memory
with no translation of its own and no IOMMU. The server then hands the device
the physical addresses of the client's pinned pages, so it MUST check every
address a request names against the client's regions before the device sees
it, and MUST NOT let a client name an address of its own.

The client keeps the memfd it mapped and can remove pages from it, as by
punching a hole, and the kernel can move a page that is only locked, while
the device keeps the page's address. A server that gives the device the
physical addresses of a client's pages, in an address space of
`UPCIE_IPC_ASPACE_KIND_NONE` or in one of `UPCIE_IPC_ASPACE_KIND_DEVICE` on a
host without an IOMMU in front of the device, therefore MUST hold a long-term
pin on every page it gives the device, as `pin_user_pages()` with
`FOLL_LONGTERM` does, from `UPCIE_IPC_OP_DMA_MAP` until the device no longer
reaches the page, and MUST answer `UPCIE_IPC_OP_DMA_MAP` of a memfd from such
a client with `EOPNOTSUPP` when it cannot. A device emulated in software
reaches the memory through the server's own mapping, so it is given no
physical address and needs no such pin.

### Rings

A channel's rings have the layout of `upcie_ring.h`, which rings outside the
protocol share, such as a ring a GPU kernel consumes. A ring is a line of 64
bytes that only its producer writes, a line of 64 bytes that only its
consumer writes, and its slots:

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "struct upcie_ring_prod {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "struct upcie_ring_cons {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "struct upcie_ring {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "/** In flags: the party waits for the other's counter"
:end-at: "#define UPCIE_RING_FLAG_WAKE_AT "
```

A channel's two rings complete with a completion ring: the server consumes
the submission ring and produces the completion ring, and the client the
reverse. In a channel the two lines of a ring are adjacent, as
`struct upcie_ring`, and nobody writes `stop`, `state`, `completed`,
`fail_req`, `fail_status` or `fail_info`, which stay zero. The submission
ring's `struct upcie_ring` is at offset zero of the channel's memory, and the
completion ring's at the first multiple of 64 bytes after the submission
ring's slots:

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "upcie_ipc_channel_cq_offset(const struct upcie_ipc_channel_info *info)"
:end-at: "}"
```

A ring's slots follow its `struct upcie_ring`. A ring has a power of two of
slots, `nslots`, each of the same length, a power of two of at least
`UPCIE_IPC_CHANNEL_SLOT_NBYTES_MIN` bytes. `head` and `tail` count slots from
zero in 64 bits and do not wrap, and the slot counted `n` is at index
`n & (nslots - 1)`. The ring holds `tail - head` slots.

A completion takes one slot. A request takes the consecutive slots its
`nslots` gives, at least one and at most the channel's `sq_entry_slots_max`.
Its slots follow the one where it starts by count, so a request that starts
in the ring's last slot continues in its first. A producer MUST write
`tail` only to count whole requests, never a part of one.

A producer MUST finish writing a request or a completion before it writes,
with release ordering, a `tail` that counts it. A consumer MUST read `tail`
with acquire ordering before it reads the slots it counts. A consumer MUST
finish reading a slot before it writes, with release ordering, a `head` past
it, and a producer MUST read `head` with acquire ordering before it writes the
slot again.

A party that can make no progress MAY ask to be woken: it sets
`UPCIE_RING_FLAG_NEED_WAKEUP` in the `flags` of its own line of the ring it
waits on, then reads again what it depends on, and waits only while it still
can make no progress. The write of `flags` and the reads after it MUST be
sequentially consistent. It clears the flag when it resumes. The client sets
it in the completion ring's consumer line while that ring is empty, and
depends on the completion ring's `tail`. The server sets it in the submission
ring's consumer line while that ring is empty, and depends on the submission
ring's `tail`; and in the completion ring's producer line while every credit
is held, and depends on the completion ring's `head`.

A client that waits for more than one completion MAY write, in the completion
ring's consumer `wake_at`, the `tail` it waits for, and set
`UPCIE_RING_FLAG_WAKE_AT` together with `UPCIE_RING_FLAG_NEED_WAKEUP`.
It writes `wake_at` before the flags, with release ordering, and `wake_at`
MUST lie at least 1 and at most the completion ring's `nslots` past its
`head`. The server reads `wake_at` after it reads the flags, with acquire
ordering, and MUST wake the client once the `tail` it writes has reached
`wake_at`, and SHOULD NOT wake it before. The client MUST read `tail` again
after every wake-up, so a server that wakes it earlier is correct, only
slower. Without the flag, the server ignores `wake_at`.

The server writes the completion ring's `tail`, then reads the completion
ring's consumer `flags`, and wakes the client when
`UPCIE_RING_FLAG_NEED_WAKEUP` is set. The client writes the submission ring's
`tail`, then reads the submission ring's consumer `flags`, and wakes the
server when `UPCIE_RING_FLAG_NEED_WAKEUP` is set; it writes the completion
ring's `head`, then reads the completion ring's producer `flags`, and wakes
the server when `UPCIE_RING_FLAG_NEED_WAKEUP` is set. That write and that
read MUST be sequentially consistent too, so that either the waiting party
sees the write or the writing party sees the flag.

### Wake-ups

Each channel has a wake socket: a `SOCK_SEQPACKET` socket pair of which the
server keeps one end and passes the other in the reply to
`UPCIE_IPC_OP_CHANNEL_CREATE`. A wake-up is a message of one byte on it, in
either direction; the byte's value means nothing. A wake-up stays on the
socket until its receiver reads it, so a consumer that sets a ring's `flags`,
finds it can take nothing, and then waits for its end of the wake socket to
become readable, loses no wake-up sent in between. A consumer reads every
wake-up that waits before it looks at the ring again.

The two ends are separate open file descriptions, so nothing the client does
to its end, such as clearing `O_NONBLOCK` or leaving wake-ups unread, makes
the server's end block. A server MUST send a wake-up without waiting, as with
`MSG_DONTWAIT`, and treats a socket that takes no more as one on which a
wake-up waits already. A server MUST read its end without waiting, and MAY
read a bounded number of wake-ups at a time. A server sends with
`MSG_NOSIGNAL`, so that a client that shut its end down does not stop the
server.

A read of zero bytes means either that the client closed or shut down its
end, or that it sent an empty message, and the server cannot tell the two
apart. A client MUST keep its end open, and send no empty message, until the
reply to the channel's `UPCIE_IPC_OP_CHANNEL_DESTROY`; a server MUST end the
connection of a client that does not. A client MAY wait on several channels'
wake sockets at once, and MAY use a channel on one thread while another uses
the connection, since no wake-up travels on the connection.

Wake-ups do not travel on an eventfd shared with the client, because a
client that shares an eventfd's file description can clear its `O_NONBLOCK`
and fill its counter, so that the server's next write to it blocks. They do
not travel on the connection either, where a wake-up would wait behind a
command of the same connection that waits for its answer.

### Requests and completions

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "struct upcie_ring_req {"
:end-at: "};"
```

```{literalinclude} ../../include/upcie/upcie_ring.h
:language: c
:start-at: "struct upcie_ring_cpl {"
:end-at: "};"
```

Every request starts with `struct upcie_ring_req`, and every completion
with `struct upcie_ring_cpl`; the domain defines `opcode`, `flags` and the
rest, for a request by its slots together. The server MUST complete every request it takes
exactly once, with the request's `tag`.

When the reply to `UPCIE_IPC_OP_CHANNEL_CREATE` does not set
`UPCIE_IPC_CHANNEL_FLAG_IN_ORDER`, the server MAY complete the channel's
requests in any order. A client MUST NOT assume an order then, and MUST match
a completion to its request by `tag`. A client that needs one request done
before another waits for the first one's completion before it places the
second.

When the reply sets `UPCIE_IPC_CHANNEL_FLAG_IN_ORDER`, the server MUST place
the channel's completions in the completion ring in the order in which the
client placed their requests in the submission ring. The completion that the
completion ring counts `n` is then that of the request that the submission
ring counts `n`, and a client MAY match completions to requests by that count
and MAY place a request before the completions of the requests ahead of it
have arrived. The order holds for every completion, also for one whose
`error` is not zero. Each completion still carries the `tag` of its request.

`UPCIE_IPC_CHANNEL_FLAG_IN_ORDER` orders the completions of one channel. A
client MUST NOT take from it an order between the completions of two
channels. A client MUST NOT take from it that the device carries out the
requests in the order of their submission, nor that a request that failed
keeps the requests after it from the device; the domain defines whether
either holds.

`error` is zero when the device completed the request, and `status`, which
the domain defines, then holds the outcome, such as the device's status.
Otherwise `error` holds one of these, or an errno the domain defines. With
each of them but `ECANCELED` the request reached no device:

* `ESTALE`: a region handle names no current region of the client.
* `EFAULT`: a range is empty, lies outside its region, or wraps around.
* `EACCES`: the request would have the device write a region that does not
  allow writes, or read one that does not allow reads.
* `EPERM`: the domain does not let the client make the request.
* `EINVAL`: the request is malformed for the domain.
* `ECANCELED`: the server aborted the request, as "Aborted requests" below
  describes.

### Regions

```{literalinclude} ../../include/upcie/upcie_ipc_msg.h
:language: c
:start-at: "struct upcie_ipc_ring_buf {"
:end-at: "};"
```

A region is memory of a client's that the server names by a handle: a
mapping made with `UPCIE_IPC_OP_DMA_MAP`, an allocation from the heap, or
memory of the server's own, such as memory of the device, that its domain
gives the client. The replies to `UPCIE_IPC_OP_DMA_MAP` and
`UPCIE_IPC_OP_HEAP_ALLOC` give the handle, and a domain gives the handles of
its own memory in its replies. The reply to `UPCIE_IPC_OP_MAP_REPORT` gives
the handle of a mapping the client reported, which `UPCIE_IPC_OP_DMA_UNMAP`
does not remove. A
handle is never zero, so zero names no region, and it is opaque to the
client. A server MUST NOT give a client the same handle for two regions, also
after the first one is gone. How the device reaches a region is the server's
concern: at one IOVA, through a description of its pages, or through a
translation of the device's own. A mapping allows the reads and writes its
`UPCIE_IPC_DMA_MAP_FLAG_READ` and `UPCIE_IPC_DMA_MAP_FLAG_WRITE` give, a heap
allocation allows both, and memory of the server's allows what its domain
says.

A request, and a command of a domain, names memory by
`struct upcie_ipc_ring_buf`: a region handle, an offset in the region and a
length, never by address. Before the server gives the device an address in a
region, it MUST check that the handle names a current region of the client,
and that the range is not empty, lies within it and does not wrap around.

A region is held while the device may reach it. A request holds the regions
it names from when the server takes it until the device has completed it. The
server MUST let go of a request's regions before it writes a `tail` of the
completion ring that counts the request's completion, so that a client that
has taken the completion can unmap the memory. The domain holds a region that
the device reaches outside requests, such as the memory under a queue it
created for the client, for as long as the device may reach it. A server MUST
answer `UPCIE_IPC_OP_DMA_UNMAP` and `UPCIE_IPC_OP_HEAP_FREE` of a held region
with `EBUSY`, and MUST NOT free memory of its own while its region is held.

### Aborted requests

A server MAY abort a request instead of waiting until the device has
completed it. A server MAY abort only a request that it took from a channel
and has not completed, and only after it received the
`UPCIE_IPC_OP_CHANNEL_DESTROY` of that channel. The
`UPCIE_IPC_OP_CHANNEL_DESTROY` of one channel MUST NOT abort a request of
another channel. Whether a server aborts, and how it makes the device give a
request up, is the domain's choice.

The server MUST complete an aborted request exactly once, as every request it
took, with the request's `tag` and with `error` `ECANCELED`. A request that
the device completed before the server aborted it gets the device's
completion and no other. On a channel with
`UPCIE_IPC_CHANNEL_FLAG_IN_ORDER`, the completions of aborted requests are
in the order of their requests too.

An aborted request holds its regions until the device no longer reaches
them. The server MUST first make the device give the request up, then let go
of the request's regions, then place the completion, and MUST write a `tail`
of the completion ring that counts the completion only after that, as for
every completion. A client that has taken a completion with `ECANCELED` can
therefore unmap the memory the request named. A server that cannot make the
device give a request up MUST NOT abort it.

`ECANCELED` says that the server did not wait for the device. The device may
have carried out none of the request, a part of it, or all of it, and a
client MUST NOT take from `ECANCELED` that the request had no effect, nor
that the memory the request named is unchanged. A client that needs to know
the outcome of its requests waits for their completions before it sends
`UPCIE_IPC_OP_CHANNEL_DESTROY`.

After the reply to `UPCIE_IPC_OP_CHANNEL_DESTROY`, the completion ring holds
one completion for every request the server took and the client has not
consumed: the device's, or one with `ECANCELED`. The submission ring's `head`
counts the requests the server took; the requests after it reached no device
and have no completion.

### Credits

A channel has a credit per slot of its completion ring. A request holds one,
whatever the slots it takes in the submission ring, from when the server takes it from the submission ring until the client has
consumed its completion, that is, until the completion ring's `head` has
passed it. The server counts the credits held from its own count of the
completions it placed, published or not, and MUST NOT take a request while
every credit is held. The completion ring then always has room for the
completion of a request the server took, and the server never waits for a
client. A server MAY take fewer, so that the device holds fewer of a
channel's requests. A client MAY place more requests than it has credits; the
rest wait in the submission ring.

### What the server trusts

The server trusts nothing the client writes in a channel's memory. It MUST
keep the submission ring's `head` and the completion ring's `tail` in memory
of its own and MUST NOT read either back from the channel. It MUST read each
of the client's `tail` and `head` once per use and work from that copy, and
MUST copy a request out before it checks it, as section 2 says, taking its
length from the copy. A server MUST end the connection of a client whose
submission ring holds more than `nslots` slots, whose completion ring's
`tail - head` is more than `nslots`, or whose request gives an `nslots` of 0,
above `sq_entry_slots_max`, or past the slots that `tail` counts. A server MAY
take a bounded number of requests from one ring at a time, and SHOULD, so
that one client does not occupy it.

## 12. Versions and operation numbers

Version 0.1 is the first. While the major version is 0 the protocol is not
stable: each minor version may change any operation, layout or meaning, and
two ends speak each other's protocol only when both their major and minor
versions are equal. A client MUST treat a reply to `UPCIE_IPC_OP_VERSION`
with another minor version as malformed. Version 1.0 marks the protocol
stable, and from then on a minor version adds to the protocol and changes
nothing a lower one defined, so an end that speaks minor N speaks every minor
below it, and a change to a layout or to the meaning of a field takes a new
major version. An operation
number, once released, MUST NOT be given to another operation.

## 13. Security considerations

A client given the vfio device's descriptor, in `UPCIE_IPC_OP_DEVICE_GET_REGION_INFO`, reaches all of
the device, its interrupts and its reset. A client given the address space's
descriptor, in `UPCIE_IPC_OP_ATTACH`, maps any memory of its own into the address space,
where every device attached to it reaches that memory. A server passes these
descriptors only to clients it trusts with that; admission by user id, in
section 3, is the protocol's only means to decide it. A client given a
dma-buf, in `UPCIE_IPC_OP_DEVICE_REGION_EXPORT`, reaches the range it names,
and keeps it after its connection closes.

Without an IOMMU, a device reaches all of physical memory, and the heap's
description holds physical addresses. Every client that the heap is passed
to can write the heap's description, so a server MUST translate an address in
the heap from a table of its own, and not from the description. A server
under `uio_pci_generic` gives its clients, and its devices, no isolation. A
client in
`UPCIE_IPC_ARRANGEMENT_DELEGATED` of such a device drives the device itself and
so reaches all of physical memory, as root does, and a server MUST give that
arrangement only to clients it trusts with that. A client in
`UPCIE_IPC_ARRANGEMENT_MEDIATED` reaches only what the server's checks let
the device reach, so the mediated arrangement is the one for clients the
server does not trust that far.

Every client the heap is passed to can write all of it and punch holes in
it, and its devices reach all of it. A server MUST pass the heap only to
clients that trust each other with all of it, and a server that reads or
writes the heap itself trusts those clients not to make that access fault.

Under `UPCIE_IPC_ARRANGEMENT_MEDIATED` the clients of a device share one
address space, since the IOMMU tells requests apart by the function that
makes them. Each client's isolation from the others is the server's checks of
section 11 and nothing else, and the device reaches every client's regions.
A client in `UPCIE_IPC_ARRANGEMENT_DELEGATED` of the same device reaches all of
that address space, the mediated clients' memory included, so mediated
clients are isolated from each other, not from a delegated client.

When the server chooses the IOVAs of mediated clients and a delegated client
chooses its own under `UPCIE_IPC_IOVA_POLICY_VA`, a mapping of the server's
choice can take an IOVA that the delegated client maps at later, and the
delegated client's mapping is then refused. A server that mixes the two SHOULD choose
IOVAs from a window that no process address reaches.

A server limits each client's channels, regions and mappings, and its pinned
memory. It does not limit the connections of one user id; a server that
admits users who do not trust each other limits those in its admission.

A client that dies leaves its mappings to the server's release, in section
10. A server whose domain does not stop the device first leaves the device
able to reach memory that the server then frees.

## 14. References

* RFC 2119 and RFC 8174, Key words for use in RFCs to Indicate Requirement
  Levels (BCP 14).
* `<linux/vfio.h>`, the Linux UAPI header of VFIO.
* The Linux iommufd documentation, `Documentation/userspace-api/iommufd.rst`.
* vfio-user, the protocol by which QEMU talks to a device emulated in another
  process, `docs/interop/vfio-user.rst` in QEMU.
