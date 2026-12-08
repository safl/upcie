import pytest

SKIP = 77


def run_nodev(cijoe, binary, iommu=True):
    """
    Run a test that needs no device.

    The tests that map memory map it into an IOAS with no device attached,
    which needs /dev/iommu and nothing else, so run_nodev() skips them where
    the target has no iommufd instead of failing them. run_nodev() also skips
    a test whose binary exits 77, with the binary's last line of output as the
    reason.
    """

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, _ = cijoe.run("test -c /dev/iommu")
    if iommu and err:
        pytest.skip("/dev/iommu is absent; the kernel has no iommufd")

    err, state = cijoe.run(binary)
    if err == SKIP:
        pytest.skip(state.output().strip().splitlines()[-1])
    assert not err


def test_dmamem_memfd_pages(cijoe):
    """A plain-page memfd, at an IOVA the kernel allocates and at a fixed IOVA"""

    run_nodev(cijoe, "test_dmamem_memfd_pages")


def test_dmamem_hostmem_iommufd(cijoe):
    """A dmamem wrapping hugepages through an IOAS has their file descriptor as its fd"""

    run_nodev(cijoe, "test_dmamem_hostmem_iommufd")


def test_dmamem_vaddr(cijoe):
    """Caller memory by address, and a range adopted by its IOVA"""

    run_nodev(cijoe, "test_dmamem_vaddr")


def test_dmamem_dmabuf_unmapped(cijoe):
    """A dmamem of a dma-buf without an iommufd, which maps the dma-buf in no IOAS"""

    run_nodev(cijoe, "test_dmamem_dmabuf_unmapped", iommu=False)


def test_dmamem_memfd_unmapped(cijoe):
    """A memfd dmamem without an iommufd, and a range of it mapped at a reservation"""

    run_nodev(cijoe, "test_dmamem_memfd_unmapped", iommu=False)


def test_dmamem_udmabuf(cijoe):
    """A range of a memfd dmamem exported as a dma-buf through /dev/udmabuf"""

    run_nodev(cijoe, "test_dmamem_udmabuf", iommu=False)


def test_vfio_map_region_at(cijoe):
    """A mapping placed over a reservation, with a memfd in place of the device fd"""

    run_nodev(cijoe, "test_vfio_map_region_at", iommu=False)
