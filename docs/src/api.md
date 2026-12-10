# API reference

The reference below is generated directly from the header doc-comments with
Doxygen and Breathe. For a narrative overview of what each header is for, see
{doc}`libraries`.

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

## PCI and VFIO

### pci.h

```{doxygenfile} upcie/pci.h
```

### vfioctl.h

```{doxygenfile} upcie/vfioctl.h
```

## Host memory

### hostmem_hugepage.h

```{doxygenfile} upcie/hostmem_hugepage.h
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

## NVMe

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
