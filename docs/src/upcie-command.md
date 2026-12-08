# The upcie command

`upcie` is the command-line tool of uPCIe. It reports what a user-space
driver on uPCIe depends on, times uPCIe's primitives, and checks a device
server against the [device server protocol](upcie_ipc.md). Meson builds it
from `tools/`, and `meson install` installs it.

Bare `upcie` prints the overview:

```text
Usage: upcie <command> [<args>]
       upcie <option>

Inspect and change what a user-space driver on uPCIe depends on

Measure:
  upcie perf               Time IOMMU mappings, heaps and address lookups

Set up the host:
  upcie env                Report what a user-space driver on uPCIe depends on

Serve devices:
  upcie conform            Check a device server against the protocol

Groups, run one to list its commands:
  upcie test               Run an installed test program, or list them
```

`upcie <command> --help` prints the usage of a command. A program named
`upcie-<name>` in the directory that `upcie --exec-path` prints runs as
`upcie <name>`. `upcie` runs such a program only when the program and every
directory above it belong to root or to the user running `upcie`, and only
those users and their own groups can write them. A directory above the one
holding the program may be writable by others when it is sticky, as `/tmp`
is.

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
    hint: 'the kernel has no iommufd (CONFIG_IOMMUFD); vfio serves through its type1 container instead'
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
* `IOMMU_IOAS_MAP_FILE` of a memfd (`map-file`);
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

## upcie conform

`upcie conform <socket>` checks the device server listening at `<socket>`
against the requirements of the protocol that a client can observe, one
connection per check, and prints the outcome in the Test Anything Protocol.
The checks need no device of the server's. The exit status is 0 when the
server passed every check, 1 when it failed one or `upcie` cannot connect,
and 2 on a usage error.

```text
$ upcie conform /run/upcie/server.sock
ok 1 - version
ok 2 - version_as_observer
ok 3 - version_unsupported_major
...
ok 18 - posted_before_version
1..18
```

`upcie conform --list-checks` prints the names of the checks in the order
they run. `--check <name>` runs only the named checks, and
`--expect-fail <name>` marks a check TODO for a server that does not yet
serve what the check needs:

```text
$ upcie conform /run/upcie/server.sock --check version --check observer
ok 1 - version
ok 2 - observer
1..2
```

## upcie test

`upcie test` lists the installed test programs, named `upcie-test-<name>`,
and `upcie test <name>` runs one with the arguments that follow.
