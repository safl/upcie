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
    """Whether the shell test 'test' succeeds on the target"""

    err, _ = cijoe.run(test)

    return not err


def test_upcie_env_reports_the_guest(cijoe):
    """Compare what 'upcie env' reports with what the guest has, read with the shell"""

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

    for name in ["vfio_pci", "uio_pci_generic", "dmabuf_import", "iommu_map_pa"]:
        assert doc["modules"][name]["loaded"] == present(cijoe, f"test -d /sys/module/{name}")

    err, state = cijoe.run("cat /sys/kernel/mm/hugepages/hugepages-*/nr_hugepages")
    assert not err
    total = sum(int(val) for val in state.output().split())
    assert sum(pool["total"] for pool in doc["hugepages"]["pools"]) == total

    err, state = cijoe.run("awk '$3 == \"hugetlbfs\" {print $2}' /proc/self/mounts")
    assert not err
    assert [m["path"] for m in doc["hugetlbfs"]["mounts"]] == state.output().split()
