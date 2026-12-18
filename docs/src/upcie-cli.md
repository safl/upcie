# The uPCIe CLI

`upcie` is the command-line tool of uPCIe. It reports what a user-space
driver on uPCIe depends on and times uPCIe's primitives. Meson builds it
from `tools/`, and `meson install` installs it.

Bare `upcie` prints the overview:

```text
Usage: upcie <command> [<args>]
       upcie <option>

Inspect and measure what a user-space driver on uPCIe depends on

Measure:
  upcie perf               Time IOMMU mappings, heaps and address lookups

Set up the host:
  upcie env                Report what a user-space driver on uPCIe depends on

Groups, run one to list its commands:
  upcie test               Run an installed test program, or list them

Options:
  --help                   Print this overview
  --version                Print the version of upcie
  --exec-path              Print the directories searched for 'upcie-<name>' programs
  --list-cmds[=test]       Print the commands, or the test programs, one per line

See 'upcie <command> --help' for the usage of a command
```

`upcie <command> --help` prints the usage of a command. A program named
`upcie-<name>` in the directory that `upcie --exec-path` prints runs as
`upcie <name>`. `upcie` runs such a program only when the program and every
directory above it belong to root or to the user running `upcie`, only
those users and their own groups can write them, and none of them has an
access ACL. A directory above the one holding the program may be writable by
others when it is sticky, as `/tmp` is. When `upcie` runs as root, the user
and the group that `SUDO_UID` and `SUDO_GID` name count as the user running
it and their group, so `sudo upcie <name>` runs a program of the user who ran
`sudo`. Where `/usr/local` is writable by the group `staff`, as on some
Debian systems, `upcie` runs no program installed under it; install under
`/usr`, or remove the group's write permission from `/usr/local`.

`upcie.pc` names that directory as the variable `libexecdir`, and the
directory of the `<name>.extension` files, which place a program's command in
a section of the overview, as `extensiondir`. `upcie` reads such a file only
when it is a regular file that passes the checks of a program. Another
project installs its programs there, as upcie-ipc does with `upcie conform`:

```sh
pkg-config --variable=libexecdir upcie
pkg-config --variable=extensiondir upcie
```

## upcie env

`upcie env` prints, as YAML, the items a user-space driver depends on: the
IOMMU groups and their types, the IOMMU settings on the kernel command line,
iommufd, vfio and its no-IOMMU mode, udmabuf, the kernel modules uPCIe uses,
the hugepage pools and hugetlbfs mounts, and the memlock limit. Each missing
item has a `hint` saying how to provide it. `upcie env` reads sysfs, procfs
and `/dev` only, needs no privileges, and exits with status 0 whatever it
finds. Run it first when another command fails. On a machine without an
IOMMU or hugepages, the output starts:

```text
$ upcie env
upcie_env:
  kernel: '6.6.87.2-microsoft-standard-WSL2'
  uid: 1000
  iommu:
    groups: 0
    types: {}
    cmdline: []
    hint: 'no IOMMU groups: enable the IOMMU in the firmware and with intel_iommu=on or amd_iommu=on; without it only uio_pci_generic, or vfio in no-IOMMU mode, serves a device'
  iommufd:
    path: '/dev/iommu'
    present: false
    hint: 'load iommufd: modprobe iommufd; a kernel built without CONFIG_IOMMUFD serves vfio through its type1 container'
  ...
  modules:
    vfio_pci:
      available: true
      loaded: false
      hint: 'modprobe vfio-pci'
  ...
  hugepages:
    pools:
      - {size_kib: 1048576, node: 0, total: 0, free: 0}
      - {size_kib: 2048, node: 0, total: 0, free: 0}
    hint: 'no hugepages are reserved: write a count to /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages'
  ...
```

## upcie perf

`upcie perf [<bdf>]` times uPCIe's primitives and prints the timings as YAML:

* mapping and unmapping host memory in an iommufd IOAS (`iommufd`) and in a
  type1 container (`type1`);
* `IOMMU_IOAS_MAP_FILE` of four sources (`map-file`): a memfd (`memfd`), a
  memfd of 2 MiB hugepages (`memfd-2MiB`), a udmabuf dma-buf of a memfd
  (`udmabuf`), and a dma-buf of the function's BAR0 (`vfio-bar0`);
* `hostmem_heap_init()` and `hostmem_dma_malloc()` (`heap`);
* `dmamem_va_to_iova()` for each kind of memory (`lookup`).

The `iommufd`, `type1` and `map-file` sections need a PCIe function on
`vfio-pci`, given as `<bdf>`, attached to the address space so that the IOMMU
page tables are written; without one they are skipped. `--section` selects
sections, `--max-size` the largest mapping and heap, and `--reps` the number
of repetitions. The exit status is 1 when a section named by `--section`
produced no timing, or when `<bdf>` is given and no mapping section produced
one. Without a device or hugepages, the lookup of a memfd is
the one timing:

```text
$ upcie perf --section lookup --reps 3 --max-size 8M
upcie_perf:
  version: '0.13.1'
  device: ~
  reps: 3
  max_size: 8388608
  lookup:
    rows:
      - {kind: memfd, size: 8388608, lookups: 4194304, lookup_median_ps: 372, lookup_min_ps: 365}
      - {kind: vaddr, error: 'iommufd_open(): No such file or directory'}
      - {kind: hostmem-lut, error: 'hostmem_hugepage_alloc(): Cannot allocate memory'}
```

With `<bdf>` given, run as root or with the device's vfio files accessible
and the memlock limit raised, the mapping sections print one row per size and
page size.

## upcie test

`upcie test` lists the installed test programs, named `upcie-test-<name>`,
and `upcie test <name>` runs one with the arguments that follow. `meson
install` installs each of uPCIe's tests as `test_<name>` in the `bin`
directory and links it into the exec path as `upcie-test-<name>`.
