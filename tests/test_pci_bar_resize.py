import pytest
from conftest import uio_devices

SKIP = 77


def test_pci_bar_resize(cijoe):
    """A BAR resized to the largest size supported, or reported as not resizable

    QEMU's NVMe controller has no Resizable BAR capability, so in the QEMU
    guests the test covers only the -ENOENT that pci_bar_resize_sizes()
    returns for a BAR that is not resizable.
    """

    if not uio_devices():
        pytest.skip(reason="no PCIe function to read a BAR of")
    bdf = uio_devices()[0]

    # The kernel resizes a BAR only when no driver is bound to the function
    err, _ = cijoe.run(f"devbind --device {bdf} --unbind")
    assert not err

    err, state = cijoe.run(f"test_pci_bar_resize {bdf} 0")
    if err == SKIP:
        assert "is not resizable" in state.output()
        return
    assert not err
