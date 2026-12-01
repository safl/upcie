import pytest


def test_nvme_fatal(cijoe):
    """
    Run the checks on a controller whose registers are host memory.

    Unlike the rest of the suite this needs no device and runs wherever uPCIe is
    deployed.
    """

    binary = "test_nvme_fatal"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run(binary)
    assert not err
