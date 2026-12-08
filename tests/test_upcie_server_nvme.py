import pytest
from conftest import iommu_available, uio_devices

SOCKET = "/tmp/upcie_server_test.sock"


def server_session(cijoe, bdf, server_mode="", client=f"client {SOCKET}"):
    """
    Run the server and the client against each other in two processes.

    The client stops the server when it is done, so the session is one shell
    command: start the server, wait for its socket, run the client, and wait
    for the server to exit. The session fails when either fails, and when the
    server is still running after the client; it is killed then.
    """

    mode = f" {server_mode}" if server_mode else ""

    return cijoe.run(
        f"rm -f {SOCKET};"
        f" setsid test_upcie_server_nvme server {bdf} {SOCKET}{mode}"
        " > /tmp/upcie_server_test.out 2>&1 < /dev/null & spid=$!;"
        f" for i in $(seq 1 100); do [ -S {SOCKET} ] && break; sleep 0.1; done;"
        f" test_upcie_server_nvme {client}; rc=$?;"
        " for i in $(seq 1 100); do kill -0 $spid 2>/dev/null || break; sleep 0.1; done;"
        " if kill -0 $spid 2>/dev/null; then kill $spid; rc=1; fi;"
        " wait $spid; src=$?; [ $rc -eq 0 ] && rc=$src;"
        " cat /tmp/upcie_server_test.out; exit $rc"
    )


@pytest.mark.parametrize("bdf", uio_devices())
def test_server_base_uio(cijoe, bdf):
    """A client of the server base has the controller write into the heap.

    Without an IOMMU the heap is described by physical addresses, and the
    server refuses DMA_MAP, since it cannot make a passed memfd reachable.
    The controller also writes into memory the client reports by the
    physical address of each page.
    """

    err, _ = cijoe.run("devbind --bind uio_pci_generic")
    assert not err

    err, _ = server_session(cijoe, bdf)
    assert not err


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_server_base_vfio(cijoe, bdf):
    """The same behind an IOMMU, where a client's own memory is reachable too.

    The controller writes into the heap, into a memfd the server maps with
    DMA_MAP, and into memory the client maps through the passed iommufd.
    """

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    err, _ = server_session(cijoe, bdf, server_mode="vfio")
    assert not err


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("bdf", uio_devices())
def test_server_base_type1(cijoe, bdf):
    """The same in a type1 container.

    The server maps a client's memfd, and the client maps memory of its own
    through the passed container.
    """

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    err, _ = server_session(cijoe, bdf, server_mode="type1")
    assert not err


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("server_mode", ["vfio-base", "type1-base"])
@pytest.mark.parametrize("bdf", uio_devices())
def test_server_base_heap_at_an_iova_base(cijoe, bdf, server_mode):
    """The same with the heap at a fixed IOVA rather than its address.

    The server then serves the address space under UPCIE_IPC_IOVA_POLICY_ALLOC,
    and the client takes the IOVA of its own memfd from the reply to DMA_MAP.
    """

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    err, _ = server_session(cijoe, bdf, server_mode=server_mode)
    assert not err


@pytest.mark.skipif(
    not iommu_available(), reason="guest exposes no IOMMU groups; vfio-pci unavailable"
)
@pytest.mark.parametrize("server_mode", ["vfio", "vfio-domain", "type1", "type1-domain"])
@pytest.mark.parametrize("bdf", uio_devices())
def test_server_base_unplug(cijoe, bdf, server_mode):
    """An unbind of the device completes while a client is attached.

    vfio-pci's request interrupt has the server remove and close the device,
    by the base's default or by the domain's dev_request; the client is told,
    and detaches.
    """

    err, _ = cijoe.run("devbind --bind vfio-pci")
    assert not err

    err, _ = server_session(
        cijoe, bdf, server_mode=server_mode, client=f"client-unplug {SOCKET} {bdf}"
    )
    cijoe.run("devbind --bind vfio-pci")
    assert not err
