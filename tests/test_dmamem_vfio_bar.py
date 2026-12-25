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
    not iommu_available(), reason="the guest has no IOMMU groups, so vfio-pci cannot be used"
)
def test_bar_dmabuf_maps_through_map_file(cijoe):
    """IOMMU_IOAS_MAP_FILE maps a BAR that vfio-pci exports as a dma-buf.

    A QEMU NVMe controller has its controller memory buffer in BAR 2. The buffer
    is device memory, and IOMMU_IOAS_MAP_FILE accepts a dma-buf of it that
    vfio-pci exports; IOMMU_IOAS_MAP_FILE does not accept a udmabuf.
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
