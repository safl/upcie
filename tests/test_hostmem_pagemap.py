import pytest


def test_hostmem_pagemap(cijoe):
    """
    Run test_hostmem_pagemap as root, where pagemap reports physical addresses

    The hardware-free jobs run test_hostmem_pagemap without CAP_SYS_ADMIN, where
    pagemap reports page frame number 0; this test runs the other branch of
    test_hostmem_pagemap.
    """

    binary = "test_hostmem_pagemap"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, state = cijoe.run(binary)
    assert not err
    assert "reports physical addresses" in state.output()
