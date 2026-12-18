project('upcie', 'c',
  version: '0.13.1',
  license: 'BSD-3-Clause',
  meson_version: '>=0.61',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'buildtype=release',
  ],
)

fs = import('fs')

conf_data = configuration_data()
if get_option('debug-logging').enabled()
  conf_data.set('UPCIE_DEBUG_ENABLED', true)
elif get_option('debug-logging').disabled()
  conf_data.set('UPCIE_DEBUG_ENABLED', false)
else
  conf_data.set('UPCIE_DEBUG_ENABLED', get_option('buildtype') == 'debug')
endif

conf = configure_file(
  configuration : conf_data,
  output : 'upcie_config.h'
)
add_project_arguments(['-include', 'upcie_config.h'], language: 'c')

# For other Meson projects: dependency('upcie') finds this one when it is a
# wrap or subproject, and an installed uPCIe through upcie.pc otherwise. The
# variable 'includedir' names the headers' directory either way, for a project
# that runs a compiler of its own on them
upcie_dep = declare_dependency(
  include_directories: include_directories('include'),
  variables: {'includedir': meson.current_source_dir() / 'include'},
)
meson.override_dependency('upcie', upcie_dep)

# A parent project that takes uPCIe as a subproject only to build against it
# sets skip-install=true, so nothing of uPCIe lands in its prefix
if not get_option('skip-install')
  install_headers(
    [
      'include/upcie/barriers.h',
      'include/upcie/bitfield.h',
      'include/upcie/debug.h',
      'include/upcie/cudamem_config.h',
      'include/upcie/cudamem_dma.h',
      'include/upcie/cudamem_heap.h',
      'include/upcie/cudamem_mapping.h',
      'include/upcie/dmabuf.h',
      'include/upcie/dmamem.h',
      'include/upcie/dmamem_cuda.h',
      'include/upcie/dmamem_dmabuf.h',
      'include/upcie/dmamem_dmabuf_registry.h',
      'include/upcie/dmamem_udmabuf.h',
      'include/upcie/dmamem_heap.h',
      'include/upcie/dmamem_hip.h',
      'include/upcie/dmamem_hostmem.h',
      'include/upcie/dmamem_iommu_map_pa.h',
      'include/upcie/dmamem_memfd.h',
      'include/upcie/dmamem_registry.h',
      'include/upcie/dmamem_vaddr.h',
      'include/upcie/hostmem_config.h',
      'include/upcie/hostmem_dma.h',
      'include/upcie/hostmem.h',
      'include/upcie/hostmem_heap.h',
      'include/upcie/hostmem_hugepage.h',
      'include/upcie/hostmem_hugepage_vaheap.h',
      'include/upcie/iommufd.h',
      'include/upcie/vfio_cdev.h',
      'include/upcie/mmio.h',
      'include/upcie/hipmem_config.h',
      'include/upcie/hipmem_dma.h',
      'include/upcie/hipmem_heap.h',
      'include/upcie/pci.h',
      'include/upcie/upcie.h',
      'include/upcie/upcie_cuda.h',
      'include/upcie/upcie_heap.h',
      'include/upcie/upcie_hip.h',
      'include/upcie/upcie_mem.h',
      'include/upcie/upcie_hotplug.h',
      'include/upcie/upcie_versions.h',
      'include/upcie/vfioctl.h',
      'include/upcie/upcie_device.h',
      'include/upcie/upcie_aspace.h',
    ],
    subdir: 'upcie'
  )

  # Separate call: install_headers() flattens its file list into one subdir, so
  # headers that must land in upcie/experimental/ cannot ride along with the list
  # above. upcie.h includes these, so leaving them out breaks every installed
  # consumer.
  install_headers(
    [
      'include/upcie/experimental/dmabuf_import.h',
      'include/upcie/experimental/iommu_map_pa.h',
    ],
    subdir: 'upcie/experimental'
  )

  # Same reason as above: install_headers() flattens, so the nvme/ headers need
  # their own call to keep the subdirectory that upcie.h includes them by.
  install_headers(
    [
      'include/upcie/nvme/nvme_command.h',
      'include/upcie/nvme/nvme_controller.h',
      'include/upcie/nvme/nvme_cplane.h',
      'include/upcie/nvme/nvme_controller_dmamem_type1.h',
      'include/upcie/nvme/nvme_controller_dmamem_uio.h',
      'include/upcie/nvme/nvme_controller_dmamem_vfio.h',
      'include/upcie/nvme/nvme_controller_vfio_pci.h',
      'include/upcie/nvme/nvme_controller_cuda.h',
      'include/upcie/nvme/nvme_mmio.h',
      'include/upcie/nvme/nvme_qid.h',
      'include/upcie/nvme/nvme_qpair.h',
      'include/upcie/nvme/nvme_qpair_cuda.h',
      'include/upcie/nvme/nvme_request.h',
    ],
    subdir: 'upcie/nvme'
  )

  import('pkgconfig').generate(
    name: 'upcie',
    description: 'User-space PCIe device interaction, header-only',
    url: 'https://github.com/safl/upcie',
    variables: [
      'libexecdir=' + ('${prefix}' / get_option('libexecdir') / 'upcie'),
      'extensiondir=' + ('${prefix}' / get_option('datadir') / 'upcie' / 'extensions'),
    ],
  )
endif

# A project taking uPCIe through a wrap gets the dependency, not the example
# and the tests
if not meson.is_subproject()
  subdir('example')
  subdir('tests')
  subdir('tools')
endif
