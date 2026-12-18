import pytest


def test_hostmem_pagemap(cijoe):
    """
    Run test_hostmem_pagemap as root, where pagemap gives physical addresses

    The hardware-free jobs run it without CAP_SYS_ADMIN, where pagemap hides
    them; this runs the other branch of the test.
    """

    binary = "test_hostmem_pagemap"

    err, _ = cijoe.run(f"which {binary}")
    if err:
        pytest.skip(f"{binary} is not installed on the target")

    err, state = cijoe.run(binary)
    assert not err
    assert "gives physical addresses" in state.output()
