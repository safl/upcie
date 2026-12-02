import pytest
import yaml
from conftest import iommu_available, uio_devices


def perf(cijoe, args):
    """Run 'upcie perf' on the target and return its output as YAML"""

    err, _ = cijoe.run("which upcie")
    if err:
        pytest.skip("upcie is not installed on the target")

    err, state = cijoe.run(f"ulimit -l unlimited; upcie perf {args}")
    assert not err

    return yaml.safe_load(state.output())["upcie_perf"]


def rows_ok(rows, keys):
    """Assert that every row holds the timings 'keys', each above zero, and no error"""

    assert rows
    for row in rows:
        assert "error" not in row, row
        for key in keys:
            assert row[key] > 0, row


def test_upcie_perf_nodev(cijoe):
    """Time the lookups without a device; the mapping sections are skipped"""

    doc = perf(cijoe, "--section lookup --section iommufd --reps 2 --max-size 8M")

    assert doc["device"] is None
    assert "skipped" in doc["iommufd"]
    memfd = [row for row in doc["lookup"] if row["kind"] == "memfd"]
    rows_ok(memfd, ["lookup_median_ps"])


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_upcie_perf(cijoe, bdf):
    """
    Time every section with the device on vfio-pci, and check that the primitives the guest has
    succeed: the iommufd and type1 mappings of base pages and 2 MiB pages, IOMMU_IOAS_MAP_FILE of
    a memfd, the heap, and the lookups
    """

    err, _ = cijoe.run(f"devbind --device {bdf} --bind vfio-pci")
    assert not err

    doc = perf(cijoe, f"{bdf} --reps 2 --max-size 32M")

    assert doc["device"] == bdf
    for section in ["iommufd", "type1"]:
        rows = [row for row in doc[section] if row["pagesize"] in ["4KiB", "2MiB"]]
        rows_ok(rows, ["map_median_ns", "unmap_median_ns"])
    rows_ok(
        [row for row in doc["map_file"] if row["source"] == "memfd"],
        ["map_median_ns", "unmap_median_ns"],
    )
    rows_ok(doc["heap"]["init"], ["init_median_ns", "term_median_ns"])
    rows_ok(doc["heap"]["malloc"], ["malloc_median_ns", "free_median_ns"])
    rows_ok(doc["lookup"], ["lookup_median_ps"])
