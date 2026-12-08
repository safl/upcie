test_sources = files(
  'test_vfioctl.c',
  'test_upcie_hotplug.c',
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
  'test_dmamem_memfd.c',
  'test_dmamem_memfd_pages.c',
  'test_dmamem_dmabuf_unmapped.c',
  'test_dmamem_memfd_unmapped.c',
  'test_dmamem_udmabuf.c',
  'test_dmamem_vaddr.c',
  'test_dmamem_nvme_identify.c',
  'test_dmamem_dmabuf_registry_nvme.c',
  'test_dmamem_dmabuf_registry.c',
  'test_dmamem_vfio_bar.c',
  'test_dmamem_nvme_vram.c',
  'test_dmamem_hostmem_registry.c',
  'test_dmamem_heap.c',
  'test_dmamem_registry.c',
  'test_dmamem_shared_hostmem.c',
  'test_upcie_ipc.c',
  'test_upcie_ring.c',
  'test_upcie_ring_alone.c',
  'test_upcie_mem.c',
  'test_upcie_ipc_mem.c',
  'test_upcie_server_nvme.c',
  'test_dmamem_iommu_map_pa_unwind.c',
  'test_upcie_device.c',
  'test_upcie_aspace.c',
)

incdir = include_directories('../include')

# Tests that need no device, no hugepages and no elevated privilege, so they
# can run anywhere 'meson test' runs. Everything else here is a program to be
# pointed at hardware, driven by the tasks under cijoe/.
hwfree_tests = [
  'test_dmamem_heap',
  'test_dmamem_registry',
  'test_dmamem_dmabuf_registry',
  'test_upcie_ipc',
  'test_upcie_ring',
  'test_upcie_ring_alone',
  'test_upcie_mem',
  'test_upcie_ipc_mem',
  'test_dmamem_iommu_map_pa_unwind',
  'test_upcie_device',
  'test_upcie_aspace',
  'test_upcie_hotplug',
]

foreach src : test_sources
  bin_name = fs.stem(src)
  exe = executable(
    bin_name,
    src,
    include_directories: incdir,
    dependencies: threads_dep,
    install: true,
  )
  if hwfree_tests.contains(bin_name)
    test(bin_name, exe)
  endif
endforeach

# Pure host-memory tests needing threads
thread_test_sources = files(
  'test_upcie_channel.c',
  'test_upcie_server.c',
  'test_upcie_server_fuzz.c',
  'test_upcie_server_hotplug.c',
  'test_upcie_server_listen.c',
  'test_upcie_server_report.c',
  'test_upcie_server_status.c',
  'test_upcie_ipc_conform.c',
)
foreach src : thread_test_sources
  exe = executable(
    fs.stem(src),
    src,
    include_directories: incdir,
    dependencies: threads_dep,
    install: true,
  )
  test(fs.stem(src), exe)
endforeach

# The headers against musl, built with zig
zig = find_program('zig', required: false)
if zig.found()
  test(
    'test_musl_headers',
    zig,
    args: [
      'cc', '-target', 'x86_64-linux-musl', '-Wall', '-Wextra', '-Wsign-compare', '-Werror',
      '-c', '-o', meson.current_build_dir() / 'test_musl_headers.o',
      '-I', meson.project_source_root() / 'include',
      '-I', meson.project_build_root() / 'include',
      meson.current_source_dir() / 'test_musl_headers.c',
    ],
  )
endif

# upcie_conform.c at the optimization levels no build type uses, with warnings as
# errors; gcc's object-size warnings in a header depend on what it inlines
cc_cmd = meson.get_compiler('c').cmd_array()
cc_rest = []
foreach arg : cc_cmd
  if arg != cc_cmd[0]
    cc_rest += arg
  endif
endforeach
foreach opt : ['-O1', '-Os', '-Og']
  test(
    'test_upcie_conform_' + opt.substring(1),
    find_program(cc_cmd[0]),
    args: cc_rest + [
      opt, '-std=c11', '-Wall', '-Wextra', '-Werror', '-D_FILE_OFFSET_BITS=64',
      '-include', 'upcie_config.h',
      '-I', meson.project_build_root(),
      '-I', meson.project_source_root() / 'include',
      '-c', '-o', meson.current_build_dir() / 'test_upcie_conform' + opt + '.o',
      meson.project_source_root() / 'tools' / 'upcie_conform.c',
    ],
  )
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
