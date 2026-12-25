# API reference

The reference below is generated directly from the header doc-comments with
Doxygen and Breathe. For a narrative overview of what each header is for, see
{doc}`libraries`.

## Umbrella

### upcie.h

```{doxygenfile} upcie/upcie.h
```

## Primitives

### bitfield.h

```{doxygenfile} upcie/bitfield.h
```

### barriers.h

```{doxygenfile} upcie/barriers.h
```

### mmio.h

```{doxygenfile} upcie/mmio.h
```

### upcie_versions.h

```{doxygenfile} upcie/upcie_versions.h
```

### upcie_heap.h

```{doxygenfile} upcie/upcie_heap.h
```

### debug.h

```{doxygenfile} upcie/debug.h
```

## PCI and VFIO

### pci.h

```{doxygenfile} upcie/pci.h
```

### vfioctl.h

```{doxygenfile} upcie/vfioctl.h
```

### vfio_cdev.h

```{doxygenfile} upcie/vfio_cdev.h
```

### iommufd.h

```{doxygenfile} upcie/iommufd.h
```

## Host memory

### hostmem.h

```{doxygenfile} upcie/hostmem.h
```

### hostmem_config.h

```{doxygenfile} upcie/hostmem_config.h
```

### hostmem_hugepage.h

```{doxygenfile} upcie/hostmem_hugepage.h
```

### hostmem_hugepage_vaheap.h

```{doxygenfile} upcie/hostmem_hugepage_vaheap.h
```

### hostmem_heap.h

```{doxygenfile} upcie/hostmem_heap.h
```

### hostmem_dma.h

```{doxygenfile} upcie/hostmem_dma.h
```

### dmamem_hostmem.h

```{doxygenfile} upcie/dmamem_hostmem.h
```

## dma-buf

### dmabuf.h

```{doxygenfile} upcie/dmabuf.h
```

## DMA memory

### dmamem.h

```{doxygenfile} upcie/dmamem.h
```

### dmamem_registry.h

```{doxygenfile} upcie/dmamem_registry.h
```

### dmamem_dmabuf_registry.h

```{doxygenfile} upcie/dmamem_dmabuf_registry.h
```

### dmamem_heap.h

```{doxygenfile} upcie/dmamem_heap.h
```

### dmamem_memfd.h

```{doxygenfile} upcie/dmamem_memfd.h
```

### dmamem_udmabuf.h

```{doxygenfile} upcie/dmamem_udmabuf.h
```

### dmamem_dmabuf.h

```{doxygenfile} upcie/dmamem_dmabuf.h
```

### dmamem_vaddr.h

```{doxygenfile} upcie/dmamem_vaddr.h
```

### dmamem_iommu_map_pa.h

```{doxygenfile} upcie/dmamem_iommu_map_pa.h
```

### upcie_mem.h

```{doxygenfile} upcie/upcie_mem.h
```

## GPU memory

### upcie_cuda.h

```{doxygenfile} upcie/upcie_cuda.h
```

### cudamem_config.h

```{doxygenfile} upcie/cudamem_config.h
```

### cudamem_heap.h

```{doxygenfile} upcie/cudamem_heap.h
```

### cudamem_dma.h

```{doxygenfile} upcie/cudamem_dma.h
```

### dmamem_cuda.h

```{doxygenfile} upcie/dmamem_cuda.h
```

### upcie_hip.h

```{doxygenfile} upcie/upcie_hip.h
```

### hipmem_config.h

```{doxygenfile} upcie/hipmem_config.h
```

### hipmem_heap.h

```{doxygenfile} upcie/hipmem_heap.h
```

### hipmem_dma.h

```{doxygenfile} upcie/hipmem_dma.h
```

### dmamem_hip.h

```{doxygenfile} upcie/dmamem_hip.h
```

## Devices

### upcie_device.h

```{doxygenfile} upcie/upcie_device.h
```

### upcie_aspace.h

```{doxygenfile} upcie/upcie_aspace.h
```

### upcie_hotplug.h

```{doxygenfile} upcie/upcie_hotplug.h
```

## NVMe

The NVMe headers are deprecated and will be removed from uPCIe in a later
release; see {doc}`libraries`.

### nvme_controller.h

```{doxygenfile} upcie/nvme/nvme_controller.h
```

### nvme_qpair.h

```{doxygenfile} upcie/nvme/nvme_qpair.h
```

### nvme_command.h

```{doxygenfile} upcie/nvme/nvme_command.h
```

### nvme_request.h

```{doxygenfile} upcie/nvme/nvme_request.h
```

### nvme_cplane.h

```{doxygenfile} upcie/nvme/nvme_cplane.h
```

## Experimental modules

These headers wrap the UAPI of the out-of-tree kernel modules under
`experimental/`. Where a module's UAPI header is not installed, the functions
are stubs that return -ENOTSUP; the reference documents the functions as they
are compiled with the UAPI header.

### dmabuf_import.h

```{doxygenfile} upcie/experimental/dmabuf_import.h
```

### iommu_map_pa.h

```{doxygenfile} upcie/experimental/iommu_map_pa.h
```
