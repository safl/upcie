import pytest
import yaml
from conftest import iommu_available, uio_devices


def perf(cijoe, args, fails=False):
    """Run 'upcie perf' on the target, check that it fails only when 'fails' is set, and return its
    output as YAML"""

    err, _ = cijoe.run("which upcie")
    if err:
        pytest.skip("upcie is not installed on the target")

    err, state = cijoe.run(f"ulimit -l unlimited; upcie perf {args}")
    assert bool(err) == fails

    return yaml.safe_load(state.output())["upcie_perf"]


def rows_ok(rows, keys):
    """Assert that every row has the timings 'keys', each above zero, and no error"""

    assert rows
    for row in rows:
        assert "error" not in row, row
        for key in keys:
            assert row[key] > 0, row


def test_upcie_perf_nodev(cijoe):
    """Time the lookups without a device, and check that '--section iommufd' fails without one"""

    doc = perf(cijoe, "--section lookup --reps 2 --max-size 8M")

    assert doc["device"] is None
    memfd = [row for row in doc["lookup"]["rows"] if row["kind"] == "memfd"]
    rows_ok(memfd, ["lookup_median_ps"])

    doc = perf(cijoe, "--section iommufd --reps 2 --max-size 8M", fails=True)

    assert doc["iommufd"] == {"skipped": "no device given", "rows": []}


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_upcie_perf(cijoe, bdf):
    """
    Time every section with the device bound to vfio-pci, and check that the primitives that the
    guest supports succeed: the iommufd and type1 mappings of base pages and 2 MiB pages,
    IOMMU_IOAS_MAP_FILE of a memfd, the heap, and the lookups
    """

    err, _ = cijoe.run(f"devbind --device {bdf} --bind vfio-pci")
    assert not err

    doc = perf(cijoe, f"{bdf} --reps 2 --max-size 32M")

    assert doc["device"] == bdf
    for section in ["iommufd", "type1"]:
        rows = [row for row in doc[section]["rows"] if row["pagesize"] in ["4KiB", "2MiB"]]
        rows_ok(rows, ["map_median_ns", "unmap_median_ns"])
    rows_ok(
        [row for row in doc["map-file"]["rows"] if row["source"] == "memfd"],
        ["map_median_ns", "unmap_median_ns"],
    )
    heap = doc["heap"]["rows"]
    rows_ok([row for row in heap if row["op"] == "init"], ["init_median_ns", "term_median_ns"])
    rows_ok([row for row in heap if row["op"] == "malloc"], ["malloc_median_ns", "free_median_ns"])
    rows_ok(doc["lookup"]["rows"], ["lookup_median_ps"])


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_upcie_perf_names_the_call_that_failed(cijoe, bdf):
    """Make ftruncate() of the memfds fail with a file size limit, and check the errors printed"""

    err, _ = cijoe.run("which upcie")
    if err:
        pytest.skip("upcie is not installed on the target")
    err, _ = cijoe.run(f"devbind --device {bdf} --bind vfio-pci")
    assert not err

    cmd = f"upcie perf {bdf} --section map-file --reps 1 --max-size 4K"
    _, state = cijoe.run(f"ulimit -l unlimited; trap '' XFSZ; ulimit -f 1; {cmd}")
    rows = yaml.safe_load(state.output())["upcie_perf"]["map-file"]["rows"]
    memfd = [row for row in rows if row["source"] == "memfd"]

    assert memfd
    for row in memfd:
        assert row["error"].startswith("ftruncate(): "), row
