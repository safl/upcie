# The uPCIe CLI

`upcie` is the command-line tool of uPCIe. `upcie env` reports what a
user-space driver on uPCIe depends on, and `upcie perf` times uPCIe's
primitives. Meson builds `upcie` from `tools/`, and `meson install` installs
`upcie`.

`upcie` without arguments prints the overview:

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
directory on its path are owned by root or by the user running `upcie`, only
those users and their own groups can write them, and none of them has an
access ACL. A sticky directory above the directory that contains the program,
such as `/tmp`, is checked only for its owner and its file system, and a
symbolic link only for its owner. The directories of each symbolic link that
the kernel follows when it resolves the path of the program are checked as the
directories of the program are. `upcie` runs no program on a FUSE file system,
since a FUSE server reports the owner and permissions of its files. Only POSIX
access ACLs are checked: write permission that an NFSv4 ACL grants to a user
passes the checks. When `upcie` runs as root, a program owned by the user in
`SUDO_UID`, or writable by the group in `SUDO_GID`, also passes the checks, so
`sudo upcie <name>` runs a program of the user who ran `sudo`.

The checks pass when the user's primary group has write permission, so that
`upcie` runs the programs of a build tree created under umask 002. Where other
users are members of that group, as with a shared group `users`, each of them
can replace a program that `upcie`, or `sudo upcie`, then runs. On such a
system, remove the group's write permission from the program and from the
directories on its path.

Where `/usr/local` is writable by the group `staff`, as on a Debian system
with the file `/etc/staff-group-for-usr-local`, `upcie` runs no program
installed under `/usr/local`; install under `/usr`, or remove the group's
write permission from `/usr/local`.

`upcie.pc` sets the variable `libexecdir` to the directory that
`upcie --exec-path` prints, and the variable `extensiondir` to the directory
of the `<name>.extension` files. The `<name>.extension` file of a program
names the section of the overview that lists the program's command. `upcie`
reads such a file only when the file is a regular file and passes the checks
that `upcie` applies to a program. Another project installs its programs and
`<name>.extension` files in these directories, as upcie-ipc does for
`upcie conform`. pkg-config prints the two directories:

```sh
pkg-config --variable=libexecdir upcie
pkg-config --variable=extensiondir upcie
```

Two environment variables replace these directories. `UPCIE_EXEC_PATH` is a
list of directories, separated by `:`, that `upcie` searches for programs.
`UPCIE_EXTENSION_DIR` is the directory of the `<name>.extension` files. The
checks also apply to the programs and files in the directories that the
variables name.

## upcie env

`upcie env` prints, as YAML, the items a user-space driver depends on: the
IOMMU groups and their types, the IOMMU settings on the kernel command line,
iommufd, vfio and its no-IOMMU mode, udmabuf, the kernel modules uPCIe uses,
the hugepage pools and hugetlbfs mounts, and the memlock limit. Each missing
item has a `hint` saying how to provide it. A value that `upcie env` cannot
read is `null` and has no `hint`. `upcie env` reads sysfs, procfs, `/dev`, and
`modules.dep` and `modules.builtin` in `/lib/modules/<release>`. `upcie env`
needs no privileges, and exits with status 0 whether or not items are missing.
Run `upcie env` first when another command fails. On a machine without an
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
    hint: 'no IOMMU groups: enable the IOMMU in the firmware and with intel_iommu=on or amd_iommu=on; without an IOMMU, a device can be used only through uio_pci_generic or through vfio in no-IOMMU mode'
  iommufd:
    path: '/dev/iommu'
    present: false
    hint: 'load iommufd: modprobe iommufd; on a kernel built without CONFIG_IOMMUFD, uPCIe uses a vfio type1 container'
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

The `iommufd`, `type1` and `map-file` sections need a PCIe function bound to
`vfio-pci`, whose BDF is passed as `<bdf>`. `upcie perf` attaches the function
to the address space so that the kernel writes the IOMMU page tables, and
skips the three sections without `<bdf>`. `--section` selects the sections,
`--max-size` sets the size of the largest mapping and heap, and `--reps` sets
the number of repetitions. The exit status is 1 when no section produced a
timing, when a section named by `--section` produced no timing, or when
`<bdf>` is passed and one or more of the mapping sections were selected and
none of them produced a timing. Without a device or hugepages, the lookup of a
memfd is the only timing:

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
and the memlock limit raised, `iommufd` and `type1` print two rows per page size
and size, one for memory whose pages were faulted in before the map
(`pages: faulted`) and one for memory whose pages were not (`pages: untouched`),
and `map-file` prints one row per source and size.

## upcie test

`upcie test` lists the installed test programs, named `upcie-test-<name>`, and
`upcie test <name>` runs one with the arguments that follow. `meson install`
installs uPCIe's tests as `test_<name>` in the `bin` directory, except those
that `tests/meson.build` builds without `install: true`, and links each
installed test into the exec path as `upcie-test-<name>`.
