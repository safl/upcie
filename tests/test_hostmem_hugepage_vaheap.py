import pytest


def test_hostmem_hugepage_vaheap(cijoe):
    """
    Run test_hostmem_hugepage_vaheap as root, where phys_lut is filled

    The hardware-free jobs run it without CAP_SYS_ADMIN, where
    hostmem_hugepage_alloc() leaves phys_lut NULL. As root,
    hostmem_hugepage_alloc() fills phys_lut, and this test runs the code in
    which hostmem_hugepage_vaheap_init() frees it.
    """

    binary = "test_hostmem_hugepage_vaheap"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, state = cijoe.run(binary)
    assert not err
    assert "filled phys_lut" in state.output()


def test_hostmem_hugepage_vaheap_hugepages(cijoe):
    """
    Run test_hostmem_hugepage_vaheap on the hugepages that deploy.yaml reserves

    In the hardware-free jobs the test passes a directory as the hugetlbfs
    mount, where mmap() aligns the memory only to the page size. On the
    hugepages that hostmem_config_init() configures, an allocation aligned to
    the hugepage size must have an address that is a multiple of it.
    """

    binary = "test_hostmem_hugepage_vaheap"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, state = cijoe.run(f"{binary} hugepages")
    assert not err
    assert "is at a multiple of" in state.output()
