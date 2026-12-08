# Libraries

Every header is bundled by the umbrella `upcie.h`, or can be included on its own.
The descriptions below follow the bottom-up layering.

## Primitives

`bitfield.h`
: Macros and helpers for working with bitfields: extraction, masking, shifting,
  and printing of fields packed within integers or registers.

`barriers.h`
: Compiler and memory barriers for ordering loads and stores. The NVMe queue
  pair uses `dma_wmb()` ahead of the SQ tail doorbell and `dma_rmb()` after the
  phase check of a completion; the MMIO accessors themselves emit none.

`debug.h`
: Conditional debug logging behind a single `UPCIE_DEBUG` macro. Enabled for
  debug builds and compiled out otherwise.

`upcie_versions.h`
: The versions of the layouts one process hands another, such as the shared
  heap's description, kept apart from the library version.

`upcie_heap.h`
: An allocator of offsets within a range of bytes, with an offset-ordered
  freelist stored outside the range. `dmamem_heap.h` allocates the memory of a
  dmamem with it.
  `hostmem_hugepage_vaheap.h` uses it for hugepages that no device accesses.
  `cudamem_heap.h` and `hipmem_heap.h` allocate GPU memory with it.

`mmio.h`
: Volatile 32-bit and 64-bit load and store helpers for MMIO access, suited to
  PCI BARs and device registers.

`upcie_mem.h`
: `struct upcie_mem_info`, which describes a range of memory to a consumer,
  such as a GPU that accesses the queues of an NVMe queue pair: whether the
  range is host memory, device memory or registers, its address and length,
  and a dma-buf that contains it. The header compiles on its own, without
  `upcie.h`.

## PCI and VFIO

`pci.h`
: PCI device discovery, BDF parsing and formatting, and BAR mapping.

`vfioctl.h`
: Wraps the Linux VFIO ioctls with helpers and structs for managing containers,
  IOMMU groups, and devices, including DMA mapping into the IOMMU.

`upcie_device.h`
: A handle, `struct upcie_device`, for a PCIe function opened through a vfio
  cdev with iommufd, a vfio type1 group, or `uio_pci_generic`. A device server
  can embed the handle in a struct of its own. The functions of the header map
  a BAR, read and write the configuration space, set Bus Master Enable, reset
  the function, and describe the device and its regions as
  `VFIO_DEVICE_GET_INFO` and `VFIO_DEVICE_GET_REGION_INFO` do.

`upcie_aspace.h`
: The address space in which a driver opens its devices and allocates the
  memory for their DMA: the IOAS of an iommufd, a type1 container, or none, in
  which devices access memory at its physical address. The devices of one IOMMU
  group must be opened in one address space. An address space can also contain
  more hugepage memory and dma-bufs, such as the BAR of a peer device.

`upcie_hotplug.h`
: Reads the kernel's PCI hotplug events from the kernel's uevent netlink
  socket, which the caller polls in its own loop: the event of a function
  bound to vfio-pci or `uio_pci_generic`, which a device server then serves,
  and the event of a function that was unbound or removed, which the server
  then stops serving.

## Host memory

`hostmem.h`
: Top-level entry point for host memory management, delegating to the
  components below.

`hostmem_config.h`
: Shared sizing and granularity configuration, such as hugepage size and
  allocation granularity.

`hostmem_hugepage.h`
: Physically contiguous memory via Linux hugepages, with allocation and physical
  address resolution. Ideal for direct hardware access or P2P DMA.

`hostmem_hugepage_vaheap.h`
: A heap of hugepages for memory that no device accesses, such as the buffers
  of io_uring: allocation returns a virtual address, and the heap has no
  physical or device addresses, so it works without `CAP_SYS_ADMIN`. Hugepages
  that a device reads or writes are a dmamem, allocated with `dmamem_heap.h`.

`hostmem_heap.h`
: A simple heap allocator over a hugepage-backed region, with virtual-to-physical
  resolution per block.

`hostmem_dma.h`
: A malloc-like interface for allocating and freeing DMA-capable buffers.

## dma-buf

`dmabuf.h`
: Represents a dma-buf and the physical pages behind it, segments those pages
  into a LUT for raw-physical DMA, and pretty-prints the layout. The dma-buf may
  originate from host memory (memfd via udmabuf) or device memory such as CUDA.
  This header needs nothing beyond libc.

`experimental/dmabuf_import.h`
: **Experimental.** Resolves the DMA addresses behind a dma-buf
  (`dmabuf_import_attach`/`dmabuf_import_detach`), which is what populates the
  structure above. It imports the dma-buf through the out-of-tree
  `dmabuf_import` module, shipped in the `upcie-experimental` DKMS package
  (see `experimental/dmabuf_import`). When its UAPI header
  `<linux/dmabuf_import.h>` is absent these helpers compile as stubs returning
  `ENOTSUP` and `UPCIE_HAVE_DMABUF_IMPORT` is 0, so uPCIe still builds without
  it; the module must also be loaded at runtime for the import to succeed.

  The GPU memory helpers (`cudamem_heap.h`,
  `hipmem_heap.h`) and `dmamem_dmabuf_registry.h` all obtain their physical
  addresses through this header, so they have the same dependency.

## DMA memory

`dmamem.h`
: A region a device can read and write, plus the translation from a pointer
  into it to the address the device puts on the bus. One translator serves
  every flavour, and which applies follows the shape of the region: arithmetic
  from a base where it resolves as one contiguous range, a registry lookup
  where it resolves per granule.

`dmamem_registry.h`
: Resolves arbitrarily many registered regions through a granule-indexed
  table, so a lookup stays a single load however many are registered. What the
  device can address is the allocation a registration falls inside, held as a
  refcounted backing. Registration and removal are not thread-safe and the
  consumer serialises them; translation is lock-free.

`dmamem_heap.h`, `dmamem_hostmem.h`, `dmamem_memfd.h`, `dmamem_dmabuf.h`
: A suballocating heap over a dmamem, and the constructors for the flavours:
  hugepages, a memfd, and an existing dma-buf.

`dmamem_udmabuf.h`
: Exports a range of a memfd dmamem as a dma-buf through `/dev/udmabuf`.
  Without an iommufd, `dmamem_from_memfd()` maps the memfd in no IOAS, for a
  device emulated in software that accesses the memory through such a
  dma-buf.

`dmamem_vaddr.h`
: Constructors of a dmamem for memory that the caller allocated, by its
  address, and for a range of an IOAS that other code mapped.

`dmamem_cuda.h`, `dmamem_hip.h`
: Registry backends for device memory that CUDA and HIP allocate, which put
  the physical addresses of the allocations in the LUT.

`dmamem_dmabuf_registry.h`
: **Experimental.** A registry whose registrations are dma-bufs that the
  program exported itself, from host memory or from a device such as a GPU,
  each described by a `struct upcie_mem_info` and registered with
  `dmamem_register_dmabuf()`. This registry calls no GPU runtime: the program
  allocates with its runtime and exports the dma-buf. The LUT contains the
  physical addresses that the `dmabuf_import` module reads from the dma-buf's
  scatter list, or, through `dmamem_iommu_map_pa.h`, IOVAs.

`dmamem_iommu_map_pa.h`
: **Experimental.** Decorates a `dmamem_registry` backend so its allocations are
  addressable with an enforcing IOMMU: the inner backend enumerates physical
  addresses as usual, the decorator inserts them into the target device's IOMMU
  domain, and the LUT is rewritten to hold the resulting IOVAs: a decorated LUT
  resolves to IOVAs, not to the physical addresses one otherwise holds.
  Translation and the submit path are unchanged, so a backend serves both
  `iommu=pt/off` and an enforcing IOMMU with one implementation; see
  `dmamem_from_cuda_iommu_map_pa()`, `dmamem_from_hip_iommu_map_pa()`, and
  `dmamem_from_iommu_map_pa()` with the callbacks of
  `dmamem_dmabuf_registry.h`. IOVAs
  come from a caller-reserved window the domain's owner must be kept out of:
  `dmamem_iommu_map_pa_reserve_window()` under iommufd, once the target device
  is attached, or a window above installed RAM by convention under a type1
  container. Carries the same DKMS dependency as `experimental/iommu_map_pa.h`.

## Experimental

Both out-of-tree modules ship in one binary package, `upcie-experimental-dkms`,
attached to each uPCIe release and carrying the uPCIe version. Installing it
unlocks every experimental path at once. The modules stay separate entities,
each with its own author, licence and README under
`/usr/src/upcie-experimental-<version>/`, so each can be discussed, and retired,
on its own once an upstream facility supersedes it.

### Module auto-load

Installing the package loads `dmabuf_import` and `iommu_map_pa`, and arranges
for them to load on boot via
`/usr/lib/modules-load.d/upcie-experimental.conf`. Both are misc devices with
no hardware to match on, so nothing else would autoload them, and the package
exists to make the experimental paths usable.

A load can fail, most often because Secure Boot is enabled and the DKMS-built
modules are unsigned with no enrolled MOK. That never fails the install; check
`dmesg` and `systemctl status systemd-modules-load` for what happened, and sign
the modules or disable Secure Boot to proceed.

To stop the modules loading on boot, mask the file:

```bash
sudo ln -s /dev/null /etc/modules-load.d/upcie-experimental.conf
```

They can still be loaded by hand with `modprobe dmabuf_import` and
`modprobe iommu_map_pa`.

`experimental/iommu_map_pa.h`
: **Experimental.** Maps an array of physical addresses into the IOMMU domain a
  VFIO-controlled device already uses (`iommu_map_pa_add`/`_del`),
  returning an IOVA base to address that memory through, e.g. from NVMe PRPs.
  Needs the out-of-tree `iommu_map_pa` module, shipped in the same
  `upcie-experimental` DKMS package (see `experimental/iommu_map_pa`). When its
  UAPI header
  `<linux/iommu_map_pa.h>` is absent these helpers compile as stubs returning
  `ENOTSUP` and `UPCIE_HAVE_IOMMU_MAP_PA` is 0, so uPCIe still builds without
  it; the module must also be loaded at runtime for the ioctls to succeed.

## Umbrella

`upcie.h`
: Includes all non-NVMe, non-CUDA components for convenient, all-in-one access.

## NVMe driver components

Enabled by defining `_UPCIE_WITH_NVME` before including the umbrella header.
These form a minimal user-space NVMe driver and are intentionally limited to
basic NVMe over PCIe.

```{note}
The NVMe driver components are deprecated. The NVMe driver is moving into the
upcie backend of xNVMe; uPCIe removes the components once xNVMe contains the
driver. The device server protocol of
[upcie-ipc](https://github.com/safl/upcie-ipc) replaces
`nvme_cplane.h`.
```

`nvme_mmio.h`
: Accessors and structured views for the NVMe controller registers (CAP, VS, CC,
  CSTS, AQA, DB).

`nvme_controller.h`
: The `struct nvme_controller` the driver is built around: the PCIe function
  and its mapped BAR0, the admin queue pair, the queue-identifier bitmap and
  the register values read at open.

`nvme_controller_dmamem_vfio.h`, `nvme_controller_dmamem_uio.h`,
`nvme_controller_dmamem_type1.h`
: Opening and closing a controller with its queues on a `dmamem_heap`, one per
  way of reaching the device: a vfio device file with iommufd, `resource0`
  under `uio_pci_generic` with physical addresses, and a vfio type1 container.
  The first also holds what all three share once BAR0 is mapped: the admin
  queue, `nvme_admin_sync_dmamem()`, and creating and deleting I/O queue pairs.

`nvme_controller_vfio_pci.h`
: The bring-up and shutdown the vfio and uio paths share once they have
  BAR0: acquiring it from a vfio device descriptor, the CC.EN and CSTS.RDY
  enable sequence, and the CC.SHN and CSTS.SHST shutdown sequence that
  every path runs before it clears CC.EN.

`nvme_qpair.h`
: A `struct nvme_qpair` for a submission and completion queue pair: enqueue,
  doorbell update, reaping completions and synchronous submission. Its memory
  comes from `nvme_qpair_dmamem_init()`.

`nvme_command.h`
: The NVMe command format and helpers for initializing common admin and I/O
  commands.

`nvme_request.h`
: A `struct nvme_request` tracking the lifecycle of a single command, and the
  PRP builders that describe a payload in a `dmamem` to the controller.

`nvme_qid.h`
: An abstraction for queue identifiers, tracking queue type, index, and role.
