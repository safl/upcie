test_sources = files(
  'test_vfioctl.c',
  'test_vfio_map_region_at.c',
  'test_hostmem_shared.c',
  'test_hostmem_heap.c',
  'test_hostmem_dma.c',
  'test_pci_bars.c',
  'test_pci_bar_resize.c',
  'test_vfio_bus_master.c',
  'test_pci_scan.c',
  'test_hostmem_dmabuf.c',
  'test_hostmem_nvme_readwrite.c',
  'test_hostmem_nvme_read_offset.c',
  'test_dmamem_memfd.c',
  'test_dmamem_memfd_pages.c',
  'test_dmamem_dmabuf_unmapped.c',
  'test_dmamem_memfd_unmapped.c',
  'test_dmamem_udmabuf.c',
  'test_dmamem_vaddr.c',
  'test_dmamem_nvme_identify.c',
  'test_dmamem_nvme_cq_iova.c',
  'test_dmamem_nvme_qdepth.c',
  'test_dmamem_nvme_nqueues.c',
  'test_dmamem_dmabuf_registry.c',
  'test_dmamem_vfio_bar.c',
  'test_dmamem_nvme_vram.c',
  'test_dmamem_hostmem_registry.c',
  'test_dmamem_heap.c',
  'test_dmamem_registry.c',
  'test_nvme_qid.c',
  'test_dmamem_shared_hostmem.c',
  'test_nvme_controller_rebuild.c',
  'test_nvme_cplane.c',
  'test_nvme_cplane_msg.c',
  'test_upcie_ring.c',
  'test_upcie_ring_alone.c',
  'test_upcie_mem.c',
  'test_dmamem_iommu_map_pa_unwind.c',
  'test_nvme_fatal.c',
  'test_upcie_device.c',
)

incdir = include_directories('../include')

# Tests that need no device, no hugepages and no elevated privilege, so they
# can run anywhere 'meson test' runs. Everything else here is a program to be
# pointed at hardware, driven by the tasks under cijoe/.
hwfree_tests = [
  'test_dmamem_heap',
  'test_dmamem_registry',
  'test_nvme_qid',
  'test_nvme_cplane_msg',
  'test_dmamem_dmabuf_registry',
  'test_upcie_ring',
  'test_upcie_ring_alone',
  'test_upcie_mem',
  'test_dmamem_iommu_map_pa_unwind',
  'test_nvme_fatal',
  'test_upcie_device',
]

foreach src : test_sources
  bin_name = fs.stem(src)
  exe = executable(
    bin_name,
    src,
    include_directories: incdir,
    install: true,
  )
  if hwfree_tests.contains(bin_name)
    test(bin_name, exe)
  endif
endforeach

# Pure host-memory tests needing threads
thread_test_sources = files(
  'test_nvme_admin_timeout.c',
  'test_nvme_shutdown.c',
)
foreach src : thread_test_sources
  exe = executable(
    fs.stem(src),
    src,
    include_directories: incdir,
    dependencies: dependency('threads'),
    install: true,
  )
  test(fs.stem(src), exe)
endforeach

# upcie_ring.h as OpenCL C, as a GPU kernel includes it
clang = find_program('clang', required: false)
if clang.found()
  foreach std : ['CL1.2', 'CL3.0']
    test(
      'test_upcie_ring_opencl_' + std.replace('.', ''),
      clang,
      args: [
        '-x', 'cl', '-cl-std=' + std, '-fsyntax-only', '-Werror',
        '-I', meson.project_source_root() / 'include',
        meson.current_source_dir() / 'test_upcie_ring.cl',
      ],
    )
  endforeach
endif
