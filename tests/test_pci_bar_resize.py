import pytest
from conftest import uio_devices

SKIP = 77


def test_pci_bar_resize(cijoe):
    """A BAR resized to the largest size offered, or reported as not resizable

    QEMU's NVMe controller has no Resizable BAR capability, so in the guests
    this covers only pci_bar_resize_sizes() reporting that, with -ENOENT.
    """

    if not uio_devices():
        pytest.skip(reason="no PCIe function to read a BAR of")
    bdf = uio_devices()[0]

    err, state = cijoe.run(f"test_pci_bar_resize {bdf} 0")
    if err == SKIP:
        assert "is not resizable" in state.output()
        return
    assert not err
