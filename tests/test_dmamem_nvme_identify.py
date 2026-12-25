import pytest
from conftest import iommu_available, uio_devices


@pytest.mark.skipif(
    not iommu_available(), reason="the guest has no IOMMU groups, so vfio-pci cannot be used"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_dmamem_nvme_identify(cijoe, bdf):
    """Identify a controller on a vfio cdev, with the queues and data in a memfd dmamem"""

    binary = "test_dmamem_nvme_identify"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run(f"devbind --device {bdf} --bind vfio-pci")
    assert not err

    err, state = cijoe.run(f"ls /sys/bus/pci/devices/{bdf}/vfio-dev/ | head -1")
    assert not err
    cdev = state.output().strip()
    assert cdev

    err, _ = cijoe.run(f"ulimit -l unlimited; {binary} /dev/vfio/devices/{cdev}")
    assert not err
