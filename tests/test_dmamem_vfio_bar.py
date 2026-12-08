import pytest
from conftest import iommu_available, uio_devices

CMB_BAR = 2


def bar_nbytes(cijoe, bdf, bar):
    """Return the length of BAR 'bar' of 'bdf' from sysfs, 0 when it has none."""

    err, state = cijoe.run(f"sed -n {bar + 1}p /sys/bus/pci/devices/{bdf}/resource")
    if err:
        return 0
    start, end, _ = (int(field, 16) for field in state.output().split())

    return (end - start + 1) if end else 0


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
def test_bar_dmabuf_maps_through_map_file(cijoe):
    """A BAR that vfio-pci exports as a dma-buf maps into an IOAS by MAP_FILE.

    The controller memory buffer of a QEMU NVMe controller is its BAR 2, so a
    controller with one is device memory that IOMMU_IOAS_MAP_FILE takes, which
    it does not for a udmabuf.
    """

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    found = [(bdf, bar_nbytes(cijoe, bdf, CMB_BAR)) for bdf in uio_devices()]
    found = [(bdf, nbytes) for bdf, nbytes in found if nbytes]
    if not found:
        pytest.skip(reason=f"no controller with a BAR {CMB_BAR}")
    bdf, nbytes = found[0]

    err, state = cijoe.run(
        f"test_dmamem_vfio_bar /dev/vfio/devices/$(ls /sys/bus/pci/devices/{bdf}/vfio-dev/)"
        f" {CMB_BAR} {nbytes:#x}"
    )
    assert not err
    assert "OK: base_iova=" in state.output()
