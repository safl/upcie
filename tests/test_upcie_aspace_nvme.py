import pytest
from conftest import iommu_available, uio_devices


def run_aspace_nvme(cijoe, bdf, kind, driver):
    binary = "test_upcie_aspace_nvme"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run(f"devbind --device {bdf} --bind {driver}")
    assert not err

    err, state = cijoe.run(f"ulimit -l unlimited; {binary} {kind} {bdf}")
    # The vfio-pci kinds end by unbinding the function
    rebind, _ = cijoe.run(f"devbind --device {bdf} --bind {driver}")
    if err == 77:
        pytest.skip(state.output().strip())
    assert not err
    assert not rebind


@pytest.mark.skipif(
    not iommu_available(), reason="the guest has no IOMMU groups, so vfio-pci cannot be used"
)
@pytest.mark.parametrize("kind", ["iommufd", "type1"])
@pytest.mark.parametrize("bdf", uio_devices())
def test_upcie_aspace_nvme_vfio(cijoe, bdf, kind):
    """Identify a controller on vfio-pci opened through an IOMMU address space"""

    run_aspace_nvme(cijoe, bdf, kind, "vfio-pci")


@pytest.mark.parametrize("bdf", uio_devices())
def test_upcie_aspace_nvme_uio(cijoe, bdf):
    """Identify a controller on uio_pci_generic opened through an address space without an IOMMU"""

    run_aspace_nvme(cijoe, bdf, "none", "uio_pci_generic")
