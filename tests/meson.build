# 'upcie test <name>' runs upcie-test-<name> from the libexec directory of the
# uPCIe CLI, so each installed test is linked there by that name too
upcie_test_execdir = get_option('libexecdir') / 'upcie'

test_sources = files(
  'test_vfioctl.c',
  'test_upcie_hotplug.c',
  'test_vfio_map_region_at.c',
  'test_hostmem_shared.c',
  'test_hostmem_heap.c',
  'test_hostmem_config.c',
  'test_hostmem_dma.c',
  'test_pci_bars.c',
  'test_pci_bar_resize.c',
  'test_pci_bar_resize_args.c',
  'test_vfio_bus_master.c',
  'test_pci_scan.c',
  'test_pci_scan_enomem.c',
  'test_pci_scan_skip.c',
  'test_hostmem_dmabuf.c',
  'test_hostmem_nvme_readwrite.c',
  'test_hostmem_nvme_read_offset.c',
  'test_dmamem_memfd.c',
  'test_dmamem_memfd_pages.c',
  'test_dmamem_hostmem_iommufd.c',
  'test_dmamem_dmabuf_unmapped.c',
  'test_dmamem_memfd_unmapped.c',
  'test_dmamem_udmabuf.c',
  'test_dmamem_vaddr.c',
  'test_dmamem_nvme_identify.c',
  'test_dmamem_nvme_cq_iova.c',
  'test_dmamem_nvme_qdepth.c',
  'test_dmamem_nvme_nqueues.c',
  'test_dmamem_dmabuf_registry_nvme.c',
  'test_dmamem_dmabuf_registry.c',
  'test_dmamem_vfio_bar.c',
  'test_dmamem_nvme_vram.c',
  'test_dmamem_hostmem_registry.c',
  'test_dmamem_heap.c',
  'test_upcie_heap.c',
  'test_dmamem_registry.c',
  'test_nvme_qid.c',
  'test_dmamem_shared_hostmem.c',
  'test_nvme_controller_rebuild.c',
  'test_nvme_cplane.c',
  'test_nvme_cplane_msg.c',
  'test_upcie_mem.c',
  'test_dmamem_iommu_map_pa_unwind.c',
  'test_nvme_fatal.c',
  'test_hostmem_hugepage_free.c',
  'test_hostmem_hugepage_hugetlbfs.c',
  'test_hostmem_pagemap.c',
  'test_hostmem_hugepage_vaheap.c',
  'test_vfio_open.c',
  'test_debug_errno.c',
  'test_dmamem_heap_enomem.c',
  'test_upcie_device.c',
  'test_upcie_aspace.c',
  'test_upcie_aspace_nvme.c',
)

incdir = include_directories('../include')

# Tests that need no device, no hugepages and no elevated privilege, so they
# can run anywhere 'meson test' runs. Everything else here is a program to be
# pointed at hardware, driven by the tasks under cijoe/.
hwfree_tests = [
  'test_dmamem_heap',
  'test_upcie_heap',
  'test_hostmem_config',
  'test_dmamem_registry',
  'test_nvme_qid',
  'test_nvme_cplane_msg',
  'test_dmamem_dmabuf_registry',
  'test_upcie_mem',
  'test_dmamem_iommu_map_pa_unwind',
  'test_nvme_fatal',
  'test_hostmem_hugepage_free',
  'test_hostmem_hugepage_hugetlbfs',
  'test_hostmem_pagemap',
  'test_hostmem_hugepage_vaheap',
  'test_pci_scan_enomem',
  'test_pci_scan_skip',
  'test_vfio_open',
  'test_debug_errno',
  'test_dmamem_heap_enomem',
  'test_upcie_device',
  'test_upcie_aspace',
  'test_upcie_hotplug',
  'test_dmamem_memfd_unmapped',
  'test_dmamem_udmabuf',
  'test_vfio_map_region_at',
  'test_pci_bar_resize_args',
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

    # Again with NDEBUG, as zig cc defines it from -O1 up and -Db_ndebug=true does
    test(
      bin_name + '_ndebug',
      executable(
        bin_name + '_ndebug',
        src,
        include_directories: incdir,
        c_args: ['-DNDEBUG'],
      ),
    )
  endif
  install_symlink(
    'upcie-test-' + bin_name.substring(5),
    pointing_to: get_option('prefix') / get_option('bindir') / bin_name,
    install_dir: upcie_test_execdir,
  )
endforeach

# A consumer that includes a libc header before uPCIe's, without _GNU_SOURCE
test(
  'test_libc_header_first',
  executable(
    'test_libc_header_first',
    'test_libc_header_first.c',
    include_directories: incdir,
    override_options: ['c_std=gnu11'],
  ),
)

# A consumer that calls pci_addr_to_text() in a debug build, whatever the buildtype
test(
  'test_pci_addr',
  executable(
    'test_pci_addr',
    'test_pci_addr.c',
    include_directories: incdir,
    c_args: ['-O0', '-Werror=format-truncation'],
  ),
)

# Consumers that include the headers one by one, with the include list of a v0.13.1 consumer
foreach name : [
  'test_include_dmamem_heap',
  'test_include_dmamem_memfd',
  'test_include_hostmem_hugepage_vaheap',
  'test_include_pci',
]
  test(
    name,
    executable(
      name,
      name + '.c',
      include_directories: incdir,
    ),
  )
endforeach

# Every header has an entry in the API reference
test(
  'test_docs_api',
  find_program('sh'),
  args: [files('test_docs_api.sh'), meson.project_source_root()],
)

# Pure host-memory tests needing threads
thread_test_sources = files(
  'test_nvme_admin_timeout.c',
  'test_nvme_shutdown.c',
)
foreach src : thread_test_sources
  bin_name = fs.stem(src)
  exe = executable(
    bin_name,
    src,
    include_directories: incdir,
    dependencies: dependency('threads'),
    install: true,
  )
  test(bin_name, exe)
  test(
    bin_name + '_ndebug',
    executable(
      bin_name + '_ndebug',
      src,
      include_directories: incdir,
      dependencies: dependency('threads'),
      c_args: ['-DNDEBUG'],
    ),
  )
  install_symlink(
    'upcie-test-' + bin_name.substring(5),
    pointing_to: get_option('prefix') / get_option('bindir') / bin_name,
    install_dir: upcie_test_execdir,
  )
endforeach

# Tests depending on linking with CUDA
cutest_sources = files(
  'test_cudamem_heap.c',
  'test_cudamem_dmabuf.c',
  'test_cudamem_mapping.c',
  'test_cudamem_nvme_readwrite.c',
  'test_dmamem_cuda_registry_suballoc.c',
  'test_dmamem_cuda_iommu_map_pa_nvme_readwrite.c',
)

# Tests depending on linking with CUDA and compiled CUDA kernels
cuda_kernel_test_sources = files(
  'test_cuda_nvme_readwrite.c',
)

cuda_dep = dependency(
  'cuda', modules: ['cuda', 'cudart'],
  required: false,
)

if cuda_dep.found()
  nvcc = find_program('nvcc')

  foreach src : cutest_sources
    bin_name = fs.stem(src)
    exe = executable(
      bin_name,
      src,
      include_directories: incdir,
      dependencies: [cuda_dep],
      install: true,
    )
    install_symlink(
      'upcie-test-' + bin_name.substring(5),
      pointing_to: get_option('prefix') / get_option('bindir') / bin_name,
      install_dir: upcie_test_execdir,
    )
  endforeach

  nvme_cuda_kernels_obj = custom_target(
    'nvme_cuda_kernels_obj',
    input: files('nvme_cuda_kernels.cu'),
    depend_files: files('../include/upcie/nvme/nvme_qpair_cuda.h',
                        '../include/upcie/nvme/nvme_command.h'),
    output: 'nvme_cuda_kernels.o',
    command: [
      nvcc, '-c', '-arch=' + get_option('cuda-arch'),
      '-I', meson.project_source_root() / 'include',
      '-include', meson.project_build_root() / 'upcie_config.h',
      '@INPUT@', '-o', '@OUTPUT@',
    ],
  )

  foreach src : cuda_kernel_test_sources
    bin_name = fs.stem(src)
    executable(
      bin_name,
      [src, nvme_cuda_kernels_obj],
      include_directories: incdir,
      dependencies: [cuda_dep],
      # nvcc emits a C++ static-init guard in the kernel object (CUDA 13), so
      # link libstdc++ for __cxa_guard_acquire/release in this C target.
      link_args: ['-lstdc++'],
      install: true,
    )
    install_symlink(
      'upcie-test-' + bin_name.substring(5),
      pointing_to: get_option('prefix') / get_option('bindir') / bin_name,
      install_dir: upcie_test_execdir,
    )
  endforeach
endif

# Tests depending on linking with ROCm (HIP host API + HSA runtime)
hiptest_sources = files(
  'test_hipmem_producer.c',
  'test_hipmem_nvme_readwrite.c',
  'test_dmamem_hip_iommu_map_pa_nvme_readwrite.c',
)

cc = meson.get_compiler('c')
hip_lib = cc.find_library('amdhip64', required: false)
hip_hdr = cc.has_header('hip/hip_runtime_api.h', args: '-D__HIP_PLATFORM_AMD__')

hsa_lib = cc.find_library(
  'hsa-runtime64',
  has_headers: ['hsa/hsa_ext_amd.h'],
  required: hip_lib.found() and hip_hdr,
)
hip_deps = [hip_lib, hsa_lib]
hip_cargs = ['-D__HIP_PLATFORM_AMD__']

if hip_lib.found() and hip_hdr
  foreach src : hiptest_sources
    bin_name = fs.stem(src)
    executable(
      bin_name,
      src,
      include_directories: incdir,
      dependencies: hip_deps,
      c_args: hip_cargs,
      install: true,
    )
    install_symlink(
      'upcie-test-' + bin_name.substring(5),
      pointing_to: get_option('prefix') / get_option('bindir') / bin_name,
      install_dir: upcie_test_execdir,
    )
  endforeach
endif

# The headers against musl, built with zig, without and with the NVMe extension
zig = find_program('zig', required: false)
if zig.found()
  foreach variant : [['test_musl_headers', []], ['test_musl_headers_nvme', ['-D_UPCIE_WITH_NVME']]]
    test(
      variant[0],
      zig,
      args: [
        'cc', '-target', 'x86_64-linux-musl', '-Wall', '-Wextra', '-Wsign-compare', '-Werror',
        '-c', '-o', meson.current_build_dir() / variant[0] + '.o',
        '-I', meson.project_source_root() / 'include',
      ] + variant[1] + [
        meson.current_source_dir() / 'test_musl_headers.c',
      ],
    )
  endforeach
endif
