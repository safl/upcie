import pytest
import yaml


def env(cijoe):
    """Run 'upcie env' on the target and return its output as YAML"""

    err, _ = cijoe.run("which upcie")
    if err:
        pytest.skip("upcie is not installed on the target")

    err, state = cijoe.run("upcie env")
    assert not err

    return yaml.safe_load(state.output())["upcie_env"]


def present(cijoe, test):
    """Return whether the shell command 'test' succeeds on the target"""

    err, _ = cijoe.run(test)

    return not err


def test_upcie_env_reports_the_guest(cijoe):
    """Compare the output of 'upcie env' with the values that shell commands read on the guest"""

    doc = env(cijoe)

    err, state = cijoe.run("ls /sys/kernel/iommu_groups | wc -l")
    assert not err
    groups = int(state.output().strip())
    assert doc["iommu"]["groups"] == groups
    assert ("hint" in doc["iommu"]) == (groups == 0)
    assert sum(doc["iommu"]["types"].values()) == groups

    for key, test in [
        ("iommufd", "test -c /dev/iommu"),
        ("vfio", "test -c /dev/vfio/vfio"),
        ("udmabuf", "test -c /dev/udmabuf"),
    ]:
        assert doc[key]["present"] == present(cijoe, test), key
        assert ("hint" in doc[key]) != doc[key]["present"], key

    mods = "/lib/modules/$(uname -r)"
    for name, file in [
        ("vfio_pci", "vfio-pci"),
        ("uio_pci_generic", "uio_pci_generic"),
        ("dmabuf_import", "dmabuf_import"),
        ("iommu_map_pa", "iommu_map_pa"),
    ]:
        mod = doc["modules"][name]
        assert mod["loaded"] == present(cijoe, f"test -d /sys/module/{name}"), name
        builtin = present(cijoe, f"grep -q '/{file}[.]ko' {mods}/modules.builtin")
        dep = present(cijoe, f"cut -d: -f1 {mods}/modules.dep | grep -q '/{file}[.]ko'")
        assert mod["available"] == ("builtin" if builtin else dep), name
        assert ("hint" in mod) == (not mod["loaded"] and not builtin), name

    err, state = cijoe.run("cat /sys/kernel/mm/hugepages/hugepages-*/nr_hugepages")
    assert not err
    total = sum(int(val) for val in state.output().split())
    assert sum(pool["total"] for pool in doc["hugepages"]["pools"]) == total

    err, state = cijoe.run("cut -d' ' -f2,3 /proc/self/mounts")
    assert not err
    mounts = [line.split(" ") for line in state.output().splitlines()]
    paths = [path for path, fstype in mounts if fstype == "hugetlbfs"]
    assert [m["path"] for m in doc["hugetlbfs"]["mounts"]] == paths


def hidden_env(cijoe, hide):
    """
    Run 'upcie env' as an unprivileged user in a mount namespace in which the shell commands
    'hide' ran, and return its output as YAML
    """

    err, _ = cijoe.run("which upcie")
    if err:
        pytest.skip("upcie is not installed on the target")

    user = "setpriv --reuid=65534 --regid=65534 --clear-groups"
    err, state = cijoe.run(f"unshare -m sh -c '{' && '.join(hide)} && exec {user} upcie env'")
    assert not err

    return yaml.safe_load(state.output())["upcie_env"]


def test_upcie_env_prints_null_for_files_it_cannot_read(cijoe):
    """Hide /proc, the IOMMU groups, the modules, and the counts of a hugepage pool"""

    vfio = present(cijoe, "test -d /dev/vfio")
    node = "/sys/devices/system/node"
    mods = "/lib/modules/$(uname -r)"
    hide = [
        "mount -t tmpfs -o mode=0700 none /sys/kernel/iommu_groups",
        "mount -t tmpfs -o mode=0700 none /sys/module",
        f"mount -t tmpfs none {mods}",
        f"touch {mods}/modules.builtin",
        f"mount -t tmpfs none {node}",
        f"mkdir -p {node}/node0/hugepages/hugepages-2048kB",
    ]
    if vfio:
        hide.append("mount -t tmpfs -o mode=0700 none /dev/vfio")
    hide.append("mount -t tmpfs none /proc")
    doc = hidden_env(cijoe, hide)

    assert doc["iommu"] == {"groups": None, "types": None, "cmdline": None}
    if vfio:
        assert doc["vfio"] == {"path": "/dev/vfio/vfio", "present": None}
    assert doc["vfio_noiommu"] is None
    for name, mod in doc["modules"].items():
        assert mod == {"available": None, "loaded": None}, name
    assert doc["hugepages"] == {
        "pools": [{"size_kib": 2048, "node": 0, "total": None, "free": None}]
    }
    assert doc["hugetlbfs"] == {"mounts": None}


def test_upcie_env_prints_null_for_pools_it_cannot_list(cijoe):
    """Hide the directories that contain the hugepage pools"""

    doc = hidden_env(
        cijoe,
        [
            "mount -t tmpfs -o mode=0700 none /sys/devices/system/node",
            "mount -t tmpfs -o mode=0700 none /sys/kernel/mm/hugepages",
        ],
    )

    assert doc["hugepages"] == {"pools": None}


def test_upcie_env_prints_a_mount_path_with_a_space(cijoe):
    """Mount a hugetlbfs on a directory whose name /proc/self/mounts writes with an escape"""

    doc = hidden_env(
        cijoe,
        [
            "mount -t tmpfs none /mnt",
            'mkdir "/mnt/huge pages"',
            'mount -t hugetlbfs none "/mnt/huge pages"',
        ],
    )

    assert "/mnt/huge pages" in [mount["path"] for mount in doc["hugetlbfs"]["mounts"]]
