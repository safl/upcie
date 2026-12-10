import pytest
from conftest import iommu_available


def test_vfio_open(cijoe):
    """
    Open the vfio and iommufd handles and check that each sets FD_CLOEXEC.

    With an IOMMU the test binds the devices to vfio-pci first, so that
    /dev/vfio contains a group for the binary to open. The binary skips each
    handle that it cannot open.
    """

    binary = "test_vfio_open"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    if iommu_available():
        err, _ = cijoe.run("devbind --bind vfio-pci")
        assert not err

    err, _ = cijoe.run(binary)
    assert not err
