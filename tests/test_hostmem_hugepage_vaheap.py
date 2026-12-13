import pytest


def test_hostmem_hugepage_vaheap(cijoe):
    """
    Run test_hostmem_hugepage_vaheap as root, where hugepages get a phys_lut

    The hardware-free jobs run it without CAP_SYS_ADMIN, where
    hostmem_hugepage_alloc() leaves phys_lut unset and the heap has nothing to
    drop; this runs the branch in which the heap drops the physical addresses.
    """

    binary = "test_hostmem_hugepage_vaheap"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, state = cijoe.run(binary)
    assert not err
    assert "got a phys_lut" in state.output()
