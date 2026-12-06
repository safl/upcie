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
  'test_dmamem_vfio_bar.c',
  'test_dmamem_nvme_vram.c',
  'test_dmamem_hostmem_registry.c',
  'test_dmamem_heap.c',
  'test_dmamem_registry.c',
  'test_nvme_qid.c',
  'test_nvme_mmio_doorbell.c',
  'test_nvme_mmio_cc.c',
  'test_dmamem_shared_hostmem.c',
  'test_nvme_controller_rebuild.c',
  'test_nvme_cplane.c',
  'test_nvme_cplane_msg.c',
  'test_upcie_ipc.c',
  'test_upcie_ring.c',
  'test_upcie_ring_alone.c',
  'test_upcie_mem.c',
  'test_upcie_ipc_mem.c',
  'test_upcie_server_nvme.c',
  'test_dmamem_iommu_map_pa_unwind.c',
  'test_nvme_fatal.c',
  'test_nvme_server.c',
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
  'test_nvme_qid',
  'test_nvme_mmio_doorbell',
  'test_nvme_mmio_cc',
  'test_nvme_cplane_msg',
  'test_upcie_ipc',
  'test_upcie_ring',
  'test_upcie_ring_alone',
  'test_upcie_mem',
  'test_upcie_ipc_mem',
  'test_dmamem_iommu_map_pa_unwind',
  'test_nvme_fatal',
  'test_nvme_server',
  'test_upcie_device',
  'test_upcie_aspace',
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
  'test_nvme_admin_timeout.c',
  'test_upcie_channel.c',
  'test_upcie_server.c',
  'test_upcie_ipc_conform.c',
  'test_nvme_shutdown.c',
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

# The headers against musl, as oXIO builds them with zig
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
  endforeach
endif
