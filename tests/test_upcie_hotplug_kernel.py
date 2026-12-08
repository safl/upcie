import pytest
from conftest import uio_devices


def test_upcie_hotplug_kernel(cijoe):
    """Check that upcie_hotplug_read() returns the kernel's events of an unbind and a bind"""

    if not uio_devices():
        pytest.skip(reason="no PCIe function to unbind and bind")
    bdf = uio_devices()[0]

    err, _ = cijoe.run(f"devbind --device {bdf} --bind uio_pci_generic")
    assert not err

    err, _ = cijoe.run(f"test_upcie_hotplug_kernel {bdf} uio_pci_generic")
    assert not err

    err, state = cijoe.run(f"basename $(readlink /sys/bus/pci/devices/{bdf}/driver)")
    assert not err
    assert state.output().strip() == "uio_pci_generic"
