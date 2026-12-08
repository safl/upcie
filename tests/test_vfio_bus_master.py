import pytest
from conftest import iommu_available, uio_devices


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
def test_vfio_bus_master(cijoe):
    """Bus mastering turned off and on through a vfio cdev, read back each time"""

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    if not uio_devices():
        pytest.skip(reason="no PCIe function to bind to vfio-pci")
    bdf = uio_devices()[0]

    err, _ = cijoe.run(
        f"test_vfio_bus_master /dev/vfio/devices/$(ls /sys/bus/pci/devices/{bdf}/vfio-dev/)"
    )
    assert not err
