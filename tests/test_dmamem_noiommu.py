import pytest


def test_dmamem_noiommu(cijoe):
    """
    Switch a dmamem to the physical addresses a device without an IOMMU consumes.

    The test answers for the kernel itself, so it needs no device and runs
    wherever uPCIe is deployed.
    """

    binary = "test_dmamem_noiommu"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run(binary)
    assert not err
