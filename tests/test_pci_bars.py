import pytest
from conftest import uio_devices


@pytest.mark.parametrize("bdf", uio_devices())
def test_pci_bars(cijoe, bdf):
    """
    Map the BARs of a function bound to uio_pci_generic and open its config.

    The binary checks that each mapped BAR and the config file are open with
    FD_CLOEXEC.
    """

    binary = "test_pci_bars"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run("devbind --bind uio_pci_generic")
    assert not err

    err, _ = cijoe.run(f"{binary} {bdf}")
    assert not err
