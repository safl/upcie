import pytest
from conftest import iommu_available, uio_devices


@pytest.mark.skipif(
    iommu_available(), reason="the PRPs are physical addresses; needs a guest without an IOMMU"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_hostmem_nvme_readwrite(cijoe, bdf):
    """Write and read LBA 0 through uio_pci_generic with the buffers in hugepages"""

    binary = "test_hostmem_nvme_readwrite"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run(f"devbind --device {bdf} --bind uio_pci_generic")
    assert not err

    err, _ = cijoe.run(f"{binary} {bdf}")
    assert not err
